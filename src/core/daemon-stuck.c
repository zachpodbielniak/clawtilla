/*
 * daemon-stuck.c - Saying on the bus that a task is stuck, the minute it is
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * #ClawtStuckWatch (src/task/clawt-stuck-watch.c) holds the rules and the
 * timers; this hands it its facts and says what it finds.  The facts
 * come from the event bus, where the daemon already says them:
 *
 *   - `agent.activity` is the agent's activity, published on every
 *     change (clawt_daemon_activity_refresh());
 *   - `task.changed` is a task's state, read back from the manager for
 *     its owner and parent;
 *   - `agent.typing` names the room a turn is in, and a `task:` room is
 *     the task a hung turn is reported against;
 *   - everything else about an agent or a task is something heard.
 *
 * Seeded once at setup from the task manager and every agent's activity;
 * nothing after that reads the whole fleet, and nothing runs on a clock
 * but the watch's own per-task and per-agent timers.  What the watch has
 * reported is memory only: a restarted daemon starts every clock over
 * from the seed, so a stall it had reported may be reported again a
 * budget later, and a hand-back owed by a child that settled before the
 * restart is seen as the parent's owner being orphaned instead.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

#include <string.h>

/* The prefix of a task's own room, which is how a turn names its task. */
#define TASK_ROOM_PREFIX "task:"

/* The busy watch key a hung-turn measurement is kept under. */
#define CPU_KEY_PREFIX "stuck:"

/*
 * Kinds that are not news of anybody.  The typing indicator is a level
 * libreclaw refreshes every 25 seconds for as long as its process lives,
 * whatever the CLI under it is doing -- counting it would make a hung
 * turn look alive for ever.  The rest are derived from activity and the
 * screen, not from the turn, and `task.stuck` is our own.
 */
static const gchar *const not_heard[] = {
    "agent.typing", "agent.activity", "office.presence",
    "computer.frame", "computer.frame_failed",
    "federation.presence", "federation.typing", "federation.roster",
    "task.stuck",
    NULL
};

static gboolean
is_local_agent(ClawtDaemon *self, const gchar *agent_id)
{
    return agent_id != NULL && self->agents != NULL &&
           clawt_agent_manager_get(self->agents, agent_id) != NULL;
}

static void
feed_activity(ClawtDaemon *self, ClawtAgent *agent)
{
    ClawtDaemonActivity activity;

    clawt_daemon_activity_get(self, agent, &activity);
    clawt_stuck_watch_set_activity(self->stuck, clawt_agent_get_id(agent),
                                   activity.activity);
    clawt_daemon_activity_clear(&activity);
}

/* What the watch is told about @task: its owner, parent and state. */
static void
feed_task(ClawtDaemon *self, ClawtTask *task)
{
    const gchar *assignee = clawt_task_get_assignee(task);
    const gchar *parent_id = clawt_task_get_parent_id(task);
    ClawtTask *parent = (parent_id != NULL && self->tasks != NULL)
        ? clawt_task_manager_get(self->tasks, parent_id) : NULL;
    gboolean hands_back = TRUE;

    /*
     * A child its parent's owner cancelled owes that owner nothing: the
     * turn that did it already knows.
     */
    if (parent != NULL && clawt_task_get_cancelled_by(task) != NULL &&
        g_strcmp0(clawt_task_get_cancelled_by(task),
                  clawt_task_get_assignee(parent)) == 0)
        hands_back = FALSE;

    /*
     * The owner's activity with it, read from the agent: an agent added
     * since start that has never run publishes no agent.activity, and the
     * watch would never learn that it is idle.  Setting what is already
     * set changes nothing.
     */
    if (is_local_agent(self, assignee))
        feed_activity(self, clawt_agent_manager_get(self->agents, assignee));

    clawt_stuck_watch_update_task(self->stuck, clawt_task_get_id(task),
                                  is_local_agent(self, assignee)
                                      ? assignee : NULL,
                                  parent_id, clawt_task_get_state(task),
                                  hands_back);
}

/*
 * Drops @agent_id's hung-turn CPU baseline from the shared busy watch.
 *
 * The baseline is kept under "stuck:<agent>", which the turn code's own
 * cleanup (it forgets the bare agent id) never reaches.  Without this an
 * agent that is removed -- an ephemeral one, made and dropped all day --
 * leaves its entry behind for the life of the daemon.  Called when the
 * agent stops working and when it is removed; the next measurement then
 * starts from a fresh first sample, which is what a new turn wants.
 */
