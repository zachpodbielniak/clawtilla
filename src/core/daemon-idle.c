/*
 * daemon-idle.c - Putting idle agents to sleep, and telling somebody about the cap
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two things a running fleet does that nobody was watching:
 *
 * - An agent that has not taken a turn for days still holds its
 *   process, its ports and its computer.  `agents.runtime.idle_stop_hours`
 *   stops it, and the next message queued for it starts it again, so a
 *   sleeping agent loses nothing: the message waits in its mailbox, which
 *   is durable, while it comes up.
 * - A daily cap refusing work.  The router enforces
 *   `orchestration.daily_fleet_budget_micros` and publishes
 *   `spending.limit-reached` once per scope and day; this hands that to a
 *   notifier that asked for `budget`, since otherwise the fleet simply
 *   stops answering until midnight and only the event log says why.
 *
 * The idle check is a one-minute tick on the daemon's own context.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "usage/clawt-usage-private.h"

#include <string.h>

#define IDLE_TICK_SECONDS (60)

/*
 * How long @agent is to be left idle, when it is one this may stop:
 * running, with hours set, and in no turn -- an agent typing somewhere is
 * not idle.  0 otherwise.
 */
static gint64
hours_allowed(ClawtAgent *agent)
{
    gint64 hours = clawt_agent_config_get_int(clawt_agent_get_config(agent),
                                              "runtime.idle_stop_hours");

    if (hours <= 0 ||
        clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_RUNNING ||
        clawt_agent_get_typing_rooms(agent) > 0)
        return 0;

    return hours;
}

/*
 * When @agent_id was last known to do anything: its start, or a turn a
 * read found after it.  An agent that has never taken a turn is measured
 * from when it started -- or it would be stopped the minute it came up --
 * and one restarted after a long sleep from the restart, not from a turn
 * days ago.
 */
static gint64
known_activity(ClawtDaemon *self, const gchar *agent_id)
{
    const gint64 *known = g_hash_table_lookup(self->idle_started, agent_id);

    return known != NULL ? *known : 0;
}

static void
stop_idle_agent(ClawtDaemon *self, const gchar *id, gint64 hours)
{
    g_autoptr(ClawtEvent) event = NULL;

    g_message("%s: no turn for %" G_GINT64_FORMAT " hours; stopping it "
              "until a message arrives (agents.runtime.idle_stop_hours)",
              id, hours);

    /*
     * Its machine goes down off this loop.  A message that wakes it
     * meanwhile is not lost: that start waits for the machine.
     */
    if (!clawt_daemon_stop_agent_then(self, id, NULL, NULL, NULL))
        return;

    g_hash_table_add(self->idle_stopped, g_strdup(id));

    event = clawt_event_new("agent.idle_stopped", id);
    clawt_event_set_detail_int(event, "hours", hours);
    clawt_event_bus_publish(self->bus, event);
}

/* One agent whose last recorded turn has to be read. */
typedef struct {
    gchar  *agent_id;
    gchar  *state_dir;
    gint64  last_turn_at;
} IdleRow;

typedef struct {
    ClawtDaemon *daemon;    /* owned */
    GArray      *rows;      /* IdleRow */
} IdleJob;

static void
idle_row_clear(gpointer data)
{
    IdleRow *row = data;

    g_free(row->agent_id);
    g_free(row->state_dir);
}

static void
idle_job_free(gpointer data)
{
    IdleJob *job = data;

    g_object_unref(job->daemon);
    g_array_unref(job->rows);
    g_free(job);
}

static void
idle_job_thread(GTask *task, gpointer source, gpointer data,
                GCancellable *cancellable)
{
    IdleJob *job = data;
    guint i;

    (void)source;
    (void)cancellable;

    for (i = 0; i < job->rows->len; i++) {
        IdleRow *row = &g_array_index(job->rows, IdleRow, i);

        row->last_turn_at = clawt_usage_read_last_turn(row->state_dir);
    }

    g_task_return_boolean(task, TRUE);
}

/*
 * The turns are read.  Everything else is asked again: a turn may have
 * begun, or the agent stopped, removed or restarted, meanwhile.
 */
