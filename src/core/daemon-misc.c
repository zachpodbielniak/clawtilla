/*
 * daemon-misc.c - The client surface: the verbs with no family of their own
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <string.h>

/*
 * One agent's line in usage.summary, read before any is written.  Named
 * by id and directory, not by a borrowed #ClawtAgent: the read runs on a
 * worker (VENTURE #311), and the agent is looked up again on the main
 * thread to write its line.
 */
typedef struct {
    gchar            *agent_id;
    gchar            *state_dir;
    ClawtUsageTotals  totals;
    gint64            last_turn_at;
    gint64           *daily;     /* days entries, or NULL */
} UsageRow;

static void
usage_row_clear(gpointer data)
{
    UsageRow *row = data;

    g_clear_pointer(&row->agent_id, g_free);
    g_clear_pointer(&row->state_dir, g_free);
    g_clear_pointer(&row->daily, g_free);
}

/* Most spent first; ties by id, so the order is the same every time. */
static gint
usage_row_by_cost(gconstpointer a, gconstpointer b)
{
    const UsageRow *x = a;
    const UsageRow *y = b;

    if (x->totals.cost_micros != y->totals.cost_micros)
        return x->totals.cost_micros > y->totals.cost_micros ? -1 : 1;
    return g_strcmp0(x->agent_id, y->agent_id);
}

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "core/daemon-matrix-verify.h"
#include "usage/clawt-usage-private.h"

/*
 * Says that a decision is no longer waiting.
 *
 * The counterpart of `decision.asked`, and it was missing.  Answering
 * published nothing, so every client's badge went stale the moment
 * *anything else* settled one: a second window, the CLI, or the venture
 * bridge answering on the operator's behalf.  Nothing warned, because a
 * count that is merely too high looks exactly like an inbox somebody
 * has not got to yet.
 *
 * The agent is the subject, matching `decision.asked`, and @how says
 * which of the two ways it ended -- a client that only wants to
 * decrement a counter can ignore it, and one drawing a line in a list
 * cannot.
 */
void
clawt_daemon_publish_decision_settled(ClawtDaemon *self, ClawtDecision *decision,
                                      const gchar *how)
{
    g_autoptr(ClawtEvent) event = NULL;

    if (self->bus == NULL || decision == NULL)
        return;

    event = clawt_event_new("decision.settled",
                            clawt_decision_get_agent(decision));
    /* what a pod scoped to this agent is matched on */
    clawt_event_set_detail(event, "agent", clawt_decision_get_agent(decision));
    clawt_event_set_detail(event, "decision", clawt_decision_get_id(decision));
    clawt_event_set_detail(event, "how", how);

    /*
     * And where, with what and by which surface -- so a chat holding the
     * inline view of this decision can find it by room and redraw it as
     * settled without asking again.  Without these a client could only
     * decrement a counter: the inline view would go on offering buttons
     * the daemon was going to refuse.
     */
    clawt_event_set_detail(event, "room", clawt_decision_get_room(decision));
    clawt_event_set_detail(event, "answer",
                           clawt_decision_get_answer(decision));
    clawt_event_set_detail(event, "via",
                           clawt_decision_get_settled_via(decision));

    clawt_event_bus_publish(self->bus, event);
}

/*
 * Says that a decision is waiting, and where it was asked.
 *
 * Every door a decision comes in by publishes through here: an agent's
 * own ask, a policy rule that asks or hands back, a venture staging.
 * The emits it replaced named only the agent, which was enough to bump a
 * badge and not enough for a chat to know the question belonged in the
 * room on screen -- the other half of the publish-both-ends rule, since
 * decision.settled carries the room too.
 */
void
clawt_daemon_publish_decision_asked(ClawtDaemon   *self,
                                    ClawtDecision *decision)
{
    g_autoptr(ClawtEvent) event = NULL;

    if (self->bus == NULL || decision == NULL)
        return;

    event = clawt_event_new("decision.asked",
                            clawt_decision_get_agent(decision));
    clawt_event_set_detail(event, "decision", clawt_decision_get_id(decision));
    clawt_event_set_detail(event, "room", clawt_decision_get_room(decision));

    clawt_event_bus_publish(self->bus, event);
}

/*
 * The room a decision asked with none named belongs to, when that is
 * not a guess.
 *
 * A tool call names its turn's room when libreclaw handed it one; a
 * policy ask is raised from a hook that carries no room at all.  An
 * agent mid-turn in exactly one room asked from that room.  An agent in
 * several, or in none, could have asked from any of them -- and a
 * question drawn in the wrong conversation is worse than one that only
 * reaches the inbox, so the room stays unset.
 */
void
clawt_daemon_decision_place(ClawtDaemon   *self,
                            ClawtDecision *decision)
{
    ClawtAgent *agent;
    g_autoptr(GPtrArray) rooms = NULL;

    if (decision == NULL || clawt_decision_get_room(decision) != NULL ||
        self->agents == NULL)
        return;

    agent = clawt_agent_manager_get(self->agents,
                                    clawt_decision_get_agent(decision));
    if (agent == NULL)
        return;

    /*
     * A turn whose typing frame named no room is kept under a sentinel
     * beginning with \x01 (clawt-agent.c), which is bookkeeping and not
     * a room anybody can open -- the same thing
     * clawt_agent_get_last_turn_room() refuses to hand out.
     */
    rooms = clawt_agent_dup_running_rooms(agent);
    if (rooms != NULL && rooms->len == 1 &&
        ((const gchar *)g_ptr_array_index(rooms, 0))[0] != '\x01')
        clawt_decision_set_room(decision, g_ptr_array_index(rooms, 0));
}

/* Answers a deferred policy.check once its rule has been resolved. */
static void
on_policy_check_reply(gboolean allowed, const gchar *refusal, gpointer data)
{
    ClawtIpcPending *pending = data;
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "allowed");
    json_builder_add_boolean_value(builder, allowed);
    if (refusal != NULL) {
        json_builder_set_member_name(builder, "reason");
        json_builder_add_string_value(builder, refusal);
    }
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(pending),
                               json_builder_get_root(builder)));
}

/* ── usage.summary and usage.ledger, read on a worker ─────────────── */

/*
 * Both reports read every agent's ledgers: a directory listing for its
 * reset archives, a SQLite read per database, the media ledger -- and
 * usage.ledger the task store and provenance too.  That is disk, and it
 * used to happen inside the handler on the daemon's main loop, for every
 * Fleet page refresh and every `clawtilla cost` (VENTURE #311).
 *
 * Now the handler gathers what the read needs from the daemon's state
 * on the main thread (which agents, where, the config values), defers
 * its answer, and runs the read in a GTask worker.  The worker touches
 * only the disk and its own job; the answer is built and sent back on
 * the main thread, where the agents are looked up again for the parts
 * of a line that are live state (name, state, asleep, failover).
 *
 * A request with no connection to answer later -- made in-process, or
 * by a test calling the handler directly -- is read and answered in
 * place, as before: there is nobody to defer to.
 */
typedef struct {
    ClawtDaemon     *daemon;    /* owned */
    JsonNode        *request;   /* owned copy */
    ClawtIpcPending *pending;   /* owned until answered */
    gint64           since;
    guint            days;
    gint64           now;
    gint64           idle_hours;
    gint64          *day_starts;
    gboolean         by_cost;
    GArray          *rows;      /* UsageRow */
    ClawtUsageTotals removed;   /* by agents no longer in the fleet, */
    gint64          *removed_daily;  /* and per day, with @days */
} SummaryJob;

static void
summary_job_free(gpointer data)
{
    SummaryJob *job = data;

    g_clear_object(&job->daemon);
    g_clear_pointer(&job->request, json_node_unref);
    g_clear_pointer(&job->day_starts, g_free);
    g_clear_pointer(&job->rows, g_array_unref);
    g_free(job->removed_daily);
    g_free(job);
}

static void
add_removed(SummaryJob *job, const ClawtUsageTotals *totals,
            const gint64 *daily)
{
    guint d;

    clawt_usage_totals_add(&job->removed, totals);
    for (d = 0; d < job->days; d++)
        job->removed_daily[d] += daily[d];
}

/* What agents that are gone spent: no rows, but the fleet's money. */
static void
summary_job_read_removed(SummaryJob *job)
{
    g_autoptr(GPtrArray) present = g_ptr_array_new();
    g_autoptr(GPtrArray) spent = NULL;
    g_autofree gint64 *daily = g_new0(gint64, job->days + 1);
    guint i;

    for (i = 0; i < job->rows->len; i++)
        g_ptr_array_add(present,
                        g_array_index(job->rows, UsageRow, i).state_dir);

    /* The days may begin before the period does. */
    spent = clawt_usage_spent_list(job->daemon->state_dir, present,
                                   job->days > 0
                                       ? MIN(job->since, job->day_starts[0])
                                       : job->since);

    for (i = 0; i < spent->len; i++) {
        ClawtUsageSpent *one = g_ptr_array_index(spent, i);
        ClawtUsageTotals totals = { 0, 0, 0, 0 };
        gint64 last = 0;
        g_autoptr(GError) error = NULL;

        if (clawt_usage_read_agent_report(one->dir, job->since,
                                          job->day_starts, job->days,
                                          &totals, &last,
                                          job->days > 0 ? daily : NULL,
                                          &error))
            add_removed(job, &totals, daily);
        else
            g_debug("usage: %s: %s", one->agent_id,
                    error != NULL ? error->message : "unknown");
    }
}

/* Disk only: every agent's report, into its row. */
static void
summary_job_read(SummaryJob *job)
{
    guint i;

    for (i = 0; i < job->rows->len; i++) {
        UsageRow *row = &g_array_index(job->rows, UsageRow, i);
        g_autoptr(GError) read_error = NULL;

        /*
         * One unreadable database does not fail the summary.  A fleet
         * report that refuses because one agent's file is mid-write
         * tells you nothing about the other nine.
         */
        if (!clawt_usage_read_agent_report(row->state_dir, job->since,
                                           job->day_starts, job->days,
                                           &row->totals, &row->last_turn_at,
                                           row->daily, &read_error))
            g_debug("usage: %s: %s", row->agent_id,
                    read_error != NULL ? read_error->message : "unknown");
    }

    summary_job_read_removed(job);

    if (job->by_cost)
        g_array_sort(job->rows, usage_row_by_cost);
}