static void
forget_cpu_baseline(ClawtDaemon *self, const gchar *agent_id)
{
    g_autofree gchar *key = NULL;

    if (self->busy_watch == NULL || agent_id == NULL)
        return;

    key = g_strconcat(CPU_KEY_PREFIX, agent_id, NULL);
    clawt_busy_watch_forget(self->busy_watch, key);
}

static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    /*
     * `what`, not `kind`: tools/clawt-client-parity.sh reads
     * `kind, "..."` in the daemon's sources as an IPC frame it answers,
     * and these are bus events it listens to.
     */
    const gchar *what = clawt_event_get_kind(event);
    const gchar *subject = clawt_event_get_subject(event);
    const gchar *agent_id;
    const gchar *task_id;
    gint value;

    (void)bus;

    if (self->stuck == NULL || what == NULL)
        return;

    if (g_strcmp0(what, "agent.activity") == 0) {
        const gchar *nick = clawt_event_get_detail(event, "activity");

        if (subject != NULL &&
            clawt_enum_from_nick(CLAWT_TYPE_AGENT_ACTIVITY, nick, &value)) {
            clawt_stuck_watch_set_activity(self->stuck, subject,
                                           (ClawtAgentActivity)value);

            /* Out of its turn: no hung-turn measurement left to keep. */
            if ((ClawtAgentActivity)value != CLAWT_AGENT_ACTIVITY_WORKING)
                forget_cpu_baseline(self, subject);
        }
        return;
    }

    if (g_strcmp0(what, "agent.typing") == 0) {
        const gchar *room = clawt_event_get_detail(event, "room");

        if (subject != NULL &&
            g_strcmp0(clawt_event_get_detail(event, "typing"), "true") == 0 &&
            room != NULL && g_str_has_prefix(room, TASK_ROOM_PREFIX))
            clawt_stuck_watch_set_turn_task(self->stuck, subject,
                                            room + strlen(TASK_ROOM_PREFIX));
        return;
    }

    if (g_strcmp0(what, "agent.created") == 0 && is_local_agent(self, subject)) {
        feed_activity(self, clawt_agent_manager_get(self->agents, subject));
        return;
    }

    if (g_strcmp0(what, "agent.removed") == 0) {
        clawt_stuck_watch_forget_agent(self->stuck, subject);
        forget_cpu_baseline(self, subject);
        return;
    }

    if (g_strv_contains(not_heard, what))
        return;

    if (g_strcmp0(what, "task.changed") == 0 && subject != NULL &&
        self->tasks != NULL) {
        ClawtTask *task = clawt_task_manager_get(self->tasks, subject);

        if (task != NULL)
            feed_task(self, task);
    }

    /*
     * Who and what it is about, the way the pod module reads it: an
     * `agent` detail, else a message's sender, else the subject -- which
     * for the agent.*, turn.* and wait.* kinds is the agent, and for
     * anything else names nobody the watch knows.
     */
    agent_id = clawt_event_get_detail(event, "agent");
    if (agent_id == NULL)
        agent_id = (g_strcmp0(what, "message") == 0)
            ? clawt_event_get_detail(event, "from") : subject;

    task_id = clawt_event_get_detail(event, "task");
    if (task_id == NULL && g_str_has_prefix(what, "task."))
        task_id = subject;

    clawt_stuck_watch_note_event(self->stuck, agent_id, task_id);
}

/* The sentence the alert row and a pod's `message` say. */
static gchar *
stuck_sentence(ClawtDaemon *self, const gchar *task_id, const gchar *agent_id,
               ClawtStuckSignal signal, gint64 since_us, const gchar *child)
{
    ClawtTask *task = (self->tasks != NULL)
        ? clawt_task_manager_get(self->tasks, task_id) : NULL;
    const gchar *title = (task != NULL) ? clawt_task_get_title(task) : NULL;
    g_autofree gchar *label = (title != NULL && *title != '\0')
        ? g_strdup_printf("%s (%s)", task_id, title) : g_strdup(task_id);
    gint64 minutes = MAX((g_get_real_time() - since_us) / G_USEC_PER_SEC / 60,
                         0);

    switch (signal) {
    case CLAWT_STUCK_ORPHANED:
        return g_strdup_printf(
            "Task %s is stuck: %s has been idle for %" G_GINT64_FORMAT
            " min with it still open.", label, agent_id, minutes);
    case CLAWT_STUCK_MISSED_HANDBACK:
        return g_strdup_printf(
            "Task %s is stuck: its child %s settled %" G_GINT64_FORMAT
            " min ago and %s has not taken a turn since.", label,
            child != NULL ? child : "?", minutes, agent_id);
    case CLAWT_STUCK_HUNG_TURN:
        return g_strdup_printf(
            "Task %s is stuck: %s is in a turn that has said nothing for %"
            G_GINT64_FORMAT " min, and its processes are not using the CPU.",
            label, agent_id, minutes);
    case CLAWT_STUCK_NONE:
    default:
        return g_strdup_printf("Task %s is stuck.", label);
    }
}