static void
on_last_turns_read(GObject *source, GAsyncResult *result, gpointer data)
{
    IdleJob *job = g_task_get_task_data(G_TASK(result));
    ClawtDaemon *self = job->daemon;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    guint i;

    (void)source;
    (void)data;

    self->idle_reading = FALSE;

    /* Stopped while the read was out. */
    if (self->idle_started == NULL || self->agents == NULL)
        return;

    for (i = 0; i < job->rows->len; i++) {
        IdleRow *row = &g_array_index(job->rows, IdleRow, i);
        ClawtAgent *agent = clawt_agent_manager_get(self->agents,
                                                    row->agent_id);
        gint64 hours = agent != NULL ? hours_allowed(agent) : 0;
        gint64 since;

        if (hours == 0)
            continue;

        since = known_activity(self, row->agent_id);

        /* Kept, so it is not read again until that is long ago too. */
        if (row->last_turn_at > since) {
            since = row->last_turn_at;
            g_hash_table_replace(self->idle_started,
                                 g_strdup(row->agent_id),
                                 g_memdup2(&since, sizeof(since)));
        }

        if (since > 0 && now - since >= hours * 3600)
            stop_idle_agent(self, row->agent_id, hours);
    }
}

/*
 * Only an agent whose last known activity is long enough ago has its
 * turns looked up, and that is a disk read, so it happens on a worker.
 * This used to read every row of every running agent's history each
 * minute, on the loop: a tenth of a second for an ordinary fleet, over a
 * second for a large one, with every client waiting.
 */
static void
stop_idle_agents(ClawtDaemon *self, gint64 now)
{
    GPtrArray *agents = clawt_agent_manager_list(self->agents);
    IdleJob *job;
    guint i;

    if (self->idle_reading || self->idle_started == NULL)
        return;

    job = g_new0(IdleJob, 1);
    job->daemon = g_object_ref(self);
    job->rows = g_array_new(FALSE, TRUE, sizeof(IdleRow));
    g_array_set_clear_func(job->rows, idle_row_clear);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgent *agent = g_ptr_array_index(agents, i);
        const gchar *id = clawt_agent_get_id(agent);
        gint64 hours = hours_allowed(agent);
        IdleRow row = { 0 };

        if (hours == 0 || now - known_activity(self, id) < hours * 3600)
            continue;

        row.state_dir = clawt_config_agent_state_dir(self->config, id);
        if (row.state_dir == NULL)
            continue;
        row.agent_id = g_strdup(id);
        g_array_append_val(job->rows, row);
    }

    if (job->rows->len == 0) {
        idle_job_free(job);
        return;
    }

    self->idle_reading = TRUE;
    clawt_daemon_usage_run_in_thread(self, job, idle_job_free,
                                     idle_job_thread, on_last_turns_read);
}

void
clawt_daemon_idle_tick(ClawtDaemon *self)
{
    gint64 now;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->agents == NULL || self->config == NULL)
        return;

    now = g_get_real_time() / G_USEC_PER_SEC;
    stop_idle_agents(self, now);
    clawt_daemon_browser_tick(self, now);
}

static gboolean
on_idle_tick(gpointer user_data)
{
    clawt_daemon_idle_tick(user_data);
    return G_SOURCE_CONTINUE;
}

typedef struct {
    ClawtDaemon *daemon;   /* ref */
    gchar       *agent_id;
} Wake;

static void
wake_free(gpointer data)
{
    Wake *wake = data;

    g_object_unref(wake->daemon);
    g_free(wake->agent_id);
    g_free(wake);
}

/* A wake's start, said when it did not happen. */
static void
on_woken(ClawtDaemon  *self,
         const gchar  *agent_id,
         const GError *error,
         gpointer      data)
{
    (void)self;
    (void)data;

    if (error != NULL)
        g_warning("%s: a message arrived but the agent would not start: %s",
                  agent_id, error->message);
}

/*
 * Started without holding the loop (VENTURE #358): the agent's files
 * are written by the render worker and its computer comes up on a
 * thread; the message waits in its mailbox meanwhile, as it did.
 */
static gboolean
on_wake(gpointer user_data)
{
    Wake *wake = user_data;

    /*
     * Its process or its machine is still going down from the idle stop,
     * or is being rebuilt: this start is kept until that is over.  Refused
     * instead, nothing would wake it for the message that is waiting.
     */
    if (clawt_daemon_start_must_wait(wake->daemon, wake->agent_id)) {
        clawt_daemon_start_agent_background(wake->daemon, wake->agent_id);
        return G_SOURCE_REMOVE;
    }

    clawt_daemon_start_agent_then(wake->daemon, wake->agent_id, on_woken,
                                  NULL, NULL);

    return G_SOURCE_REMOVE;
}