/* On the main thread: the reply, from the rows and the agents as they are. */
static JsonNode *
summary_job_reply(SummaryJob *job)
{
    ClawtDaemon *self = job->daemon;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    ClawtUsageTotals fleet = { 0, 0, 0, 0 };
    g_autofree gint64 *fleet_daily = NULL;
    guint days = job->days;
    guint i;

    if (days > 0)
        fleet_daily = g_new0(gint64, days);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agents");
    json_builder_begin_array(builder);

    for (i = 0; i < job->rows->len; i++) {
        UsageRow *row = &g_array_index(job->rows, UsageRow, i);
        ClawtAgent *agent = clawt_agent_manager_get(self->agents,
                                                    row->agent_id);
        ClawtIdleState idle;
        guint d;

        /* removed while its ledgers were being read: no line */
        if (agent == NULL) {
            add_removed(job, &row->totals, row->daily);
            continue;
        }

        clawt_usage_totals_add(&fleet, &row->totals);
        idle = clawt_usage_idle_state(row->last_turn_at, job->now,
                                      job->idle_hours);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, clawt_agent_get_id(agent));
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(builder,
                                      clawt_agent_get_name(agent));
        json_builder_set_member_name(builder, "turns");
        json_builder_add_int_value(builder, row->totals.turns);
        json_builder_set_member_name(builder, "input_tokens");
        json_builder_add_int_value(builder, row->totals.input_tokens);
        json_builder_set_member_name(builder, "output_tokens");
        json_builder_add_int_value(builder, row->totals.output_tokens);
        json_builder_set_member_name(builder, "cost_micros");
        json_builder_add_int_value(builder, row->totals.cost_micros);

        /* 0 is never: an agent idle longer than the period is the point */
        json_builder_set_member_name(builder, "last_turn_at");
        json_builder_add_int_value(builder, row->last_turn_at);
        json_builder_set_member_name(builder, "idle");
        json_builder_add_string_value(builder, clawt_usage_idle_label(idle));
        json_builder_set_member_name(builder, "idle_tone");
        json_builder_add_string_value(builder, clawt_usage_idle_tone(idle));
        json_builder_set_member_name(builder, "state");
        json_builder_add_string_value(builder,
            clawt_enum_to_nick(CLAWT_TYPE_AGENT_STATE,
                               clawt_agent_get_state(agent)));
        json_builder_set_member_name(builder, "idle_stop_hours");
        json_builder_add_int_value(builder,
            clawt_agent_config_get_int(clawt_agent_get_config(agent),
                                       "runtime.idle_stop_hours"));
        json_builder_set_member_name(builder, "asleep");
        json_builder_add_boolean_value(builder,
            clawt_daemon_idle_is_asleep(self, clawt_agent_get_id(agent)));

        /* The Fleet page badges an agent on a fallback, as the sidebar does. */
        clawt_daemon_add_failover_members(builder, agent);

        if (days > 0) {
            json_builder_set_member_name(builder, "daily");
            json_builder_begin_array(builder);
            for (d = 0; d < days; d++) {
                json_builder_add_int_value(builder, row->daily[d]);
                fleet_daily[d] += row->daily[d];
            }
            json_builder_end_array(builder);
        }
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);

    clawt_usage_totals_add(&fleet, &job->removed);
    for (i = 0; i < days; i++)
        fleet_daily[i] += job->removed_daily[i];

    if (days > 0) {
        guint d;

        /* the fleet's spend per day, oldest first, and where each starts */
        json_builder_set_member_name(builder, "days");
        json_builder_begin_array(builder);
        for (d = 0; d < days; d++) {
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "start");
            json_builder_add_int_value(builder, job->day_starts[d]);
            json_builder_set_member_name(builder, "cost_micros");
            json_builder_add_int_value(builder, fleet_daily[d]);
            json_builder_end_object(builder);
        }
        json_builder_end_array(builder);
    }

    json_builder_set_member_name(builder, "now");
    json_builder_add_int_value(builder, job->now);
    json_builder_set_member_name(builder, "idle_hours");
    json_builder_add_int_value(builder, job->idle_hours);
    json_builder_set_member_name(builder, "daily_fleet_budget_micros");
    json_builder_add_int_value(builder,
        clawt_config_get_int(self->config,
                             "orchestration.daily_fleet_budget_micros"));

    json_builder_set_member_name(builder, "total");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "turns");
    json_builder_add_int_value(builder, fleet.turns);
    json_builder_set_member_name(builder, "input_tokens");
    json_builder_add_int_value(builder, fleet.input_tokens);
    json_builder_set_member_name(builder, "output_tokens");
    json_builder_add_int_value(builder, fleet.output_tokens);
    json_builder_set_member_name(builder, "cost_micros");
    json_builder_add_int_value(builder, fleet.cost_micros);
    json_builder_end_object(builder);

    /* the part of it no line above accounts for */
    json_builder_set_member_name(builder, "removed");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "turns");
    json_builder_add_int_value(builder, job->removed.turns);
    json_builder_set_member_name(builder, "input_tokens");
    json_builder_add_int_value(builder, job->removed.input_tokens);
    json_builder_set_member_name(builder, "output_tokens");
    json_builder_add_int_value(builder, job->removed.output_tokens);
    json_builder_set_member_name(builder, "cost_micros");
    json_builder_add_int_value(builder, job->removed.cost_micros);
    json_builder_end_object(builder);

    json_builder_set_member_name(builder, "since");
    json_builder_add_int_value(builder, job->since);

    /*
     * What the budget would refuse right now, so a client can show
     * the cap beside the spend rather than making somebody go and
     * read the config to find out what the number means.
     */
    json_builder_set_member_name(builder, "task_budget_usd");
    json_builder_add_double_value(
        builder,
        clawt_config_get_double(self->config,
                                "orchestration.task_budget_usd"));

    json_builder_end_object(builder);

    return clawt_ipc_response_new(job->request,
                                  json_builder_get_root(builder));
}

static void
summary_job_thread(GTask *task, gpointer source, gpointer data,
                   GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    summary_job_read(data);
    g_task_return_boolean(task, TRUE);
}

static void
on_summary_read(GObject *source, GAsyncResult *result, gpointer data)
{
    SummaryJob *job = g_task_get_task_data(G_TASK(result));

    (void)source;
    (void)data;

    clawt_ipc_pending_respond(g_steal_pointer(&job->pending),
                              summary_job_reply(job));
}

/*
 * Runs @thread on a worker with @job as its data, @callback landing on
 * the daemon's context.  No source object: the worker drops its
 * reference to the task, and that must never be the daemon's last --
 * each job holds its own reference to the daemon instead.
 */
void
clawt_daemon_usage_run_in_thread(ClawtDaemon *self, gpointer job,
                                 GDestroyNotify free_job,
                                 GTaskThreadFunc thread,
                                 GAsyncReadyCallback callback)
{
    g_autoptr(GTask) task = NULL;

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);

    task = g_task_new(NULL, NULL, callback, NULL);

    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(task, job, free_job);
    g_task_run_in_thread(task, thread);
}

static JsonNode *
usage_summary_start(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    GPtrArray *agents = clawt_agent_manager_list(self->agents);
    gint64 days_asked = clawt_ipc_payload_int(payload, "days", 0);
    SummaryJob *job = g_new0(SummaryJob, 1);
    guint i;

    job->daemon = g_object_ref(self);
    job->request = json_node_copy(request);
    job->since = clawt_ipc_payload_int(payload, "since", 0);
    job->days = (guint)CLAMP(days_asked, 0, 92);
    job->now = g_get_real_time() / G_USEC_PER_SEC;
    job->idle_hours = clawt_config_get_int(self->config,
                                           "orchestration.idle_hours");
    job->by_cost = g_strcmp0(clawt_ipc_payload_string(payload, "sort"),
                             "cost") == 0;

    /*
     * The Fleet page's read, on request: the last turn and the idle
     * state always (they are cheap and every caller wants them), a
     * per-day series only when asked for, since it is the part that
     * grows with the window.  Capped at a quarter so a typo cannot
     * ask for a decade of empty days.
     */
    if (job->days > 0)
        job->day_starts = clawt_usage_day_starts(job->now, job->days);
    job->removed_daily = g_new0(gint64, job->days + 1);

    /*
     * Which agents, and where: from the config, on this thread.  Read
     * every agent first, then write: "sort": "cost" orders the rows by
     * what they spent in the period, most first -- ordering is the
     * daemon's to decide, as the fleet grouping is, so the clients do
     * not each sort a list their own way.
     */
    job->rows = g_array_new(FALSE, TRUE, sizeof(UsageRow));
    g_array_set_clear_func(job->rows, usage_row_clear);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        const gchar *agent_id = clawt_agent_get_id(
            g_ptr_array_index(agents, i));
        UsageRow row = { 0 };

        row.state_dir = clawt_config_agent_state_dir(self->config, agent_id);
        if (row.state_dir == NULL)
            continue;

        row.agent_id = g_strdup(agent_id);
        if (job->days > 0)
            row.daily = g_new0(gint64, job->days);
        g_array_append_val(job->rows, row);
    }

    /* in-process, with no connection to answer later: read here */
    if (!clawt_ipc_server_can_defer(self->ipc_server) ||
        (job->pending = clawt_ipc_server_defer(self->ipc_server,
                                               request)) == NULL) {
        JsonNode *reply;

        summary_job_read(job);
        reply = summary_job_reply(job);
        summary_job_free(job);
        return reply;
    }

    clawt_daemon_usage_run_in_thread(self, job, summary_job_free,
                                     summary_job_thread, on_summary_read);
    return NULL;
}

/* One agent the ledger reads, and where. */
typedef struct {
    gchar *agent_id;
    gchar *state_dir;
} LedgerAgent;

static void
ledger_agent_free(gpointer data)
{
    LedgerAgent *agent = data;

    g_free(agent->agent_id);
    g_free(agent->state_dir);
    g_free(agent);
}