static void
on_stuck(ClawtStuckWatch *watch, const gchar *task_id, const gchar *agent_id,
         gint signal, gint64 since_us, const gchar *child, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtEvent) event = NULL;
    g_autofree gchar *since = NULL;
    g_autofree gchar *message = NULL;
    const gchar *nick = clawt_stuck_signal_nick((ClawtStuckSignal)signal);

    (void)watch;

    if (self->bus == NULL || task_id == NULL)
        return;

    message = stuck_sentence(self, task_id, agent_id,
                             (ClawtStuckSignal)signal, since_us, child);
    since = g_strdup_printf("%" G_GINT64_FORMAT,
                            MAX(since_us / G_USEC_PER_SEC, 1));

    g_message("stuck: %s (%s)", message, nick);

    event = clawt_event_new("task.stuck", task_id);
    clawt_event_set_detail(event, "task", task_id);
    if (agent_id != NULL)
        clawt_event_set_detail(event, "agent", agent_id);
    clawt_event_set_detail(event, "signal", nick);
    clawt_event_set_detail(event, "since", since);
    if (child != NULL)
        clawt_event_set_detail(event, "child", child);
    clawt_event_set_detail(event, "message", message);
    clawt_event_bus_publish(self->bus, event);
}

static gboolean
stuck_cpu(const gchar *agent_id, gboolean begin, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autofree gchar *key = g_strconcat(CPU_KEY_PREFIX, agent_id, NULL);

    return clawt_daemon_turn_tree_busy(self, key, agent_id, begin);
}

/* A minutes key as the watch's milliseconds, 0 for off or nonsense. */
static guint
minutes_ms(ClawtDaemon *self, const gchar *key)
{
    gint64 minutes = (self->config != NULL)
        ? clawt_config_get_int(self->config, key) : 0;

    if (minutes <= 0)
        return 0;

    return (guint)MIN(minutes * 60 * 1000, (gint64)G_MAXUINT);
}

void
clawt_daemon_stuck_configure(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->stuck == NULL)
        return;

    clawt_stuck_watch_set_budgets(
        self->stuck,
        minutes_ms(self, "orchestration.stuck.orphaned_minutes"),
        minutes_ms(self, "orchestration.stuck.missed_handback_minutes"),
        minutes_ms(self, "orchestration.stuck.hung_turn_minutes"));
}

void
clawt_daemon_stuck_setup(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) tasks = NULL;
    GPtrArray *agents;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->stuck != NULL || self->bus == NULL)
        return;

    self->stuck = clawt_stuck_watch_new(self->main_context);
    clawt_stuck_watch_set_cpu_func(self->stuck, stuck_cpu, self, NULL);
    g_signal_connect(self->stuck, "stuck", G_CALLBACK(on_stuck), self);
    clawt_daemon_stuck_configure(self);

    /*
     * Where the fleet stands, once.  Agents first, so a task seeded
     * against an idle owner starts its clock now rather than at the
     * owner's next change.
     */
    agents = (self->agents != NULL)
        ? clawt_agent_manager_list(self->agents) : NULL;
    for (i = 0; agents != NULL && i < agents->len; i++)
        feed_activity(self, g_ptr_array_index(agents, i));

    tasks = (self->tasks != NULL)
        ? clawt_task_manager_list(self->tasks, NULL, FALSE) : NULL;
    for (i = 0; tasks != NULL && i < tasks->len; i++)
        feed_task(self, g_ptr_array_index(tasks, i));

    self->stuck_bus_handler = g_signal_connect(self->bus, "event",
                                               G_CALLBACK(on_bus_event), self);
}

void
clawt_daemon_stuck_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->bus != NULL && self->stuck_bus_handler != 0)
        g_signal_handler_disconnect(self->bus, self->stuck_bus_handler);
    self->stuck_bus_handler = 0;

    if (self->stuck != NULL)
        g_signal_handlers_disconnect_by_func(self->stuck,
                                             G_CALLBACK(on_stuck), self);

    /* the timers go with it: one left armed would fire into a stopped daemon */
    g_clear_object(&self->stuck);
}