/*
 * A cap refused work: say so to a notifier that asked for `budget`.
 * The router already publishes this once per scope and day, so there is
 * nothing to deduplicate here.  @subject is `fleet` or `agent:<id>`.
 */
static void
notify_limit(ClawtDaemon *self, ClawtEvent *event, const gchar *subject)
{
    g_autoptr(ClawtNotification) notification = NULL;
    g_autofree gchar *spent = NULL;
    g_autofree gchar *cap = NULL;
    g_autofree gchar *body = NULL;
    const gchar *agent_id = NULL;

    if (self->notifier == NULL)
        return;

    if (g_str_has_prefix(subject, "agent:"))
        agent_id = subject + strlen("agent:");

    spent = clawt_usage_format_cost(clawt_event_get_detail_int(event, "cost_micros"));
    cap = clawt_usage_format_cost(clawt_event_get_detail_int(event, "limit_micros"));
    body = agent_id != NULL
        ? g_strdup_printf("%s has spent %s today, at its daily cap of %s. "
                          "New messages to it wait until midnight or a "
                          "higher cap.", agent_id, spent, cap)
        : g_strdup_printf("The fleet has spent %s today, at its daily cap "
                          "of %s. New work waits until midnight or a "
                          "higher cap.", spent, cap);

    notification = clawt_notification_new(CLAWT_NOTIFY_EVENTS_BUDGET, agent_id,
                                          NULL, "Daily spending cap reached",
                                          body);
    clawt_daemon_notify(self, notification);
}

/*
 * The edges: an agent started (by anyone) is no longer asleep and is
 * measured from now; a message queued for an agent this put to sleep
 * wakes it.  The wake is an idle on the daemon's context rather than a
 * start from inside the signal, which fires in the middle of the
 * router's send -- starting an agent there drains its mailbox while the
 * send is still adding to it.
 */
static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    const gchar *kind = clawt_event_get_kind(event);
    const gchar *subject = clawt_event_get_subject(event);

    (void)bus;

    if (subject == NULL)
        return;

    if (g_strcmp0(kind, "spending.limit-reached") == 0) {
        notify_limit(self, event, subject);
        return;
    }

    if (g_strcmp0(kind, "agent.started") == 0) {
        gint64 *now = g_new(gint64, 1);

        *now = g_get_real_time() / G_USEC_PER_SEC;
        g_hash_table_replace(self->idle_started, g_strdup(subject), now);
        g_hash_table_remove(self->idle_stopped, subject);
        return;
    }

    if (g_strcmp0(kind, "mailbox.queued") == 0 &&
        g_hash_table_remove(self->idle_stopped, subject)) {
        Wake *wake = g_new0(Wake, 1);
        GSource *source = g_idle_source_new();

        wake->daemon = g_object_ref(self);
        wake->agent_id = g_strdup(subject);
        g_source_set_callback(source, on_wake, wake, wake_free);
        g_source_attach(source, self->main_context);
        g_source_unref(source);
    }
}

void
clawt_daemon_idle_setup(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->idle_started == NULL)
        self->idle_started = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, g_free);
    if (self->idle_stopped == NULL)
        self->idle_stopped = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, NULL);

    if (self->bus != NULL && self->idle_bus_handler == 0)
        self->idle_bus_handler = g_signal_connect(self->bus, "event",
                                                  G_CALLBACK(on_bus_event), self);

    /* On the daemon's own context, named here where the source attaches. */
    if (self->idle_tick == NULL) {
        if (self->main_context != NULL)
            g_main_context_push_thread_default(self->main_context);
        self->idle_tick = clawt_timeout_add_seconds(IDLE_TICK_SECONDS,
                                                    on_idle_tick, self);
        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
    }
}

gboolean
clawt_daemon_idle_is_asleep(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    return self->idle_stopped != NULL &&
           g_hash_table_contains(self->idle_stopped, agent_id);
}

void
clawt_daemon_idle_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->idle_tick != NULL) {
        g_source_destroy(self->idle_tick);
        g_clear_pointer(&self->idle_tick, g_source_unref);
    }
    if (self->bus != NULL && self->idle_bus_handler != 0)
        g_signal_handler_disconnect(self->bus, self->idle_bus_handler);
    self->idle_bus_handler = 0;
    g_clear_pointer(&self->idle_started, g_hash_table_unref);
    g_clear_pointer(&self->idle_stopped, g_hash_table_unref);
}