typedef struct {
    ClawtDaemon     *daemon;      /* owned */
    JsonNode        *request;     /* owned copy */
    ClawtIpcPending *pending;     /* owned until answered */
    gchar           *by;
    gchar           *only;
    gint64           since;
    gint64           credit_micros;
    gchar           *provenance;  /* when grouping reads tags */
    gchar           *tasks_db;    /* likewise */
    GPtrArray       *rules;       /* ClawtCostTagRule, owned */
    GPtrArray       *agents;      /* LedgerAgent */
    JsonNode        *body;        /* the worker's answer */
    gchar           *failure;     /* ...or why there is none */
} LedgerJob;

static void
ledger_job_free(gpointer data)
{
    LedgerJob *job = data;

    g_clear_object(&job->daemon);
    g_clear_pointer(&job->request, json_node_unref);
    g_free(job->by);
    g_free(job->only);
    g_free(job->provenance);
    g_free(job->tasks_db);
    g_clear_pointer(&job->rules, g_ptr_array_unref);
    g_clear_pointer(&job->agents, g_ptr_array_unref);
    g_clear_pointer(&job->body, json_node_unref);
    g_free(job->failure);
    g_free(job);
}

/* Disk only: the ledger, built and turned into its reply body. */
static void
ledger_job_read(LedgerJob *job)
{
    g_autoptr(ClawtUsageLedger) ledger = clawt_usage_ledger_new(job->by);
    JsonObject *object;
    guint i;

    if (job->tasks_db != NULL) {
        g_autoptr(GError) tasks_error = NULL;

        clawt_usage_ledger_set_work_rules(ledger, TRUE);
        clawt_usage_ledger_set_provenance(ledger, job->provenance);

        /*
         * A present tasks.db that cannot be read is a failed report,
         * not an empty tag table.
         */
        if (!clawt_usage_ledger_load_tasks(ledger, job->tasks_db,
                                           &tasks_error)) {
            job->failure = g_strdup_printf("usage ledger: %s",
                tasks_error != NULL ? tasks_error->message : "tasks");
            return;
        }
    }

    for (i = 0; i < job->rules->len; i++) {
        ClawtCostTagRule *rule = g_ptr_array_index(job->rules, i);

        clawt_usage_ledger_add_tag_rule(ledger, rule->origin,
                                        (const gchar *const *)rule->tags);
    }

    /* Under the ids they had; a report on one agent is about that one. */
    if (job->only == NULL) {
        g_autoptr(GPtrArray) present = g_ptr_array_new();
        g_autoptr(GPtrArray) spent = NULL;

        for (i = 0; i < job->agents->len; i++)
            g_ptr_array_add(present, ((LedgerAgent *)g_ptr_array_index(
                                          job->agents, i))->state_dir);
        spent = clawt_usage_spent_list(job->daemon->state_dir, present,
                                       job->since);
        for (i = 0; i < spent->len; i++) {
            ClawtUsageSpent *one = g_ptr_array_index(spent, i);
            LedgerAgent *agent = g_new0(LedgerAgent, 1);

            agent->agent_id = g_steal_pointer(&one->agent_id);
            agent->state_dir = g_steal_pointer(&one->dir);
            g_ptr_array_add(job->agents, agent);
        }
    }

    for (i = 0; i < job->agents->len; i++) {
        LedgerAgent *agent = g_ptr_array_index(job->agents, i);
        g_autoptr(GError) read_error = NULL;

        /* one unreadable file does not refuse a report on the rest */
        if (!clawt_usage_ledger_add_agent(ledger, agent->agent_id,
                                          agent->state_dir, job->since,
                                          &read_error))
            g_debug("usage ledger: %s: %s", agent->agent_id,
                    read_error != NULL ? read_error->message : "unknown");
    }

    job->body = clawt_usage_ledger_to_json(ledger);
    object = json_node_get_object(job->body);
    json_object_set_int_member(object, "since", job->since);

    /*
     * Paid media beside the turns: not a turn, so not in the groups,
     * but what an agent spent all the same (0.75.0).
     */
    {
        JsonObject *media = json_object_new();
        gint64 micros = 0, unpriced = 0, calls = 0;

        for (i = 0; i < job->agents->len; i++) {
            LedgerAgent *agent = g_ptr_array_index(job->agents, i);
            g_autofree gchar *path = clawt_media_spend_path(agent->state_dir);
            gint64 m = 0, u = 0, c = 0;

            clawt_media_spend_since(path, job->since, job->credit_micros,
                                    &m, &u, &c);
            micros = (m > G_MAXINT64 - micros) ? G_MAXINT64 : micros + m;
            unpriced += u;
            calls += c;
        }

        json_object_set_int_member(media, "micro_usd", micros);
        json_object_set_int_member(media, "unpriced_credits", unpriced);
        json_object_set_int_member(media, "calls", calls);
        json_object_set_object_member(object, "media", media);
    }
    json_object_set_int_member(object, "now",
                               g_get_real_time() / G_USEC_PER_SEC);
    if (job->only != NULL)
        json_object_set_string_member(object, "agent", job->only);
}

static JsonNode *
ledger_job_reply(LedgerJob *job)
{
    if (job->failure != NULL)
        return clawt_ipc_error_new(job->request, CLAWT_ERROR_FAILED,
                                   job->failure);

    return clawt_ipc_response_new(job->request, g_steal_pointer(&job->body));
}

static void
ledger_job_thread(GTask *task, gpointer source, gpointer data,
                  GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    ledger_job_read(data);
    g_task_return_boolean(task, TRUE);
}

static void
on_ledger_read(GObject *source, GAsyncResult *result, gpointer data)
{
    LedgerJob *job = g_task_get_task_data(G_TASK(result));

    (void)source;
    (void)data;

    clawt_ipc_pending_respond(g_steal_pointer(&job->pending),
                              ledger_job_reply(job));
}

/*
 * Why the agent whose shell this request comes from may not settle
 * decision @id, or NULL when it may (VENTURE #977).  NULL for a person.
 *
 * An agent does not answer what it asked itself: an approval it gives
 * itself is no approval.  It may still withdraw its own question, by
 * dismissing or deleting it, which gets it nothing (@answering FALSE).  A
 * review or a best-of pick filed as a decision is the operator's either
 * way: the reviewer of a task gives its verdict with task.review, which
 * already refuses everybody else, and closing the card would hide the
 * question from the one person it is for.
 *
 * Like every use of the name it stops a mistake, not a pretence.
 */
gchar *
clawt_daemon_decision_refusal(
	ClawtDaemon *self,
	const gchar *id,
	gboolean     answering
){
	const gchar *agent = clawt_daemon_cli_agent();
	g_autoptr(ClawtDecision) decision = NULL;
	const gchar *asker;
	const gchar *routed;

	if (agent == NULL)
		return NULL;

	if (clawt_daemon_review_owns(id) || clawt_daemon_best_of_owns(id))
		return g_strdup_printf(
			"'%s' was put to your operator, and only they decide it, in "
			"any client or their own terminal. A task's reviewer answers "
			"with `clawtilla task review`.", id);

	if (!answering)
		return NULL;

	if (self->decisions != NULL)
		decision = clawt_decision_store_get(self->decisions, id);
	asker = decision != NULL ? clawt_decision_get_agent(decision)
		: clawt_daemon_matrix_verify_agent(self, id);
	routed = decision != NULL ? clawt_decision_get_routed_to(decision) : NULL;

	if (g_strcmp0(asker, agent) != 0)
		return NULL;

	return routed != NULL && g_strcmp0(routed, agent) != 0
		? g_strdup_printf(
			"You asked '%s' yourself, so you cannot answer it. '%s', who "
			"delegated the work, or your operator can.", id, routed)
		: g_strdup_printf(
			"You asked '%s' yourself, so you cannot answer it. Your "
			"operator can, in any client or their own terminal.", id);
}

static JsonNode *
usage_ledger_start(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    GPtrArray *agents = clawt_agent_manager_list(self->agents);
    const gchar *by = clawt_ipc_payload_string(payload, "by");
    const gchar *only = clawt_ipc_payload_string(payload, "agent");
    LedgerJob *job;
    guint i;

    /*
     * Refused rather than quietly read as "agent": a client asking for a
     * grouping this daemon does not have would otherwise draw a table
     * under the wrong heading and call it the answer.
     */
    if (by != NULL && *by != '\0' && !clawt_usage_ledger_by_is_known(by))
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
            "usage.ledger groups by agent, model, origin, day, tag, "
            "agent,tag, day,tag or day,agent");

    if (only != NULL && *only != '\0' &&
        clawt_agent_manager_get(self->agents, only) == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "no such agent");

    job = g_new0(LedgerJob, 1);
    job->daemon = g_object_ref(self);
    job->request = json_node_copy(request);
    job->by = g_strdup(by);
    job->only = (only != NULL && *only != '\0') ? g_strdup(only) : NULL;
    job->since = clawt_ipc_payload_int(payload, "since", 0);
    job->credit_micros = clawt_config_get_int(self->config,
        "orchestration.meshy_credit_micros");
    job->rules = clawt_config_get_cost_tag_rules(self->config);

    if (clawt_usage_ledger_by_reads_tags(by) && self->state_dir != NULL) {
        job->provenance = g_build_filename(self->state_dir, "provenance.db",
                                           NULL);
        job->tasks_db = g_build_filename(self->state_dir, "tasks.db", NULL);
    }

    /* Which agents, and where: from the config, on this thread. */
    job->agents = g_ptr_array_new_with_free_func(ledger_agent_free);
    for (i = 0; agents != NULL && i < agents->len; i++) {
        const gchar *agent_id = clawt_agent_get_id(
            g_ptr_array_index(agents, i));
        LedgerAgent *agent;
        gchar *state_dir;

        if (job->only != NULL && g_strcmp0(job->only, agent_id) != 0)
            continue;

        state_dir = clawt_config_agent_state_dir(self->config, agent_id);
        if (state_dir == NULL)
            continue;

        agent = g_new0(LedgerAgent, 1);
        agent->agent_id = g_strdup(agent_id);
        agent->state_dir = state_dir;
        g_ptr_array_add(job->agents, agent);
    }

    /* in-process, with no connection to answer later: read here */
    if (!clawt_ipc_server_can_defer(self->ipc_server) ||
        (job->pending = clawt_ipc_server_defer(self->ipc_server,
                                               request)) == NULL) {
        JsonNode *reply;

        ledger_job_read(job);
        reply = ledger_job_reply(job);
        ledger_job_free(job);
        return reply;
    }

    clawt_daemon_usage_run_in_thread(self, job, ledger_job_free,
                                     ledger_job_thread, on_ledger_read);
    return NULL;
}

/* ── event.list, off the loop ────────────────────────────────────── */

/*
 * How many logs are read at once, and how many requests may be held.
 * A pool of its own: a subject that is nowhere in the log is looked for
 * in every day kept, and on a slow disk a client asking again and again
 * would have filled the threads every other request's work runs on.
 */
#define EVENT_READ_THREADS (2)
#define EVENT_READS_MAX    (32)

/* The most events one reply carries; it is built in memory. */
#define EVENT_LIST_MAX     (5000)

/* One daemon's event.list reads.  Main context only, but for the pool. */
struct _ClawtEventReads {
    GThreadPool  *pool;
    GCancellable *cancellable;   /* the daemon stopped */
    GQueue        jobs;          /* EventListJob, a reference each */
};

/*
 * One event.list.  @reads and @pending belong to the main context: the
 * teardown answers and clears them there, and a read that ends after it
 * -- a disk may hold one for as long as it likes -- finds nobody to
 * answer.  The worker reads the rest and writes @body.
 */
typedef struct {
    gatomicrefcount          ref_count;
    struct _ClawtEventReads *reads;       /* not owned; NULL once torn down */
    ClawtIpcPending         *pending;     /* owned until answered */
    JsonNode                *request;     /* owned */
    GMainContext            *context;     /* owned until delivered */
    ClawtEventLog           *log;         /* its own, not the daemon's */
    GCancellable            *cancellable;
    gchar                   *subject;
    guint                    limit;
    JsonNode                *body;
} EventListJob;

static void
event_list_job_unref(gpointer data)
{
    EventListJob *job = data;

    if (!g_atomic_ref_count_dec(&job->ref_count))
        return;

    g_clear_pointer(&job->request, json_node_unref);
    g_clear_pointer(&job->context, g_main_context_unref);
    g_clear_object(&job->log);
    g_clear_object(&job->cancellable);
    g_clear_pointer(&job->body, json_node_unref);
    g_free(job->subject);
    g_free(job);
}

static void
event_list_job_read(EventListJob *job)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GPtrArray) events = clawt_event_log_read_since(
        job->log, job->subject, 0, job->limit, job->cancellable);
    guint i;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "events");
    json_builder_begin_array(builder);

    for (i = 0; events != NULL && i < events->len; i++) {
        g_autoptr(JsonNode) node = clawt_ipc_event_new(
            g_ptr_array_index(events, i));
        JsonObject *frame = json_node_get_object(node);

        /*
         * The event frame's own payload, rather than a second
         * spelling of what an event is.  clawt_ipc_event_new() is
         * what a subscriber receives, so a client reading history
         * and a client receiving live events parse one shape.
         */
        json_builder_add_value(
            builder,
            json_node_ref(json_object_get_member(frame, "payload")));
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    job->body = json_builder_get_root(builder);
}

/* On the main context: the answer, unless the daemon stopped meanwhile. */
static gboolean
on_event_list_read(gpointer data)
{
    EventListJob *job = data;

    if (job->reads == NULL)
        return G_SOURCE_REMOVE;

    g_queue_remove(&job->reads->jobs, job);
    job->reads = NULL;
    clawt_ipc_pending_respond(
        g_steal_pointer(&job->pending),
        clawt_ipc_response_new(job->request, g_steal_pointer(&job->body)));
    event_list_job_unref(job);

    return G_SOURCE_REMOVE;
}

/* On a worker.  The pool's reference to @data goes with the source. */
static void
event_list_worker(gpointer data, gpointer user_data)
{
    EventListJob *job = data;
    g_autoptr(GMainContext) context = g_steal_pointer(&job->context);
    g_autoptr(GSource) source = g_idle_source_new();

    (void)user_data;

    event_list_job_read(job);

    g_source_set_priority(source, G_PRIORITY_DEFAULT);
    g_source_set_static_name(source, "clawtilla event.list");
    g_source_set_callback(source, on_event_list_read, job,
                          event_list_job_unref);
    g_source_attach(source, context);
}

static JsonNode *
event_list_start(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    struct _ClawtEventReads *reads = self->event_reads;
    gint64 limit = clawt_ipc_payload_int(payload, "limit", 200);
    g_autofree gchar *dir = g_build_filename(self->state_dir, "events", NULL);
    EventListJob *job;

    if (reads != NULL && reads->jobs.length >= EVENT_READS_MAX)
        return clawt_ipc_error_new(
            request, CLAWT_ERROR_LOOP_LIMIT,
            "the event log is already being read for many requests; "
            "try again when they are answered");

    job = g_new0(EventListJob, 1);
    g_atomic_ref_count_init(&job->ref_count);
    job->request = json_node_ref(request);
    job->log = clawt_event_log_new(dir, 0);
    job->subject = g_strdup(clawt_ipc_payload_string(payload, "subject"));
    job->limit = (guint)(limit > 0 ? MIN(limit, EVENT_LIST_MAX)
                                   : EVENT_LIST_MAX);

    /* in-process, with no connection to answer later: read here */
    if (!clawt_ipc_server_can_defer(self->ipc_server) ||
        (job->pending = clawt_ipc_server_defer(self->ipc_server,
                                               request)) == NULL) {
        JsonNode *reply;

        event_list_job_read(job);
        reply = clawt_ipc_response_new(request, g_steal_pointer(&job->body));
        event_list_job_unref(job);
        return reply;
    }

    if (reads == NULL) {
        reads = self->event_reads = g_new0(struct _ClawtEventReads, 1);
        reads->pool = g_thread_pool_new(event_list_worker, NULL,
                                        EVENT_READ_THREADS, FALSE, NULL);
        reads->cancellable = g_cancellable_new();
        g_queue_init(&reads->jobs);
    }

    job->reads = reads;
    job->cancellable = g_object_ref(reads->cancellable);
    job->context = g_main_context_ref(self->main_context != NULL
                                      ? self->main_context
                                      : g_main_context_default());
    g_queue_push_tail(&reads->jobs, job);
    g_atomic_ref_count_inc(&job->ref_count);
    g_thread_pool_push(reads->pool, job, NULL);

    return NULL;
}

void
clawt_daemon_event_reads_teardown(ClawtDaemon *self)
{
    struct _ClawtEventReads *reads;
    EventListJob *job;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    reads = g_steal_pointer(&self->event_reads);
    if (reads == NULL)
        return;

    g_cancellable_cancel(reads->cancellable);

    while ((job = g_queue_pop_head(&reads->jobs)) != NULL) {
        job->reads = NULL;
        clawt_ipc_pending_respond(
            g_steal_pointer(&job->pending),
            clawt_ipc_error_new(job->request, CLAWT_ERROR_NOT_CONNECTED,
                                "the daemon is stopping"));
        event_list_job_unref(job);
    }

    /*
     * Not waited for.  A read ends at its next chunk; one held by the
     * disk would hold the stop with it, and it touches only its own job.
     */
    g_thread_pool_free(reads->pool, FALSE, FALSE);
    g_object_unref(reads->cancellable);
    g_free(reads);
}

/*
 * Adds @decision to @out unless the reply is full; @size is what it
 * holds so far.  The first always goes in.
 */
static gboolean
decision_fits(ClawtDaemon *self, JsonArray *out, gsize *size,
              ClawtDecision *decision, gint64 now)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) node = NULL;
    gsize one;

    clawt_daemon_add_decision_object(builder, decision, now);
    node = json_builder_get_root(builder);
    clawt_daemon_fence_decision(self, json_node_get_object(node));
    one = clawt_ipc_json_size(node) + 1;

    if (json_array_get_length(out) > 0 && *size + one > CLAWT_IPC_LIST_BYTES)
        return FALSE;

    *size += one;
    json_array_add_element(out, g_steal_pointer(&node));

    return TRUE;
}

/*
 * Whether the connection of @viewer, an agent, or of the operator (NULL),
 * is shown @decision.  An agent sees what it asked itself: another's ask
 * says what that one was about to run (#1031).
 */
static gboolean
may_see_decision(const gchar *viewer, ClawtDecision *decision)
{
    return viewer == NULL ||
           g_strcmp0(clawt_decision_get_agent(decision), viewer) == 0;
}

/* How many of the open ones @agent_id asked. */
static gint64
count_open_of(ClawtDaemon *self, const gchar *agent_id)
{
    g_autoptr(GPtrArray) open = clawt_decision_store_list(self->decisions, TRUE);
    gint64 count = 0;
    guint i;

    for (i = 0; open != NULL && i < open->len; i++)
        if (may_see_decision(agent_id, g_ptr_array_index(open, i)))
            count++;

    return count;
}

/*
 * decision.reveal: what an open ask masks, to the operator who is asked.
 *
 * Not an agent's, whichever way it came: its own socket does not list the
 * verb, and a CLI in its shell on the operator's socket is refused here.
 * Nor another fleet's, which is let send fed.* frames only.
 */
static JsonNode *
handle_decision_reveal(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *plain = NULL;

    if (clawt_daemon_cli_agent() != NULL ||
        (self->ipc_server != NULL &&
         (clawt_ipc_server_get_current_agent(self->ipc_server) != NULL ||
          clawt_ipc_server_get_current_fleet(self->ipc_server) != NULL)))
        return clawt_ipc_error_new(request, CLAWT_ERROR_PERMISSION_DENIED,
                                   "what an approval masks is shown only to "
                                   "the operator");

    plain = clawt_daemon_policy_reveal(
        self, clawt_ipc_payload_string(payload, "decision"), &error);
    if (plain == NULL)
        return clawt_ipc_error_new(request, error->code, error->message);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "text");
    json_builder_add_string_value(builder, plain);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * decision.list: the open ones; with `open: false`, a page of the
 * settled ones after them, newest first; with `room`, that
 * conversation's view; with `decision`, that one alone.
 *
 * Settled decisions only accumulate, so nothing here sends all of them:
 * after some thirteen thousand the reply was over the frame's limit and
 * the history could not be read at all (VENTURE #1024).
 */
static JsonNode *
handle_decision_list(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonArray) out = json_array_new();
    const gchar *before_id = NULL;
    g_autofree gchar *next = NULL;
    const gchar *room = clawt_ipc_payload_string(payload, "room");
    const gchar *only = clawt_ipc_payload_string(payload, "decision");
    const gchar *cursor = clawt_ipc_payload_string(payload, "before");
    gboolean open_only = clawt_ipc_payload_boolean(payload, "open", TRUE);
    gint64 limit = clawt_ipc_payload_int(payload, "limit",
                                         CLAWT_DECISION_PAGE);
    gint64 before = 0;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    gboolean backwards = FALSE;
    gint64 left_out = 0;
    gsize size = 0;
    guint i;
    /*
     * Matrix verification cards are the operator's alone (VENTURE
     * #476).  A card carries the short authentication string while
     * somebody compares it; an agent reading it from its own socket
     * -- any agent, or a prompt-injected tool in one -- could hand
     * the emoji to whoever sits in the middle, which is the whole
     * attack SAS exists to stop.  So an agent's decision.list has no
     * card, and does not count them either.
     */
    const gchar *viewer = self->ipc_server != NULL
        ? clawt_ipc_server_get_current_agent(self->ipc_server) : NULL;
    gboolean operator_view = (viewer == NULL);

    if (self->decisions == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "this daemon keeps no decisions");

    limit = CLAMP(limit, 1, 1000);

    if (cursor != NULL &&
        !clawt_task_cursor_parse(cursor, &before, &before_id))
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "before must be the next of an earlier "
                                   "page");

    if (only != NULL) {
        g_autoptr(ClawtDecision) one = clawt_decision_store_get(
            self->decisions, only);

        if (one != NULL && may_see_decision(viewer, one))
            decision_fits(self, out, &size, one, now);
    } else if (room != NULL) {
        /*
         * Every state, oldest first, because a chat draws a settled
         * question where it was asked rather than dropping it out of the
         * transcript.  `open` is ignored there for the same reason.
         */
        g_autoptr(GPtrArray) asked = clawt_decision_store_list_room(
            self->decisions, room);

        /* From the newest, so what does not fit is the oldest. */
        for (i = asked != NULL ? asked->len : 0; i > 0; i--)
            if (may_see_decision(viewer, g_ptr_array_index(asked, i - 1)) &&
                !decision_fits(self, out, &size, g_ptr_array_index(asked, i - 1),
                               now))
                break;
        backwards = TRUE;
    } else {
        /* A page after the first is the rest of the settled ones. */
        g_autoptr(GPtrArray) open = (cursor == NULL)
            ? clawt_decision_store_list(self->decisions, TRUE) : NULL;
        g_autoptr(GPtrArray) settled = NULL;

        for (i = 0; open != NULL && i < open->len; i++)
            if (may_see_decision(viewer, g_ptr_array_index(open, i)) &&
                (left_out > 0 ||
                 !decision_fits(self, out, &size, g_ptr_array_index(open, i),
                                now)))
                left_out++;

        /* One more than asked for says whether there is a next page. */
        if (!open_only)
            settled = clawt_decision_store_list_settled(
                self->decisions, (guint)limit + 1, before, before_id);

        for (i = 0; settled != NULL && i < settled->len; i++) {
            ClawtDecision *one = g_ptr_array_index(settled, i);

            if (i < limit && (!may_see_decision(viewer, one) ||
                              decision_fits(self, out, &size, one, now)))
                continue;

            if (i > 0) {
                ClawtDecision *last = g_ptr_array_index(settled, i - 1);

                next = clawt_task_cursor_new(
                    clawt_decision_get_created_at(last),
                    clawt_decision_get_id(last));
            }
            break;
        }
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "decisions");
    json_builder_begin_array(builder);

    for (i = 0; i < json_array_get_length(out); i++)
        json_builder_add_value(
            builder,
            json_array_dup_element(out, backwards
                                       ? json_array_get_length(out) - i - 1
                                       : i));

    /*
     * The Matrix verification cards (VENTURE #476): open while they
     * exist, and asked from no room, so a room's view has none.
     */
    if (room == NULL && only == NULL && cursor == NULL && operator_view)
        clawt_daemon_matrix_verify_list(self, builder, now);

    json_builder_end_array(builder);
    json_builder_set_member_name(builder, "open");
    json_builder_add_int_value(
        builder, operator_view
                     ? clawt_decision_store_count_open(self->decisions) +
                           clawt_daemon_matrix_verify_count_open(self)
                     : count_open_of(self, viewer));

    /* Only when there is more, so its absence is the end. */
    if (next != NULL) {
        json_builder_set_member_name(builder, "next");
        json_builder_add_string_value(builder, next);
    }

    /*
     * The open ones this answer had no room for: they come once some of
     * those shown are settled, and are asked for by id until then.  They
     * were left out without a word.
     */
    if (left_out > 0) {
        json_builder_set_member_name(builder, "open_left_out");
        json_builder_add_int_value(builder, left_out);
        g_warning("%" G_GINT64_FORMAT " open question%s did not fit in one "
                  "answer to a client", left_out, left_out == 1 ? "" : "s");
    }

    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

JsonNode *
clawt_daemon_handle_misc(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;

    builder = json_builder_new();
    *handled = TRUE;

    /*
     * Every file one conversation carried, for the clients' Files
     * gallery.
     *
     * Read from the room's whole history, which every room keeps in
     * memory: the attachment directory is shared by all conversations
     * and records nothing about which one a file came from, while each
     * message's block says exactly that.  `room` takes a room id or an
     * agent id (resolved to the operator's direct room with it, as
     * room.history does); `agent` takes only an agent.
     */
    if (g_strcmp0(kind, "attachment.list") == 0) {
        const gchar *room_id = clawt_ipc_payload_string(payload, "room");
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtRoom *room = NULL;
        g_autoptr(GPtrArray) history = NULL;
        g_autoptr(GPtrArray) items = NULL;
        guint i;

        if (room_id != NULL)
            room = clawt_room_manager_get(self->rooms, room_id);

        /*
         * An agent's conversation is its direct room with the operator,
         * named by the room manager rather than spelled here: a direct
         * room's id is derived, and a second spelling of the rule is a
         * second chance to name a room that does not exist.
         */
        if (room == NULL) {
            const gchar *agent = (agent_id != NULL) ? agent_id : room_id;

            if (agent != NULL &&
                clawt_agent_manager_get(self->agents, agent) != NULL)
                room = clawt_room_manager_get_direct(self->rooms, "user",
                                                     agent);
        }

        if (room_id == NULL && agent_id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which room or agent?");

        if (room == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such room or agent");

        history = clawt_room_get_history(room, 0);
        items = clawt_attachment_list(self->attachment_dir, history);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "room");
        json_builder_add_string_value(builder, clawt_room_get_id(room));
        json_builder_set_member_name(builder, "items");
        json_builder_begin_array(builder);

        for (i = 0; i < items->len; i++) {
            ClawtAttachmentItem *item = g_ptr_array_index(items, i);

            json_builder_begin_object(builder);

            /* `id` or `path`, whichever the block named the file by */
            if (item->id != NULL) {
                json_builder_set_member_name(builder, "id");
                json_builder_add_string_value(builder, item->id);
            }

            if (item->path != NULL) {
                json_builder_set_member_name(builder, "path");
                json_builder_add_string_value(builder, item->path);
            }

            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, item->name);
            json_builder_set_member_name(builder, "kind");
            json_builder_add_string_value(builder, item->kind);
            json_builder_set_member_name(builder, "bytes");
            json_builder_add_int_value(builder, item->bytes);
            json_builder_set_member_name(builder, "exists");
            json_builder_add_boolean_value(builder, item->exists);
            json_builder_set_member_name(builder, "message");
            json_builder_add_string_value(builder, item->message);
            json_builder_set_member_name(builder, "sender");
            json_builder_add_string_value(builder, item->sender);
            json_builder_set_member_name(builder, "ts");
            json_builder_add_int_value(builder, item->ts);
            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    /*
     * A small picture of one stored file, for a gallery tile.
     *
     * A PDF's first page as a PNG (poppler, when this build has it); a
     * text file's first lines as `text`.  Pictures are not drawn here --
     * the clients already decode images at thumbnail size from
     * attachment.get -- and anything else has no thumbnail.  The id is
     * checked by clawt_attachment_path() before any file is opened, and
     * `size` is clamped, so a request cannot name a path or a surface
     * of its own choosing.
     */
    if (g_strcmp0(kind, "attachment.thumbnail") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "id");
        guint size = clawt_attachment_thumbnail_size(
            clawt_ipc_payload_int(payload, "size", 0));
        g_autofree gchar *path = NULL;
        g_autofree gchar *name = NULL;
        const gchar *file_kind;

        if (id == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "which attachment?");

        if (self->attachment_dir == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this daemon keeps no attachments");

        path = clawt_attachment_path(self->attachment_dir, id);

        if (path == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "that is not an attachment id");

        if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such attachment");

        name = clawt_attachment_name(id);
        file_kind = clawt_attachment_kind(name);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, id);
        json_builder_set_member_name(builder, "kind");
        json_builder_add_string_value(builder, file_kind);

        if (g_strcmp0(file_kind, "text") == 0) {
            g_autofree gchar *text = clawt_attachment_text_head(
                self->attachment_dir, id, 12, &error);

            if (text == NULL)
                return clawt_ipc_error_new(request, error->code,
                                           error->message);

            json_builder_set_member_name(builder, "text");
            json_builder_add_string_value(builder, text);
        } else if (g_strcmp0(file_kind, "pdf") == 0) {
            guint width = 0;
            guint height = 0;
            g_autoptr(GBytes) png = clawt_attachment_thumbnail(
                self->attachment_dir, id, size, &width, &height, &error);
            g_autofree gchar *encoded = NULL;
            gsize length = 0;
            const guchar *data;

            if (png == NULL)
                return clawt_ipc_error_new(request, error->code,
                                           error->message);

            data = g_bytes_get_data(png, &length);
            encoded = g_base64_encode(data, length);

            json_builder_set_member_name(builder, "mime");
            json_builder_add_string_value(builder, "image/png");
            json_builder_set_member_name(builder, "width");
            json_builder_add_int_value(builder, (gint64)width);
            json_builder_set_member_name(builder, "height");
            json_builder_add_int_value(builder, (gint64)height);
            json_builder_set_member_name(builder, "base64");
            json_builder_add_string_value(builder, encoded);
        } else {
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_NOT_SUPPORTED,
                g_strcmp0(file_kind, "image") == 0
                    ? "a picture is its own thumbnail: fetch it with "
                      "attachment.get"
                    : "there is no thumbnail for this kind of file");
        }

        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "decision.list") == 0)
        return handle_decision_list(self, request, payload);

    if (g_strcmp0(kind, "decision.reveal") == 0)
        return handle_decision_reveal(self, request, payload);

    if (g_strcmp0(kind, "decision.answer") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "decision");
        const gchar *answer = clawt_ipc_payload_string(payload, "answer");
        const gchar *via = clawt_ipc_payload_string(payload, "via");
        g_autoptr(ClawtDecision) settled = NULL;
        g_autoptr(ClawtSkillProposal) proposal = NULL;
        g_autoptr(GError) answer_error = NULL;

        if (self->decisions == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this daemon keeps no decisions");

        if (id == NULL || answer == NULL || *answer == '\0')
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_INVALID_ARGUMENT,
                "answering needs a decision and an answer");

        /*
         * Refused where it arrives: a surface nobody can name would be
         * stored and then drawn as a blank in every view of the
         * decision, which is a refusal postponed to where it cannot be
         * explained.
         */
        if (!clawt_decision_via_is_known(via))
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_INVALID_ARGUMENT,
                "'via' is chat, inbox or cli");

        {
            g_autofree gchar *refusal = clawt_daemon_decision_refusal(
                self, id, TRUE);

            if (refusal != NULL)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_PERMISSION_DENIED, refusal);
        }

        /* A Matrix verification card is answered to its agent (#476). */
        if (clawt_daemon_matrix_verify_owns(id))
            return clawt_daemon_matrix_verify_answer(self, request, id,
                                                     answer, via);

        /*
         * A skill proposal is carried out before its decision is
         * settled, so a refusal -- a draft changed since it was
         * reviewed, an "edit" with no text -- leaves the question open
         * for another answer instead of reporting one that did nothing.
         */
        if (clawt_skill_proposal_id_is_valid(id)) {
            g_autoptr(ClawtDecision) open = clawt_decision_store_get(self->decisions, id);

            if (open != NULL &&
                clawt_decision_get_state(open) == CLAWT_DECISION_OPEN) {
                if (!clawt_daemon_skill_proposal_check_answer(self, id, answer,
                                                              &answer_error))
                    return clawt_ipc_error_new(request, answer_error->code,
                                               answer_error->message);

                proposal = clawt_daemon_skill_proposal_answer(self, id, answer,
                                                              &answer_error);
                if (proposal == NULL)
                    return clawt_ipc_error_new(request, answer_error->code,
                                               answer_error->message);
            }
        }

        /*
         * The check and the write happen inside one call on the
         * daemon's one main context, so two presses -- a double tap, or
         * the inline view and the inbox at once -- are ordered here, and
         * the second is refused with what the first one did.  The code
         * is passed through so a press on a deleted decision reads as
         * NOT_FOUND rather than as a generic failure.
         */
        settled = clawt_decision_store_answer_from(
            self->decisions, id, answer, via, clawt_daemon_cli_agent(),
            &answer_error);

        if (settled == NULL)
            return clawt_ipc_error_new(request, answer_error->code,
                                       answer_error->message);

        /*
         * And it goes back to whoever asked.
         *
         * Without this the inbox is a suggestion box: the operator
         * answers into the void and the agent never learns.  Routed as
         * an ordinary message so it costs the agent a turn and reaches
         * it through the machinery everything else uses -- and carrying
         * the task id, so an answer that arrives after the agent has
         * moved on can still be attached to what it was about.
         */
        /*
         * A policy question has a call waiting on it, not a turn: the
         * answer releases (or refuses) that call, and a message as well
         * would tell the agent twice and cost it a turn to read.
         */
        /*
         * A proposal has told its agent already, in its own words; and a
         * rebuild request is answered by doing it, or by saying it was
         * not done -- not by quoting the answer back.
         */
        if (proposal == NULL &&
            !clawt_daemon_rebuild_settle(self, settled, "answered") &&
            !clawt_daemon_office_generate_settle(self, settled, "answered") &&
            !clawt_daemon_policy_settle(self, settled, "answered") &&
            !clawt_daemon_review_settle(self, settled, "answered") &&
            !clawt_daemon_best_of_settle(self, settled, "answered") &&
            !clawt_daemon_federation_hold_settle(self, settled, "answered"))
            clawt_daemon_deliver_decision_answer(self, settled);

        /*
         * And back to whichever system staged the change, if one did.
         *
         * A decision raised from VENTURE's queue is only half answered
         * by telling the agent: the change is still sitting there
         * waiting for an approve or a reject, and venture drops it
         * unanswered when its own TTL runs out.  The bridge takes the
         * ones that are its own and says so; every other decision
         * answers here exactly as it always did.
         */
        clawt_daemon_venture_answer(self, settled);

        clawt_daemon_publish_decision_settled(self, settled, "answered");

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "decision");
        clawt_daemon_add_decision_object(builder, settled,
                                         g_get_real_time() / G_USEC_PER_SEC);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request,
                                      json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "decision.dismiss") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "decision");
        g_autoptr(ClawtDecision) dismissed = NULL;
        g_autoptr(GError) dismiss_error = NULL;

        if (self->decisions == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this daemon keeps no decisions");

        /*
         * Refused here, in words: the store's precondition returns FALSE
         * without an error, and the answer below read its message -- a
         * request with no payload, or a decision that is not a string,
         * crashed the daemon (VENTURE #445).
         */
        if (id == NULL || *id == '\0')
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "dismissing needs a decision: "
                                       "\"decision\", its id");

        {
            g_autofree gchar *refusal = clawt_daemon_decision_refusal(
                self, id, FALSE);

            if (refusal != NULL)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_PERMISSION_DENIED, refusal);
        }

        if (clawt_daemon_matrix_verify_owns(id))
            return clawt_daemon_matrix_verify_refuse_close(self, request, id);

        /*
         * Read before it is dismissed, because the turn budget it was
         * holding has to be released and only the record says whose turn
         * that was.  A dismissal that did not release would leave the
         * agent's clock parked for ever on a question nobody is going to
         * answer, which is a turn that can never time out.
         */
        dismissed = clawt_decision_store_get(self->decisions, id);

        if (!clawt_decision_store_dismiss(self->decisions, id,
                                          &dismiss_error))
            return clawt_ipc_error_new(request,
                                       dismiss_error != NULL
                                       ? dismiss_error->code
                                       : CLAWT_ERROR_NOT_FOUND,
                                       dismiss_error != NULL
                                       ? dismiss_error->message
                                       : "that decision could not be "
                                         "dismissed");

        if (dismissed != NULL) {
            /* settle() releases its own hold; anything else is released here. */
            if (!clawt_daemon_rebuild_settle(self, dismissed, "dismissed") &&
                !clawt_daemon_office_generate_settle(self, dismissed, "dismissed") &&
                !clawt_daemon_policy_settle(self, dismissed, "dismissed") &&
                !clawt_daemon_federation_hold_settle(self, dismissed, "dismissed"))
                clawt_daemon_turn_release(self,
                                          clawt_decision_get_agent(dismissed));
            /* a draft nobody will be asked about again is rejected */
            if (clawt_decision_get_state(dismissed) == CLAWT_DECISION_OPEN)
                clawt_daemon_skill_proposal_withdraw(self, dismissed);
            clawt_daemon_publish_decision_settled(self, dismissed, "dismissed");
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "dismissed");
        json_builder_add_string_value(builder, id);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request,
                                      json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "decision.delete") == 0) {
        const gchar *id = clawt_ipc_payload_string(payload, "decision");
        g_autoptr(ClawtDecision) deleted = NULL;
        g_autoptr(GError) delete_error = NULL;
        g_autoptr(ClawtEvent) event = NULL;

        if (self->decisions == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this daemon keeps no decisions");
        if (id == NULL || *id == '\0')
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "deleting needs a decision");

        {
            g_autofree gchar *refusal = clawt_daemon_decision_refusal(
                self, id, FALSE);

            if (refusal != NULL)
                return clawt_ipc_error_new(
                    request, CLAWT_ERROR_PERMISSION_DENIED, refusal);
        }

        if (clawt_daemon_matrix_verify_owns(id))
            return clawt_daemon_matrix_verify_refuse_close(self, request, id);

        /*
         * Read first, for the same reason dismiss does: an open question
         * may be holding an agent's turn clock or a policy call, and only
         * the record says whose.  Forgetting the row without releasing
         * them would leave a turn that can never time out and a call that
         * waits for ever on a question that no longer exists anywhere.
         */
        deleted = clawt_decision_store_get(self->decisions, id);

        if (!clawt_decision_store_delete(self->decisions, id, &delete_error))
            return clawt_ipc_error_new(request, delete_error->code,
                                       delete_error->message);

        if (deleted != NULL &&
            clawt_decision_get_state(deleted) == CLAWT_DECISION_OPEN) {
            if (!clawt_daemon_rebuild_settle(self, deleted, "deleted") &&
                !clawt_daemon_office_generate_settle(self, deleted, "deleted") &&
                !clawt_daemon_policy_settle(self, deleted, "deleted") &&
                !clawt_daemon_federation_hold_settle(self, deleted, "deleted"))
                clawt_daemon_turn_release(self,
                                          clawt_decision_get_agent(deleted));
            clawt_daemon_skill_proposal_withdraw(self, deleted);
            /* only an open one was counted, so only it may bring a badge down */
            clawt_daemon_publish_decision_settled(self, deleted, "deleted");
        }

        /*
         * Every list holding the row has to drop it, settled or not --
         * decision.settled says "no longer waiting", which for an
         * already-answered row is not news and would double-count.
         */
        if (self->bus != NULL) {
            event = clawt_event_new("decision.deleted",
                                    deleted != NULL
                                        ? clawt_decision_get_agent(deleted)
                                        : NULL);
            clawt_event_set_detail(event, "decision", id);
            /* so a chat drawing it inline can take it out of the room too */
            if (deleted != NULL)
                clawt_event_set_detail(event, "room",
                                       clawt_decision_get_room(deleted));
            clawt_event_bus_publish(self->bus, event);
        }

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "deleted");
        json_builder_add_string_value(builder, id);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request,
                                      json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "event.list") == 0) {
        /*
         * What the fleet has been doing, from the log that has been
         * recording it all along.
         *
         * ClawtEventLog has written every published event to NDJSON
         * since the daemon was written, sweeps on `daemon.event_log_days`
         * -- and was read back by nobody.  A client can hold the recent
         * ones in memory; anything older than that was on disk and
         * unreachable, which is why diagnosing a message loop meant
         * running sqlite3 and grep on the host.
         *
         * Fleet-wide unless a subject is named, because the case that
         * sends somebody to the shell is watching several agents at
         * once.
         */
        if (self->log == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this daemon keeps no event log");

        return event_list_start(self, request, payload);
    }

    /* ── usage ── */
    if (g_strcmp0(kind, "usage.summary") == 0)
        return usage_summary_start(self, request, payload);

    if (g_strcmp0(kind, "usage.ledger") == 0)
        return usage_ledger_start(self, request, payload);

    if (g_strcmp0(kind, "exchange.list") == 0) {
        g_autoptr(GPtrArray) entries = NULL;
        guint i;

        if (self->exchange == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this fleet has no exchange "
                                       "directory");

        entries = clawt_exchange_list(self->exchange,
                                      clawt_ipc_payload_string(payload,
                                                               "path"));

        if (entries == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such directory in the exchange");

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "entries");
        json_builder_begin_array(builder);

        for (i = 0; i < entries->len; i++)
            json_builder_add_string_value(builder,
                                          g_ptr_array_index(entries, i));

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    /*
     * One call an agent is about to make, judged by its action rules.
     *
     * Asked by the routes that are not clawtilla's own tools: the Claude
     * Code PreToolUse hook (the CLI's Bash, Write, ...) and the connector
     * and desktop relays. Each names the tool as the agent called it and,
     * when it knows better than the native table, the class. Deferred,
     * because `ask` waits for a person and `review` for a model.
     */
    if (g_strcmp0(kind, "policy.check") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        const gchar *tool = clawt_ipc_payload_string(payload, "tool");
        const gchar *class_nick = clawt_ipc_payload_string(payload, "class");
        g_autofree gchar *summary = NULL;
        g_autofree gchar *plain = NULL;
        ClawtAgentConfig *config;
        ClawtActionClass action = CLAWT_ACTION_EXEC;
        ClawtPolicyMode mode;
        g_autofree gchar *rule = NULL;
        gint parsed = 0;
        gboolean declared = FALSE;
        ClawtIpcPending *pending;

        if (agent_id == NULL || tool == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "agent and tool are both required");
        /*
         * A token, when one is sent, must be the agent's. The relays send
         * none -- they run from the agent's own CLI with no token to hand
         * -- and are let in on the strength of the socket, which is the
         * user's alone: a check can only ever restrict the caller.
         */
        if (clawt_ipc_payload_string(payload, "token") != NULL &&
            !clawt_daemon_authenticate_agent(agent_id,
                                             clawt_ipc_payload_string(payload, "token"),
                                             self))
            return clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
                                       "that is not this agent's token");

        /*
         * The asker words it and this keeps it readable: it becomes a
         * question in the inbox, and one with no end hides its own rule.
         */
        if (clawt_ipc_payload_string(payload, "summary") != NULL) {
            const gchar *said = clawt_ipc_payload_string(payload, "summary");
            const gchar *whole = clawt_ipc_payload_string(payload, "plain");

            /* What it masks, bounded the same way and only ever kept. */
            if (whole != NULL && clawt_policy_text_is_masked(said))
                plain = clawt_utf8_cap(whole, CLAWT_POLICY_CALL_MAX_BYTES * 2);

            summary = clawt_utf8_cap(said, CLAWT_POLICY_CALL_MAX_BYTES * 2);
            if (strlen(said) > CLAWT_POLICY_CALL_MAX_BYTES * 2) {
                gchar *cut = g_strdup_printf(
                    "%s [... %" G_GSIZE_FORMAT " more bytes not shown]",
                    summary, strlen(said) - strlen(summary));

                g_free(summary);
                summary = cut;
            }
        }

        config = clawt_config_get_agent(self->config, agent_id);

        /*
         * clawtilla's own tools, reached through the CLI's MCP client,
         * are gated by the daemon when they arrive at tool.rpc; asking
         * here as well would ask a person twice for one call.
         */
        if (clawt_policy_native_is_clawtilla(tool)) {
            mode = CLAWT_POLICY_ALLOW;
        } else {
            if (class_nick != NULL &&
                clawt_enum_from_nick(CLAWT_TYPE_ACTION_CLASS, class_nick, &parsed)) {
                action = (ClawtActionClass)parsed;
                declared = TRUE;
            } else if (!clawt_mcp_tools_action_class(tool, &action))
                action = clawt_policy_class_for_native_tool(tool);
            mode = clawt_policy_mode_for(config, tool, action, &rule);

            /* A read-only routine's room outranks every rule. */
            if (action != CLAWT_ACTION_READ &&
                clawt_mcp_tools_turn_is_read_only(self->mcp_tools, agent_id,
                                                  clawt_ipc_payload_string(payload, "room"))) {
                g_free(rule);
                rule = g_strdup("this is a read-only routine run; report what you find "
                                "with clawtilla_ask_decision instead of acting on it");
                mode = CLAWT_POLICY_DENY;
            }

            /*
             * Nor may a consultation's own CLI act: its Bash, its edits,
             * a connector's writes.  The clawtilla tools it was offered
             * already leave these out; this is the same rule for the
             * tools clawtilla does not list.
             */
            if (mode != CLAWT_POLICY_DENY &&
                clawt_mcp_tools_consult_withholds(tool, action) &&
                clawt_mcp_tools_turn_is_consult(self->mcp_tools, agent_id,
                                                clawt_ipc_payload_string(payload, "room"))) {
                g_free(rule);
                rule = g_strdup(CLAWT_CONSULT_RULE);
                mode = CLAWT_POLICY_DENY;
            }

            /*
             * Work done for another fleet is capped by that fleet's grant
             * (0.69.0): the stricter of the two answers, named as the cap
             * when it is the cap that decided.
             */
            {
                ClawtPolicyMode cap = clawt_daemon_federation_cap(
                    self, agent_id, clawt_ipc_payload_string(payload, "room"), tool, action);
                ClawtPolicyMode both = clawt_fed_policy_stricter(mode, cap);

                if (both != mode) {
                    g_free(rule);
                    rule = g_strdup("this turn works for a linked fleet, and its grant "
                                    "caps what may be done for it (docs/federation.org#caps)");
                    mode = both;
                }
            }

            /*
             * A rehearsal's copy (VENTURE #148): the same judgement as
             * clawtilla's own tools get, from the same classifier the
             * outward mark below reads.  A refusal stands; a call that
             * reaches outside the fleet is stubbed; a rule that would
             * ask a person is refused, since a person is outside it.
             * The CLI's own Bash and edits are not outward here, and
             * run -- inside the copy's sandbox, on the copy's files.
             */
            if (mode != CLAWT_POLICY_DENY &&
                clawt_daemon_rehearsal_of(self, agent_id) != NULL) {
                /*
                 * Not the class the caller declared (security review of
                 * #148, round 3).  `class` is the asker's word, and
                 * policy.check is an agent verb on the socket a copy's
                 * box holds: a `read` -- or any class whose label skips
                 * the name test -- would let anything in the box wave a
                 * write through.  The relays only ever say `external`
                 * or `desktop_input`, so a declared class is judged as
                 * `external` (by the tool's name, as the relay itself
                 * judges it) unless it is a screen; a class the daemon
                 * worked out from its own tables stands.
                 */
                ClawtActionClass judged =
                    (declared && action != CLAWT_ACTION_DESKTOP_INPUT)
                        ? CLAWT_ACTION_EXTERNAL : action;
                g_autofree gchar *label =
                    clawt_mcp_tools_relay_outward_label(tool, judged);

                if (label != NULL) {
                    g_free(rule);
                    rule = g_steal_pointer(&label);
                    mode = CLAWT_POLICY_STUB;
                } else if (mode != CLAWT_POLICY_ALLOW) {
                    gchar *was = rule;

                    rule = g_strdup_printf("a rehearsal cannot ask the operator; "
                                           "the rule '%s' would have",
                                           was != NULL ? was : "?");
                    g_free(was);
                    mode = CLAWT_POLICY_DENY;
                }
            }
        }

        /*
         * Every call a rehearsal's copy makes through this door is in
         * its report: what was asked, and what became of it.
         */
        if (clawt_daemon_rehearsal_of(self, agent_id) != NULL) {
            g_autoptr(JsonObject) asked = json_object_new();

            json_object_set_string_member(asked, "summary",
                                          summary != NULL ? summary : tool);
            clawt_daemon_rehearsal_note_call(
                self, agent_id, clawt_ipc_payload_string(payload, "room"), tool,
                mode == CLAWT_POLICY_STUB ? CLAWT_REHEARSAL_STUB
                : mode == CLAWT_POLICY_DENY ? CLAWT_REHEARSAL_DENIED
                : CLAWT_REHEARSAL_RUN,
                mode == CLAWT_POLICY_ALLOW ? NULL : rule, asked);
        }

        /*
         * A stub's answer: not allowed -- nothing may run -- and said so
         * as a rehearsal, with what it would have done.  A relay that
         * understands `stub` answers the agent with a synthetic success
         * instead of a refusal; the CLI's hook can only refuse, and its
         * reason tells the model to carry on as if it had succeeded.
         */
        if (mode == CLAWT_POLICY_STUB) {
            g_autoptr(JsonBuilder) answer = json_builder_new();
            g_autofree gchar *reason = g_strdup_printf(
                "This is a rehearsal: the call was recorded and not made (%s). "
                "Carry on as if it had succeeded.", rule);

            json_builder_begin_object(answer);
            json_builder_set_member_name(answer, "allowed");
            json_builder_add_boolean_value(answer, FALSE);
            json_builder_set_member_name(answer, "stub");
            json_builder_add_boolean_value(answer, TRUE);
            json_builder_set_member_name(answer, "label");
            json_builder_add_string_value(answer, rule);
            json_builder_set_member_name(answer, "reason");
            json_builder_add_string_value(answer, reason);
            json_builder_end_object(answer);
            return clawt_ipc_response_new(request, json_builder_get_root(answer));
        }

        /*
         * A call a relay is about to pass on, marked on the agent's turn
         * when it reaches outside the fleet -- a connector's write, a
         * click.  Here, before the call, because a relay reports nothing
         * after it: a call that then fails is counted anyway, which is
         * the direction that costs a rerun rather than a second email.
         * Not for a denial, which did nothing.
         */
        /*
         * An MCP app's own call (`origin: app`) is not the agent's turn
         * reaching outward: the person pressed something in the app, and
         * marking whichever turn happens to be running would make a
         * restart refuse to rerun work the agent never did.
         */
        if (mode != CLAWT_POLICY_DENY &&
            g_strcmp0(clawt_ipc_payload_string(payload, "origin"),
                      "app") != 0) {
            g_autofree gchar *outward =
                clawt_mcp_tools_relay_outward_label(tool, action);
            ClawtAgent *caller = clawt_agent_manager_get(self->agents, agent_id);

            if (outward != NULL && caller != NULL &&
                !clawt_policy_native_is_clawtilla(tool))
                clawt_agent_mark_outward(caller,
                    clawt_ipc_payload_string(payload, "room"), outward);
        }

        if (mode == CLAWT_POLICY_ALLOW || mode == CLAWT_POLICY_DENY) {
            g_autoptr(JsonBuilder) answer = json_builder_new();

            json_builder_begin_object(answer);
            json_builder_set_member_name(answer, "allowed");
            json_builder_add_boolean_value(answer, mode == CLAWT_POLICY_ALLOW);
            if (mode == CLAWT_POLICY_DENY) {
                g_autofree gchar *reason = g_strdup_printf(
                    "Refused by the action rule '%s'. This is a standing rule, not "
                    "a mistake in your call: do not retry it.", rule);

                json_builder_set_member_name(answer, "reason");
                json_builder_add_string_value(answer, reason);
            }
            json_builder_end_object(answer);
            return clawt_ipc_response_new(request, json_builder_get_root(answer));
        }

        pending = clawt_ipc_server_defer(self->ipc_server, request);
        if (pending == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered later");

        clawt_daemon_policy_request_masked(
            self, agent_id, tool, action, mode, rule,
            summary != NULL ? summary : tool, plain, on_policy_check_reply,
            pending);
        return NULL;
    }

    if (g_strcmp0(kind, "tool.rpc") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        const gchar *token = clawt_ipc_payload_string(payload, "token");
        JsonNode *rpc = (payload != NULL &&
                         json_object_has_member(payload, "request"))
                        ? json_object_get_member(payload, "request") : NULL;
        g_autoptr(JsonNode) rpc_response = NULL;

        /*
         * The orchestration tools, reachable over IPC.
         *
         * `room` says which of the agent's conversations the call
         * belongs to.  clawtilla-mcp-server reads it from the
         * environment libreclaw set on the CLI that spawned it -- one
         * room per session -- so it is the runtime's answer rather than
         * the model's.  Absent from an older runtime, and the tools fold
         * across the agent's running turns instead.
         *
         * They were served only over the agent's link, as mcp.request
         * frames -- which assumed something on the agent side would
         * relay them into its AI session. Nothing did, and nothing
         * could: an agent runs a CLI whose only way of being given
         * tools is an --mcp-config pointing at a real MCP server. This
         * is the verb clawtilla-mcp-server speaks so that server can
         * exist.
         */
        if (agent_id == NULL || rpc == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "agent and request are both required");

        /*
         * The agent's own token, checked the same way the link checks
         * it. The socket's permissions are the first line; this stops
         * one agent on this machine calling tools as another.
         */
        if (!clawt_daemon_authenticate_agent(agent_id, token, self))
            return clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
                                       "that is not this agent's token");

        /*
         * computer.exec waits for a command the agent chose, so it is
         * answered from a worker thread rather than from here.  A
         * handler that waited would hold the daemon's main context for
         * the length of that command -- a build, a test run, something
         * reading from a terminal that is not there -- and while it did,
         * every other agent's link, every client, the event stream and
         * the daemon's own SIGTERM would go unserved.  That is the
         * documented rule about IPC handlers and the network, met on the
         * one path where the wait is not a round trip but an arbitrary
         * command.
         */
        /*
         * A call from a turn on one of the agent's own channels says so
         * (since 0.34.2): remembered, so an answer to something asked
         * from that conversation can be handed back into it.
         */
        {
            const gchar *channel = clawt_ipc_payload_string(payload,
                                                            "channel");
            ClawtAgent *caller = (self->agents != NULL)
                ? clawt_agent_manager_get(self->agents, agent_id) : NULL;

            if (caller != NULL && channel != NULL &&
                g_strcmp0(channel, "clawtilla") != 0)
                clawt_agent_note_channel_room(caller,
                    clawt_ipc_payload_string(payload, "room"), channel,
                    clawt_ipc_payload_string(payload, "peer"));
        }

        if (clawt_mcp_tools_call_defers_in_room(
                self->mcp_tools, agent_id,
                clawt_ipc_payload_string(payload, "room"), rpc)) {
            ClawtIpcPending *pending =
                clawt_ipc_server_defer(self->ipc_server, request);

            if (pending == NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                           "this request cannot be "
                                           "answered later");

            clawt_mcp_tools_call_async(
                self->mcp_tools, agent_id,
                clawt_ipc_payload_string(payload, "room"), rpc,
                clawt_daemon_on_tool_rpc_finished, pending);

            return NULL;
        }

        rpc_response = clawt_mcp_tools_call(self->mcp_tools, agent_id,
                                            clawt_ipc_payload_string(payload,
                                                                     "room"),
                                            rpc);

        if (rpc_response == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "the tool produced no response");

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "response");
        json_builder_add_value(builder, json_node_ref(rpc_response));
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "model.list") == 0) {
        const ClawtProviderInfo *catalog;
        gboolean refresh = clawt_ipc_payload_boolean(payload, "refresh",
                                                      FALSE);
        gsize n_providers = 0;
        gsize i;

        catalog = clawt_model_catalog_get(&n_providers);

        /*
         * A stale cache is refreshed behind this request rather than
         * during it. The caller gets whatever is known now; the next
         * one gets the fresh answer.
         */
        if (refresh &&
            (self->model_cache_at == 0 ||
             g_get_monotonic_time() - self->model_cache_at >
                 (gint64)MODEL_CACHE_TTL_SECONDS * G_USEC_PER_SEC))
            clawt_daemon_warm_model_cache(self);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "providers");
        json_builder_begin_array(builder);

        for (i = 0; i < n_providers; i++) {
            gsize j;

            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "id");
            json_builder_add_string_value(builder, catalog[i].id);
            json_builder_set_member_name(builder, "label");
            json_builder_add_string_value(builder, catalog[i].label);

            if (catalog[i].note != NULL) {
                json_builder_set_member_name(builder, "note");
                json_builder_add_string_value(builder, catalog[i].note);
            }

            /*
             * Passed on so a client knows to offer a way to type a name
             * that is not listed.  The catalogue is curated and goes
             * stale; nothing validates against it.
             */
            json_builder_set_member_name(builder, "open_ended");
            json_builder_add_boolean_value(builder, catalog[i].open_ended);

            /*
             * Whether libreclaw can actually run an agent on this
             * provider.  Its provider table is command-line only and
             * rewrites anything else to claude-code with a warning, so a
             * client that offers every provider here lets someone pick
             * OpenAI and quietly get Claude Code with "gpt-4o" in the
             * model field.
             */
            json_builder_set_member_name(builder, "agent");
            json_builder_add_boolean_value(builder, catalog[i].agent);

            /*
             * Whether this provider can be given tools, which decides
             * whether it can design an agent.  A client that offers
             * every provider for designing offers ones that will be
             * refused after the person has filled in the whole form.
             */
            json_builder_set_member_name(builder, "tools");
            json_builder_add_boolean_value(builder, catalog[i].tools);

            json_builder_set_member_name(builder, "models");
            json_builder_begin_array(builder);

            /*
             * The provider's own list, when asked for and reachable.
             *
             * The hardcoded table goes stale -- it offered grok-3 and
             * grok-4 well after 4.5 and 4.6 had shipped -- so a person
             * choosing a model should be shown what the provider
             * actually runs. Falls back to the table rather than
             * failing: no key, or no network, is not a reason to offer
             * nothing.
             */
            if (refresh && catalog[i].tools) {
                /*
                 * From the cache, never by asking now.  Asking here made
                 * the request take as long as the slowest provider, and
                 * both the new-agent dialog and the agent inspector ask
                 * on every build -- so pressing + or clicking an agent
                 * appeared to hang.
                 */
                GStrv live = g_hash_table_lookup(self->model_cache,
                                                  catalog[i].id);

                if (live != NULL && live[0] != NULL) {
                    gsize k;

                    for (k = 0; live[k] != NULL; k++) {
                        json_builder_begin_object(builder);
                        json_builder_set_member_name(builder, "id");
                        json_builder_add_string_value(builder, live[k]);
                        json_builder_set_member_name(builder, "label");
                        json_builder_add_string_value(builder, live[k]);
                        json_builder_end_object(builder);
                    }

                    json_builder_end_array(builder);
                    json_builder_set_member_name(builder, "live");
                    json_builder_add_boolean_value(builder, TRUE);
                    json_builder_end_object(builder);
                    continue;
                }
            }

            for (j = 0; j < catalog[i].n_models; j++) {
                json_builder_begin_object(builder);
                json_builder_set_member_name(builder, "id");
                json_builder_add_string_value(builder,
                                              catalog[i].models[j].id);
                json_builder_set_member_name(builder, "label");
                json_builder_add_string_value(builder,
                                              catalog[i].models[j].label);

                if (catalog[i].models[j].note != NULL) {
                    json_builder_set_member_name(builder, "note");
                    json_builder_add_string_value(
                        builder, catalog[i].models[j].note);
                }

                json_builder_end_object(builder);
            }

            json_builder_end_array(builder);
            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    *handled = FALSE;
    return NULL;
}
