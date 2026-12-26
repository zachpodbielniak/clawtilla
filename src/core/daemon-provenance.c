/*
 * daemon-provenance.c - `clawtilla why`: from a line to the request
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #149.  The library keeps the ledger and reads git
 * (task/clawt-provenance.h); this file is what only the daemon can do:
 *
 * - feed the ledger -- streamed steps (daemon-step.c calls in), the
 *   bus's computer.exec, and every clawtilla tool call through the
 *   tools' provenance hook;
 * - tell a task's checkout which turn its next commit belongs to, on
 *   the turn's rising edge;
 * - answer `provenance.why` and `provenance.steps`, and the agent tool
 *   clawtilla_why, by joining what git says to the task tree, the
 *   ledger and the room the request was made in.
 *
 * Nothing here waits on git on the main loop: blame runs on a worker
 * thread, the turn's provenance file is written on a worker, and only
 * the join -- which reads the task manager and the rooms, both
 * main-thread objects -- runs here.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

#define PROVENANCE_DATABASE_NAME "provenance.db"

/* How far up a delegation chain is walked; the tree walk's own limit. */
#define WHY_CHAIN_LIMIT (64)

/* How much of the request message an answer quotes. */
#define WHY_REQUEST_CHARS (600)

/*
 * How many turns and tasks one answer looks up in the ledger, and how
 * many Clawtilla-Turn trailers of one commit it follows.  A commit is
 * anybody's to write; without a bound one with a hundred thousand turn
 * trailers was a hundred thousand ledger queries (#149 review).
 */
#define WHY_LEDGER_LOOKUPS_MAX (256)
#define WHY_TURNS_PER_COMMIT   (64)

/*
 * How many `why` questions one agent may have running at once (#149
 * round 2).  Each runs git on a worker of the shared pool, for up to the
 * git deadline (30 s) per command, so an agent asking in a loop could
 * otherwise hold every worker the daemon has.
 */
#define WHY_PER_AGENT_MAX (2)

/* ── Feeding the ledger ──────────────────────────────────────────── */

/* The agent's turn and task for a room, or the one running turn's. */
static void
turn_of(ClawtDaemon  *self,
        const gchar  *agent_id,
        const gchar  *room_id,
        const gchar **out_turn,
        const gchar **out_task)
{
    ClawtAgent *agent = (self->agents != NULL && agent_id != NULL)
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;

    *out_turn = NULL;
    *out_task = NULL;

    if (agent == NULL)
        return;

    *out_turn = clawt_agent_get_turn_id_in(agent, room_id);

    /*
     * The task only when the turn is known: a task folded across rooms
     * for a step whose turn nobody can name would pin it on the wrong
     * work.
     */
    if (*out_turn != NULL)
        *out_task = clawt_agent_get_turn_task_id_in(
            agent, room_id != NULL ? room_id
                                   : clawt_agent_get_turn_room_of(agent,
                                                                  *out_turn));
}

void
clawt_daemon_provenance_note_step(ClawtDaemon *self, ClawtTurnStep *step)
{
    g_autoptr(ClawtProvenanceStep) row = NULL;
    const gchar *turn;
    const gchar *task;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->provenance == NULL || step == NULL)
        return;

    turn_of(self, clawt_turn_step_get_agent_id(step),
            clawt_turn_step_get_room_id(step), &turn, &task);

    row = clawt_provenance_step_from_turn(step, turn, task);

    if (row != NULL) {
        /* a rehearsal's copy's step is the rehearsal's (#148) */
        row->rehearsal_id = g_strdup(clawt_daemon_rehearsal_of(
            self, clawt_turn_step_get_agent_id(step)));
        clawt_provenance_record(self->provenance, row);
    }
}

/*
 * A clawtilla tool call, from the tools' hook.  clawtilla_computer_exec
 * is left to the bus's computer.exec, which carries the exit status;
 * recording both would put every command in the ledger twice.
 */
static void
on_tool_call(const gchar *agent_id,
             const gchar *room,
             const gchar *tool,
             JsonObject  *arguments,
             gpointer     user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtProvenanceStep) row = NULL;
    const gchar *turn;
    const gchar *task;

    if (self->provenance == NULL ||
        g_strcmp0(tool, "clawtilla_computer_exec") == 0 ||
        !g_str_has_prefix(tool, "clawtilla_"))
        return;

    turn_of(self, agent_id, room, &turn, &task);

    row = clawt_provenance_step_new(CLAWT_PROVENANCE_CLASS_CLAWTILLA);
    row->turn = g_strdup(turn);
    row->task = g_strdup(task);
    row->agent = g_strdup(agent_id);
    row->room = g_strdup(room);
    row->tool = g_strdup(tool);
    row->detail = clawt_provenance_tool_detail(tool, arguments);
    row->rehearsal_id = g_strdup(clawt_daemon_rehearsal_of(self, agent_id));

    clawt_provenance_record(self->provenance, row);
}

/*
 * computer.exec, from whoever ran it.  The agent's own carries a room
 * when the tools knew one; the operator's from a client carries `by`
 * and belongs to no turn.
 */
static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtProvenanceStep) row = NULL;
    g_autofree gchar *whose = NULL;
    const gchar *agent_id;
    const gchar *by;
    const gchar *turn = NULL;
    const gchar *task = NULL;

    (void)bus;

    if (self->provenance == NULL ||
        g_strcmp0(clawt_event_get_kind(event), "computer.exec") != 0)
        return;

    agent_id = clawt_event_get_subject(event);
    by = clawt_event_get_detail(event, "by");

    if (by == NULL)
        turn_of(self, agent_id, clawt_event_get_detail(event, "room"),
                &turn, &task);

    row = clawt_provenance_step_new(CLAWT_PROVENANCE_CLASS_EXEC);
    row->agent = g_strdup(agent_id);
    row->turn = g_strdup(turn);
    row->task = g_strdup(task);
    row->room = g_strdup(clawt_event_get_detail(event, "room"));
    row->tool = g_strdup(by != NULL ? "computer.exec" : "clawtilla_computer_exec");
    if (by != NULL && g_strcmp0(by, "user") != 0)
        whose = g_strdup_printf("(from %s's shell) ", by);

    row->detail = g_strdup_printf("exit %" G_GINT64_FORMAT ": %s%s",
                                  clawt_event_get_detail_int(event, "exit"),
                                  whose != NULL ? whose
                                  : by != NULL ? "(the operator's) " : "",
                                  clawt_event_get_detail(event, "command") != NULL
                                      ? clawt_event_get_detail(event, "command")
                                      : "");

    clawt_provenance_record(self->provenance, row);
}

/* Copied inputs for the turn-file write.  The worker never touches the task. */
typedef struct {
    gchar *path;
    gchar *task_id;
    gchar *agent_id;
    gchar *turn_id;
    gchar *request;
} TurnWrite;

static void
turn_write_free(gpointer data)
{
    TurnWrite *job = data;

    if (job == NULL)
        return;

    g_free(job->path);
    g_free(job->task_id);
    g_free(job->agent_id);
    g_free(job->turn_id);
    g_free(job->request);
    g_free(job);
}

/*
 * The provenance file, off the loop.  A missing checkout is the old
 * quiet return.  A write error is a debug line, as it was when this ran
 * on the loop: the turn does not wait on it.
 */
static void
turn_write_thread(GTask *task, gpointer source, gpointer task_data,
                  GCancellable *cancellable)
{
    TurnWrite *job = task_data;
    GError *error = NULL;

    (void)source;
    (void)cancellable;

    if (g_task_return_error_if_cancelled(task))
        return;

    if (!g_file_test(job->path, G_FILE_TEST_IS_DIR)) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    /*
     * A checkout made before 0.82.0 has no hook and is refused, quietly
     * -- its commits carry no trailers and `why` says so.
     */
    if (!clawt_provenance_write_turn(job->path, job->task_id, job->agent_id,
                                     job->turn_id, job->request, &error)) {
        g_debug("provenance: %s: %s", job->task_id, error->message);
        g_error_free(error);
    }

    g_task_return_boolean(task, TRUE);
}

void
clawt_daemon_provenance_turn_began(ClawtDaemon *self,
                                   ClawtAgent  *agent,
                                   const gchar *room_id)
{
    const gchar *task_id;
    const gchar *request;
    const gchar *path;
    ClawtTask *task;
    TurnWrite *job;
    g_autoptr(GTask) write = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent == NULL || self->tasks == NULL)
        return;

    task_id = clawt_agent_get_turn_task_id_in(agent, room_id);
    task = task_id != NULL ? clawt_task_manager_get(self->tasks, task_id)
                           : NULL;

    if (task == NULL ||
        clawt_task_get_checkout_mode(task) == CLAWT_CHECKOUT_NONE)
        return;

    path = clawt_task_get_checkout_path(task);

    if (path == NULL)
        return;

    /*
     * The request is what asked for the *task*; the turn's own message is
     * the fallback for a task that recorded none (made before 0.82.0).
     * Copied here: the worker must not read the task or the agent.
     */
    request = clawt_task_get_request_message(task);

    if (request == NULL)
        request = clawt_agent_get_turn_message_id_in(agent, room_id);

    job = g_new0(TurnWrite, 1);
    job->path = g_strdup(path);
    job->task_id = g_strdup(task_id);
    job->agent_id = g_strdup(clawt_agent_get_id(agent));
    job->turn_id = g_strdup(clawt_agent_get_turn_id_in(agent, room_id));
    job->request = g_strdup(request);

    /*
     * No callback.  The worker logs and finishes; nothing on the loop
     * waits, and the task frees itself when the thread drops its ref.
     */
    write = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_source_tag(write, clawt_daemon_provenance_turn_began);
    g_task_set_task_data(write, job, turn_write_free);
    g_task_run_in_thread(write, turn_write_thread);
}

/* ── Answering: one commit ───────────────────────────────────────── */

static const gchar *
obj_string(JsonObject *object, const gchar *name)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return NULL;

    node = json_object_get_member(object, name);

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;

    return json_node_get_string(node);
}

static gint64
obj_int(JsonObject *object, const gchar *name)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return 0;

    node = json_object_get_member(object, name);

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
        return 0;

    /* A client that builds flat string payloads sends a line as text. */
    if (json_node_get_value_type(node) == G_TYPE_STRING) {
        const gchar *text = json_node_get_string(node);
        gchar *end = NULL;
        gint64 value = g_ascii_strtoll(text, &end, 10);

        return (end != NULL && end != text && *end == '\0') ? value : -1;
    }

    return json_node_get_int(node);
}

/* The last value of a trailer, or NULL; @count says how many there were. */
static const gchar *
trailer_last(JsonObject *trailers, const gchar *key, guint *count)
{
    JsonArray *values;
    guint length;

    if (count != NULL)
        *count = 0;

    if (trailers == NULL || !json_object_has_member(trailers, key))
        return NULL;

    values = json_object_get_array_member(trailers, key);
    length = values != NULL ? json_array_get_length(values) : 0;

    if (count != NULL)
        *count = length;

    return length > 0 ? json_array_get_string_element(values, length - 1)
                      : NULL;
}

/*
 * The member a commit's daemon record (VENTURE #366) is put under, in
 * the trailers' own shape, by the record stage of a `why`.  Never read
 * from what a client sent: the stage removes it first.
 */
#define WHY_RECORDED_MEMBER "recorded_trailers"

/* Whether @trailers names a task, an agent or a turn. */
static gboolean
trailers_say_anything(JsonObject *trailers)
{
    return trailer_last(trailers, CLAWT_PROVENANCE_TRAILER_TASK, NULL) != NULL ||
           trailer_last(trailers, CLAWT_PROVENANCE_TRAILER_AGENT, NULL) != NULL ||
           trailer_last(trailers, CLAWT_PROVENANCE_TRAILER_TURN, NULL) != NULL;
}

/*
 * What names @commit's task, agent and turn: its own trailers when they
 * say anything, else the daemon's record of the turn that made it, else
 * NULL.  @out_recorded says it was the record.  Trailers win whenever a
 * commit has them, so with checkout.provenance on nothing changes.
 */
static JsonObject *
commit_said_by(JsonObject *commit, gboolean *out_recorded)
{
    JsonObject *trailers = json_object_has_member(commit, "trailers")
        ? json_object_get_object_member(commit, "trailers") : NULL;

    if (out_recorded != NULL)
        *out_recorded = FALSE;

    if (trailers_say_anything(trailers))
        return trailers;

    if (json_object_has_member(commit, WHY_RECORDED_MEMBER)) {
        if (out_recorded != NULL)
            *out_recorded = TRUE;
        return json_object_get_object_member(commit, WHY_RECORDED_MEMBER);
    }

    return trailers;
}

/* A reference on @task: the boxed copy of a ClawtTask is a ref. */
static ClawtTask *
task_ref(ClawtTask *task)
{
    return g_boxed_copy(CLAWT_TYPE_TASK, task);
}

/*
 * A task by id: the manager's while it holds it, else the store's -- the
 * manager forgets a finished task after a day, and a line is asked about
 * for much longer than that.
 */
static ClawtTask *
lookup_task(ClawtDaemon *self, const gchar *task_id)
{
    ClawtTask *task;

    if (task_id == NULL)
        return NULL;

    task = self->tasks != NULL ? clawt_task_manager_get(self->tasks, task_id)
                               : NULL;

    if (task != NULL)
        return task_ref(task);

    return self->task_store != NULL
        ? clawt_task_store_get(self->task_store, task_id) : NULL;
}

static gchar *
format_time(gint64 unix_seconds)
{
    g_autoptr(GDateTime) when = NULL;

    if (unix_seconds <= 0)
        return g_strdup("");

    when = g_date_time_new_from_unix_local(unix_seconds);

    return when != NULL ? g_date_time_format(when, "%Y-%m-%d %H:%M")
                        : g_strdup("");
}

static void
add_string(JsonBuilder *builder, const gchar *name, const gchar *value)
{
    if (value == NULL)
        return;

    json_builder_set_member_name(builder, name);
    json_builder_add_string_value(builder, value);
}

static void
add_int(JsonBuilder *builder, const gchar *name, gint64 value)
{
    json_builder_set_member_name(builder, name);
    json_builder_add_int_value(builder, value);
}

/* Opens a hop: its kind, its label, its one line of text. */
static void
begin_hop(JsonBuilder *builder, const gchar *kind, const gchar *label,
          const gchar *text)
{
    json_builder_begin_object(builder);
    add_string(builder, "kind", kind);
    add_string(builder, "label", label);
    add_string(builder, "text", text != NULL ? text : "");
}

/* Whether @viewer may read what was said in @room_id. */
static gboolean
viewer_may_read(ClawtDaemon *self, const gchar *viewer, const gchar *room_id)
{
    ClawtRoom *room;

    if (viewer == NULL)
        return TRUE;

    room = (self->rooms != NULL && room_id != NULL)
        ? clawt_room_manager_get(self->rooms, room_id) : NULL;

    return room != NULL && clawt_room_has_member(room, viewer);
}

/*
 * Whether @viewer may use @task's checkout: it is the task's assignee, or
 * it delegated the task or one above it in the chain -- whoever handed
 * work out reviews what came back.  %NULL, the operator, may use any.
 */
static gboolean
viewer_owns_task(ClawtDaemon *self, const gchar *viewer, ClawtTask *task)
{
    g_autoptr(ClawtTask) current = NULL;
    guint depth;

    if (viewer == NULL)
        return TRUE;

    if (task == NULL)
        return FALSE;

    if (g_strcmp0(clawt_task_get_assignee(task), viewer) == 0)
        return TRUE;

    current = task_ref(task);

    for (depth = 0; depth < WHY_CHAIN_LIMIT && current != NULL; depth++) {
        ClawtTask *parent;

        if (g_strcmp0(clawt_task_get_origin(current), viewer) == 0)
            return TRUE;

        parent = lookup_task(self, clawt_task_get_parent_id(current));
        g_clear_pointer(&current, clawt_task_free);
        current = parent;
    }

    return FALSE;
}

/*
 * Whether @viewer may see @task's details -- its title, state, room,
 * chain and cost -- in an answer: the same rule the request hop applies
 * to what was said, extended to the task.  It may when it owns the task,
 * or is in the room the task was asked in or worked in.  A commit's
 * trailers are its author's to write, so a task named in one is not by
 * that alone the asker's to read about.
 */
static gboolean
viewer_sees_task(ClawtDaemon *self, const gchar *viewer, ClawtTask *task)
{
    if (viewer == NULL)
        return TRUE;

    if (task == NULL)
        return FALSE;

    return viewer_owns_task(self, viewer, task) ||
           (clawt_task_get_room(task) != NULL &&
            viewer_may_read(self, viewer, clawt_task_get_room(task))) ||
           (clawt_task_get_thread_room(task) != NULL &&
            viewer_may_read(self, viewer, clawt_task_get_thread_room(task)));
}

/*
 * Whether @viewer may see a ledger row: its own step, or one taken in a
 * room it is in.  A step says what another agent ran and where; a turn
 * id in a commit is anybody's to write.
 */
static gboolean
viewer_sees_step(ClawtDaemon *self, const gchar *viewer,
                 const ClawtProvenanceStep *row)
{
    if (viewer == NULL)
        return TRUE;

    if (g_strcmp0(row->agent, viewer) == 0)
        return TRUE;

    return row->room != NULL && viewer_may_read(self, viewer, row->room);
}

/*
 * The ledger rows an answer needs, read on a worker before the join:
 * turn id -> rows, task id -> rows (GPtrArray of ClawtProvenanceStep).
 * A key missing from both was over WHY_LEDGER_LOOKUPS_MAX and not read.
 */
typedef struct {
    GHashTable *turns;
    GHashTable *tasks;
} WhyLedger;

static GPtrArray *
ledger_rows(GHashTable *table, const gchar *key, gboolean *looked_up)
{
    gpointer rows = NULL;

    *looked_up = table != NULL && key != NULL &&
                 g_hash_table_lookup_extended(table, key, NULL, &rows);

    return rows;
}

/*
 * One commit's turn cost, looked up on a worker before the join
 * (VENTURE #416).  clawt_usage_turn_cost() opens the agent's usage
 * ledger and libreclaw's database; on the daemon's context that was two
 * SQLite opens per commit while an answer was built.  The paths are
 * worked out here from the config; the lookup runs in
 * why_prepare_thread(); add_answer() only reads the result.
 */
typedef struct {
    gchar    *agent;
    gchar    *turn;
    gchar    *ledger_path;
    gchar    *db_path;
    gboolean  looked_up;  /* clawt_usage_turn_cost() answered */
    gboolean  found;
    gboolean  unpriced;
    gint64    micros;
} WhyCost;

static void
why_cost_free(gpointer data)
{
    WhyCost *cost = data;

    g_free(cost->agent);
    g_free(cost->turn);
    g_free(cost->ledger_path);
    g_free(cost->db_path);
    g_free(cost);
}

static const WhyCost *
why_cost_find(GPtrArray *costs, const gchar *agent, const gchar *turn)
{
    guint i;

    for (i = 0; costs != NULL && i < costs->len; i++) {
        const WhyCost *cost = g_ptr_array_index(costs, i);

        if (g_strcmp0(cost->agent, agent) == 0 &&
            g_strcmp0(cost->turn, turn) == 0)
            return cost;
    }

    return NULL;
}

static guint why_cost_delay_ms;

void
clawt_daemon_provenance_set_cost_delay(guint milliseconds)
{
    g_atomic_int_set(&why_cost_delay_ms, milliseconds);
}

/* Whether a ledger row's path names @relative, the file blamed. */
static gboolean
row_names_file(const ClawtProvenanceStep *row, const gchar *relative)
{
    gsize row_length;
    gsize rel_length;

    if (row->path == NULL || relative == NULL)
        return FALSE;

    if (g_strcmp0(row->path, relative) == 0)
        return TRUE;

    row_length = strlen(row->path);
    rel_length = strlen(relative);

    return row_length > rel_length &&
           row->path[row_length - rel_length - 1] == '/' &&
           strcmp(row->path + row_length - rel_length, relative) == 0;
}

/*
 * The step hop: the file step nearest before the commit, among the rows
 * of the commit's turns (or, from a branch, the task's).  When the turn
 * touched the file only through a shell, it says so instead of naming
 * a step.  Disagreements between the ledger and the trailers become
 * checks.
 */
static void
add_step_hop(ClawtDaemon *self, JsonBuilder *builder, const WhyLedger *ledger,
             const gchar *viewer, JsonObject *trailers, const gchar *task_id,
             const gchar *agent_id, const gchar *relative,
             gint64 committed_at, GPtrArray *checks)
{
    g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_provenance_step_free);
    JsonArray *turns = (trailers != NULL &&
                        json_object_has_member(trailers,
                                               CLAWT_PROVENANCE_TRAILER_TURN))
        ? json_object_get_array_member(trailers, CLAWT_PROVENANCE_TRAILER_TURN)
        : NULL;
    const ClawtProvenanceStep *chosen = NULL;
    const ClawtProvenanceStep *shell = NULL;
    gint64 deadline = (committed_at + 1) * G_USEC_PER_SEC;
    guint withheld = 0;
    guint index = 0;
    guint count = 0;
    guint n_turns;
    guint i;

    n_turns = turns != NULL ? MIN(json_array_get_length(turns),
                                  WHY_TURNS_PER_COMMIT) : 0;

    /*
     * The rows: every turn the commit names, or the task's -- as read on
     * the worker, and only those the asker may see.  A step it may not
     * see is counted and never described, and neither is what the ledger
     * says about its turn.
     */
    if (n_turns > 0) {
        for (i = 0; i < n_turns; i++) {
            const gchar *turn = json_array_get_string_element(turns, i);
            gboolean looked_up = FALSE;
            GPtrArray *some = ledger_rows(ledger->turns, turn, &looked_up);
            gboolean first = TRUE;
            guint j;

            if (turn == NULL)
                continue;

            if (!looked_up) {
                g_ptr_array_add(checks, g_strdup_printf(
                    "Turn %s was not looked up in the ledger: this answer "
                    "reads at most %u turns and tasks.", turn,
                    (guint)WHY_LEDGER_LOOKUPS_MAX));
                continue;
            }

            if (some == NULL || some->len == 0) {
                g_ptr_array_add(checks, g_strdup_printf(
                    "The ledger has no step of turn %s: it keeps "
                    "provenance.keep_days days, and only since clawtilla "
                    "0.82.0.", turn));
                continue;
            }

            for (j = 0; j < some->len; j++) {
                ClawtProvenanceStep *row = g_ptr_array_index(some, j);

                if (!viewer_sees_step(self, viewer, row)) {
                    withheld++;
                    continue;
                }

                /* A trailer is never trusted alone. */
                if (first && task_id != NULL && row->task != NULL &&
                    g_strcmp0(row->task, task_id) != 0)
                    g_ptr_array_add(checks, g_strdup_printf(
                        "The commit says turn %s worked on %s; the ledger "
                        "says that turn worked on %s.", turn, task_id,
                        row->task));
                if (first && agent_id != NULL && row->agent != NULL &&
                    g_strcmp0(row->agent, agent_id) != 0)
                    g_ptr_array_add(checks, g_strdup_printf(
                        "The commit says %s made turn %s; the ledger "
                        "says %s did.", agent_id, turn, row->agent));
                first = FALSE;

                g_ptr_array_add(rows, clawt_provenance_step_copy(row));
            }
        }

        if (turns != NULL && json_array_get_length(turns) > n_turns)
            g_ptr_array_add(checks, g_strdup_printf(
                "The commit names %u turns; only the first %u were read.",
                json_array_get_length(turns), n_turns));
    } else if (task_id != NULL) {
        gboolean looked_up = FALSE;
        GPtrArray *some = ledger_rows(ledger->tasks, task_id, &looked_up);

        for (i = 0; some != NULL && i < some->len; i++) {
            ClawtProvenanceStep *row = g_ptr_array_index(some, i);

            if (!viewer_sees_step(self, viewer, row)) {
                withheld++;
                continue;
            }

            g_ptr_array_add(rows, clawt_provenance_step_copy(row));
        }
    }

    if (withheld > 0)
        g_ptr_array_add(checks, g_strdup(
            "Steps of that work were taken in conversations you are not "
            "part of, so they are not described."));

    /* The nearest file step on this file at or before the commit. */
    for (i = 0; i < rows->len; i++) {
        const ClawtProvenanceStep *row = g_ptr_array_index(rows, i);

        if (g_strcmp0(row->step_class, CLAWT_PROVENANCE_CLASS_SHELL) == 0 ||
            g_strcmp0(row->step_class, CLAWT_PROVENANCE_CLASS_EXEC) == 0) {
            if (committed_at <= 0 || row->at <= deadline)
                shell = row;
            continue;
        }

        if (g_strcmp0(row->step_class, CLAWT_PROVENANCE_CLASS_FILE) != 0 ||
            !row_names_file(row, relative))
            continue;

        if (committed_at > 0 && row->at > deadline)
            continue;

        chosen = row;
    }

    if (chosen != NULL) {
        g_autofree gchar *text = NULL;
        g_autofree gchar *when = NULL;

        /* "step 7 of 12": its place among the rows of its own turn. */
        for (i = 0; i < rows->len; i++) {
            const ClawtProvenanceStep *row = g_ptr_array_index(rows, i);

            if (g_strcmp0(row->turn, chosen->turn) != 0)
                continue;

            count++;
            if (row == chosen)
                index = count;
        }

        when = format_time(chosen->at / G_USEC_PER_SEC);
        text = g_strdup_printf("%s %s (turn step %u of %u)  %s",
                               chosen->tool != NULL ? chosen->tool : "edit",
                               chosen->path, index, count, when);

        begin_hop(builder, "step", "step", text);
        add_string(builder, "tool", chosen->tool);
        add_string(builder, "path", chosen->path);
        add_string(builder, "class", chosen->step_class);
        add_string(builder, "turn", chosen->turn);
        add_string(builder, "agent", chosen->agent);
        add_string(builder, "room", chosen->room);
        add_int(builder, "at", chosen->at / G_USEC_PER_SEC);
        add_int(builder, "index", index);
        add_int(builder, "count", count);
        json_builder_end_object(builder);
        return;
    }

    /*
     * No file step names it.  A shell could have changed it, and the
     * ledger records a shell's command, not what it touched -- so this
     * says the turn ran one rather than pretending to know the step.
     */
    if (shell != NULL) {
        g_autofree gchar *text = g_strdup_printf(
            "changed in a turn that ran a shell, which the ledger cannot "
            "see into; the last command before the commit: %s",
            shell->detail != NULL ? shell->detail : "(not recorded)");

        begin_hop(builder, "step", "step", text);
        add_string(builder, "tool", shell->tool);
        add_string(builder, "class", shell->step_class);
        add_string(builder, "turn", shell->turn);
        add_string(builder, "agent", shell->agent);
        add_string(builder, "room", shell->room);
        add_int(builder, "at", shell->at / G_USEC_PER_SEC);
        json_builder_set_member_name(builder, "shell_only");
        json_builder_add_boolean_value(builder, TRUE);
        json_builder_end_object(builder);
        return;
    }

    if (rows->len > 0)
        g_ptr_array_add(checks, g_strdup_printf(
            "The ledger has %u steps of that work and none edits %s: it may "
            "have been written by a tool the ledger does not record.",
            rows->len, relative));
}

/* The message @message_id in @room_id, or NULL. */
static ClawtMessage *
find_message(ClawtDaemon *self, const gchar *room_id, const gchar *message_id)
{
    g_autoptr(GPtrArray) history = NULL;
    ClawtRoom *room;
    gint index;

    if (self->rooms == NULL || room_id == NULL || message_id == NULL)
        return NULL;

    room = clawt_room_manager_get(self->rooms, room_id);
    if (room == NULL)
        return NULL;

    index = clawt_room_message_index(room, message_id, NULL);
    if (index < 0)
        return NULL;

    history = clawt_room_get_history(room, 0);

    if ((guint)index >= history->len)
        return NULL;

    return clawt_message_copy(g_ptr_array_index(history, index));
}

/* Whether what is said goes to an agent: by its tool, or its CLI. */
static gboolean
agent_reads(const gchar *viewer)
{
    return viewer != NULL || clawt_daemon_agent_is_asking();
}

/* (transfer full) (nullable): @task's title, said to be another fleet's if it is. */
static gchar *
task_title(ClawtTask *task, const gchar *viewer)
{
    return agent_reads(viewer) && clawt_task_get_remote_peer(task) != NULL
        ? clawt_fed_task_title(task) : g_strdup(clawt_task_get_title(task));
}

/*
 * The delegation chain from @task up, as `asked_by` hops (depth 1 is the
 * direct delegator), then the request that started the root.  @viewer,
 * when set, is the agent asking through clawtilla_why: a request made in
 * a room it is not in is named and not quoted.
 */
static void
add_chain_hops(ClawtDaemon *self, JsonBuilder *builder, ClawtTask *task,
               const gchar *viewer, GPtrArray *checks)
{
    g_autoptr(ClawtTask) current = task_ref(task);
    g_autoptr(ClawtTask) asking = NULL;
    guint depth;

    for (depth = 1; depth <= WHY_CHAIN_LIMIT && current != NULL; depth++) {
        g_autoptr(ClawtTask) parent = lookup_task(
            self, clawt_task_get_parent_id(current));
        g_autofree gchar *text = NULL;
        const gchar *origin = clawt_task_get_origin(current);
        const gchar *room = clawt_task_get_room(current);
        gboolean sees_parent;
        g_autofree gchar *parent_title = NULL;

        /*
         * VENTURE #177: a hop names what the viewer may see.  The room a
         * task was asked in is named only to a viewer who may see that
         * task, and the parent's title only to one who may see the
         * parent; otherwise the hop says it is withheld, as the request
         * itself is.  (The ids stay: they name, they do not quote.)
         */
        if (!viewer_sees_task(self, viewer, current))
            room = NULL;
        sees_parent = parent != NULL && viewer_sees_task(self, viewer, parent);
        if (sees_parent)
            parent_title = task_title(parent, viewer);

        if (parent != NULL)
            text = g_strdup_printf("%s in %s -> parent %s %s%s%s",
                                   origin != NULL ? origin : "?",
                                   room != NULL ? room
                                                : (viewer_sees_task(self,
                                                       viewer, current)
                                                   ? "a room not recorded"
                                                   : "a room withheld"),
                                   clawt_task_get_id(parent),
                                   sees_parent ? "\"" : "(",
                                   sees_parent
                                       ? (parent_title != NULL
                                          ? parent_title : "")
                                       : "title withheld: a task you are "
                                         "not part of",
                                   sees_parent ? "\"" : ")");
        else
            text = g_strdup_printf("%s in %s%s",
                                   origin != NULL ? origin : "?",
                                   room != NULL ? room
                                                : (viewer_sees_task(self,
                                                       viewer, current)
                                                   ? "a room not recorded"
                                                   : "a room withheld"),
                                   clawt_task_get_parent_id(current) != NULL
                                       ? " (its parent task is no longer "
                                         "known)"
                                       : "");

        begin_hop(builder, "asked_by", "asked by", text);
        add_string(builder, "agent", origin);
        add_string(builder, "room", room);
        add_string(builder, "task", clawt_task_get_id(current));
        add_string(builder, "parent", clawt_task_get_parent_id(current));
        add_string(builder, "message",
                   clawt_task_get_request_message(current));
        add_int(builder, "depth", depth);
        json_builder_end_object(builder);

        /* The request quoted is the highest one recorded. */
        if (clawt_task_get_request_message(current) != NULL) {
            g_clear_pointer(&asking, clawt_task_free);
            asking = task_ref(current);
        }

        g_clear_pointer(&current, clawt_task_free);
        current = g_steal_pointer(&parent);
    }

    if (asking == NULL) {
        g_ptr_array_add(checks, g_strdup(
            "No task in the chain recorded the message that asked for it "
            "(a routine, a trigger, a channel of the agent's own, or a "
            "task made before clawtilla 0.82.0)."));
        return;
    }

    {
        const gchar *room_id = clawt_task_get_room(asking);
        const gchar *message_id = clawt_task_get_request_message(asking);
        g_autoptr(ClawtMessage) message = find_message(self, room_id,
                                                       message_id);
        g_autofree gchar *text = NULL;
        g_autofree gchar *when = NULL;
        g_autofree gchar *quoted = NULL;
        gboolean fenced = FALSE;

        if (message == NULL) {
            text = g_strdup_printf("message %s in %s, which this daemon no "
                                   "longer holds", message_id,
                                   room_id != NULL ? room_id : "?");
        } else if (!viewer_may_read(self, viewer, room_id)) {
            when = format_time(clawt_message_get_timestamp(message));
            text = g_strdup_printf("%s in %s, %s (withheld: a conversation "
                                   "you are not part of)",
                                   clawt_message_get_sender_id(message),
                                   room_id, when);
        } else {
            g_autofree gchar *clipped = clawt_utf8_truncate(
                clawt_message_get_body(message) != NULL
                    ? clawt_message_get_body(message) : "",
                WHY_REQUEST_CHARS, TRUE);

            when = format_time(clawt_message_get_timestamp(message));
            /* Another fleet's words, to an agent, are fenced as such. */
            if (agent_reads(viewer) &&
                clawt_sender_kind_of(clawt_message_get_sender_id(message)) ==
                    CLAWT_SENDER_REMOTE) {
                g_autofree gchar *who = clawt_fed_sender_label(
                    clawt_message_get_sender_id(message));

                quoted = clawt_fed_fence(who, clipped);
                fenced = TRUE;
            } else {
                quoted = g_strdup(clipped);
            }
            text = g_strdup_printf(fenced ? "%s in %s, %s:\n%s"
                                          : "%s in %s, %s:\n\"%s\"",
                                   clawt_message_get_sender_id(message),
                                   room_id, when, quoted);
        }

        begin_hop(builder, "request", "request", text);
        add_string(builder, "room", room_id);
        add_string(builder, "message", message_id);
        add_string(builder, "task", clawt_task_get_id(asking));
        if (message != NULL) {
            add_string(builder, "sender", clawt_message_get_sender_id(message));
            add_int(builder, "at", clawt_message_get_timestamp(message));
        }
        add_string(builder, "body", quoted);
        json_builder_end_object(builder);
    }
}

/* The root of @task's tree, as far as it is known. */
static ClawtTask *
root_of(ClawtDaemon *self, ClawtTask *task)
{
    ClawtTask *current = task_ref(task);
    guint steps;

    for (steps = 0; steps < WHY_CHAIN_LIMIT; steps++) {
        ClawtTask *parent = lookup_task(self, clawt_task_get_parent_id(current));

        if (parent == NULL)
            break;

        clawt_task_free(current);
        current = parent;
    }

    return current;
}

/*
 * One commit's answer.  The verdict is said plainly in every case,
 * including the two that are easy to get wrong: a commit nobody can tie
 * to a task, and one that looks like an agent's but whose task cannot be
 * named.
 */
static void
add_answer(ClawtDaemon *self, JsonBuilder *builder, const WhyLedger *ledger,
           GPtrArray *costs, JsonObject *commit, const gchar *relative,
           const gchar *viewer)
{
    g_autoptr(GPtrArray) checks = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(ClawtTask) task = NULL;
    g_autofree gchar *said = NULL;
    JsonObject *carried = json_object_has_member(commit, "trailers")
        ? json_object_get_object_member(commit, "trailers") : NULL;
    gboolean recorded = FALSE;
    JsonObject *trailers = commit_said_by(commit, &recorded);
    JsonArray *branch_tasks = json_object_has_member(commit, "branch_tasks")
        ? json_object_get_array_member(commit, "branch_tasks") : NULL;
    const gchar *verdict;
    const gchar *source = "none";
    const gchar *task_id;
    const gchar *agent_id;
    const gchar *turn_id;
    gboolean sees_task;
    guint n_tasks = 0;
    guint i;

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "lines");
    json_builder_add_value(builder, json_node_copy(
        json_object_get_member(commit, "lines")));

    /* Not committed: no history says anything yet. */
    if (json_object_get_boolean_member_with_default(commit, "uncommitted",
                                                    FALSE)) {
        add_string(builder, "verdict", "uncommitted");
        add_string(builder, "said", "Not committed yet, so no history says "
                                    "who wrote it.");
        add_string(builder, "source", "none");
        json_builder_set_member_name(builder, "checks");
        json_builder_begin_array(builder);
        json_builder_end_array(builder);
        json_builder_set_member_name(builder, "hops");
        json_builder_begin_array(builder);
        json_builder_end_array(builder);
        json_builder_end_object(builder);
        return;
    }

    json_builder_set_member_name(builder, "commit");
    json_builder_begin_object(builder);
    add_string(builder, "sha", obj_string(commit, "sha"));
    add_string(builder, "short", obj_string(commit, "short"));
    add_string(builder, "summary", obj_string(commit, "summary"));
    add_string(builder, "author", obj_string(commit, "author"));
    add_string(builder, "email", obj_string(commit, "email"));
    add_int(builder, "at", obj_int(commit, "at"));
    add_int(builder, "committed_at", obj_int(commit, "committed_at"));
    json_builder_end_object(builder);

    /* Which of the two routes names the task. */
    task_id = trailer_last(trailers, CLAWT_PROVENANCE_TRAILER_TASK, &n_tasks);
    agent_id = trailer_last(trailers, CLAWT_PROVENANCE_TRAILER_AGENT, NULL);
    turn_id = trailer_last(trailers, CLAWT_PROVENANCE_TRAILER_TURN, NULL);

    /*
     * `trailers` is what the commit itself carries, and `recorded` what
     * the daemon saw when the turn that made it ended: two members, so a
     * reader can always tell which one an answer stands on.
     */
    json_builder_set_member_name(builder, "trailers");
    json_builder_begin_object(builder);
    add_string(builder, "task", recorded ? NULL : task_id);
    add_string(builder, "agent", recorded ? NULL : agent_id);
    add_string(builder, "turn", recorded ? NULL : turn_id);
    add_string(builder, "request",
               trailer_last(carried, CLAWT_PROVENANCE_TRAILER_REQUEST, NULL));
    json_builder_end_object(builder);

    if (recorded) {
        json_builder_set_member_name(builder, "recorded");
        json_builder_begin_object(builder);
        add_string(builder, "task", task_id);
        add_string(builder, "agent", agent_id);
        add_string(builder, "turn", turn_id);
        add_string(builder, "request", trailer_last(
            trailers, CLAWT_PROVENANCE_TRAILER_REQUEST, NULL));
        json_builder_end_object(builder);
    }

    /* the turn's cost, looked up on the worker (why_prepare_thread()) */
    if (turn_id != NULL && agent_id != NULL) {
        const WhyCost *cost = why_cost_find(costs, agent_id, turn_id);

        if (cost != NULL && cost->looked_up) {
            if (cost->found)
                add_int(builder, "cost_micros", cost->micros);
            else if (cost->unpriced) {
                json_builder_set_member_name(builder, "unpriced");
                json_builder_add_boolean_value(builder, TRUE);
            }
        }
    }

    if (recorded) {
        source = "record";
        g_ptr_array_add(checks, g_strdup(
            "The commit carries no Clawtilla trailers; its task, agent and "
            "turn are what the daemon recorded when the turn that made it "
            "ended."));
    } else if (task_id != NULL || agent_id != NULL || turn_id != NULL) {
        source = "trailers";
        if (n_tasks > 1)
            g_ptr_array_add(checks, g_strdup_printf(
                "The commit names %u tasks (an amend or a squash across "
                "them); this answer follows the last.", n_tasks));
    } else if (branch_tasks != NULL && json_array_get_length(branch_tasks) == 1) {
        source = "branch";
        task_id = json_array_get_string_element(branch_tasks, 0);
        g_ptr_array_add(checks, g_strdup(
            "The commit carries no Clawtilla trailers; the task is the one "
            "whose clawtilla/ branch contains it."));
    } else if (branch_tasks != NULL && json_array_get_length(branch_tasks) > 1) {
        g_autoptr(GString) list = g_string_new(NULL);

        for (i = 0; i < json_array_get_length(branch_tasks); i++)
            g_string_append_printf(list, "%s%s", i > 0 ? ", " : "",
                                   json_array_get_string_element(branch_tasks,
                                                                 i));
        g_ptr_array_add(checks, g_strdup_printf(
            "No trailers, and %u clawtilla/ branches contain the commit (%s): "
            "it cannot be pinned on one of them.",
            json_array_get_length(branch_tasks), list->str));
    }

    add_string(builder, "source", source);

    task = lookup_task(self, task_id);

    /*
     * Whether the asker may see the task the commit names (#149 review):
     * a trailer is anybody's to write, so naming a task in one must not
     * be a way to read about it.
     */
    sees_task = task != NULL && viewer_sees_task(self, viewer, task);

    if (json_object_has_member(commit, "trailers_capped"))
        g_ptr_array_add(checks, g_strdup_printf(
            "The commit has more trailers than the %" G_GINT64_FORMAT
            " read.", obj_int(commit, "trailers_capped")));

    if (task_id == NULL) {
        const gchar *email = obj_string(commit, "email");
        g_autofree gchar *suffix = clawt_task_checkout_author_suffix(
            self->config);

        /*
         * The two cases R3 is about: nothing ties the commit to a task.
         * An author identity a checkout gives an agent says an agent made
         * it, under a branch since deleted; anything else is said to be
         * unknown rather than guessed at.
         */
        if (email != NULL && suffix != NULL && g_str_has_suffix(email, suffix)) {
            verdict = "unknown";
            said = g_strdup_printf(
                "Committed as %s, a clawtilla checkout's identity, but the "
                "commit carries no Clawtilla trailers and no clawtilla/ "
                "branch contains it any more: the task, turn and request "
                "cannot be seen.", obj_string(commit, "author"));
        } else if (branch_tasks != NULL &&
                   json_array_get_length(branch_tasks) > 1) {
            verdict = "unknown";
            said = g_strdup("Several clawtilla/ branches contain this commit "
                            "and it names no task, so which one wrote it "
                            "cannot be said.");
        } else {
            verdict = "not_agent";
            said = g_strdup_printf(
                "Not written in a clawtilla checkout, as far as this "
                "repository shows: %s carries no Clawtilla trailers and no "
                "clawtilla/ branch contains it. A task whose branch was "
                "deleted would look the same.", obj_string(commit, "short"));
        }
    } else if (task == NULL) {
        verdict = "agent";
        said = g_strdup_printf(
            "Written for %s, which this daemon no longer knows (pruned after "
            "orchestration.task_retention_days, or another fleet's): only "
            "what the commit says can be shown.", task_id);
    } else {
        verdict = "agent";
        said = NULL;
    }

    add_string(builder, "verdict", verdict);
    add_string(builder, "said", said);

    json_builder_set_member_name(builder, "hops");
    json_builder_begin_array(builder);

    /* task */
    if (task != NULL && !sees_task) {
        g_autofree gchar *text = g_strdup_printf(
            "%s (withheld: a task you are not part of)", task_id);

        begin_hop(builder, "task", "task", text);
        add_string(builder, "task", task_id);
        json_builder_set_member_name(builder, "withheld");
        json_builder_add_boolean_value(builder, TRUE);
        json_builder_end_object(builder);
    } else if (task != NULL) {
        g_autofree gchar *text = NULL;
        const gchar *state = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                                                clawt_task_get_state(task));
        const gchar *reviewer = clawt_task_get_reviewer(task);
        g_autofree gchar *title = task_title(task, viewer);

        text = g_strdup_printf("%s  \"%s\"   (%s%s%s)", clawt_task_get_id(task),
                               title != NULL ? title : "",
                               state,
                               reviewer != NULL ? ", reviewed by " : "",
                               reviewer != NULL ? reviewer : "");
        begin_hop(builder, "task", "task", text);
        add_string(builder, "task", clawt_task_get_id(task));
        add_string(builder, "title", title);
        add_string(builder, "state", state);
        add_string(builder, "reviewer", reviewer);
        add_string(builder, "agent", clawt_task_get_assignee(task));
        add_string(builder, "room", clawt_task_get_thread_room(task) != NULL
                                        ? clawt_task_get_thread_room(task)
                                        : clawt_task_get_room(task));
        json_builder_end_object(builder);

        /* The trailer's agent should be one of the task's owners. */
        if (agent_id != NULL && clawt_task_get_assignee(task) != NULL &&
            g_strcmp0(agent_id, clawt_task_get_assignee(task)) != 0)
            g_ptr_array_add(checks, g_strdup_printf(
                "The commit names %s; %s is assigned to %s.", agent_id,
                clawt_task_get_id(task), clawt_task_get_assignee(task)));
    } else if (task_id != NULL) {
        g_autofree gchar *text = g_strdup_printf("%s (not known here)",
                                                 task_id);

        begin_hop(builder, "task", "task", text);
        add_string(builder, "task", task_id);
        json_builder_end_object(builder);
    }

    /* agent */
    if (task_id != NULL || agent_id != NULL) {
        const gchar *who = agent_id != NULL ? agent_id
            : (sees_task ? clawt_task_get_assignee(task) : NULL);
        ClawtAgentConfig *config = (who != NULL && self->config != NULL)
            ? clawt_config_get_agent(self->config, who) : NULL;
        const gchar *model = sees_task ? clawt_task_get_model(task) : NULL;
        const gchar *model_from = "task";
        g_autofree gchar *when = format_time(obj_int(commit, "at"));
        g_autofree gchar *text = NULL;

        /* Not for a task the asker may not see: its agent's model is its. */
        if (model == NULL && config != NULL && (task == NULL || sees_task)) {
            model = clawt_agent_config_get_string(config, "model.model");
            model_from = "configured now";
        }

        text = g_strdup_printf("%s  model %s%s%s, turn %s  %s",
                               who != NULL ? who : "?",
                               model != NULL ? model : "unknown",
                               g_strcmp0(model_from, "task") == 0 ? "" : " (",
                               g_strcmp0(model_from, "task") == 0 ? ""
                                   : "configured now)",
                               turn_id != NULL ? turn_id : "not recorded",
                               when);
        begin_hop(builder, "agent", "agent", text);
        add_string(builder, "agent", who);
        add_string(builder, "model", model);
        add_string(builder, "model_from", model != NULL ? model_from : NULL);
        add_string(builder, "turn", turn_id);
        add_int(builder, "at", obj_int(commit, "at"));
        json_builder_end_object(builder);
    }

    /* step */
    if (task_id != NULL && ledger != NULL)
        add_step_hop(self, builder, ledger, viewer, trailers, task_id,
                     agent_id, relative, obj_int(commit, "committed_at"),
                     checks);

    /* asked by ..., request */
    if (sees_task)
        add_chain_hops(self, builder, task, viewer, checks);

    /* cost: what the guard has seen spent, since the daemon started */
    if (sees_task && self->guard != NULL) {
        g_autoptr(ClawtTask) root = root_of(self, task);
        gdouble own = clawt_loop_guard_get_task_spend(self->guard,
                                                      clawt_task_get_id(task));
        gdouble tree = clawt_loop_guard_get_task_spend(self->guard,
                                                       clawt_task_get_id(root));
        g_autofree gchar *text = g_strdup_printf(
            "$%.2f (this task), $%.2f (tree), as spent since the daemon "
            "started", own, tree);

        begin_hop(builder, "cost", "cost", text);
        json_builder_set_member_name(builder, "task_usd");
        json_builder_add_double_value(builder, own);
        json_builder_set_member_name(builder, "tree_usd");
        json_builder_add_double_value(builder, tree);
        add_string(builder, "task", clawt_task_get_id(task));
        add_string(builder, "root", clawt_task_get_id(root));
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);

    json_builder_set_member_name(builder, "checks");
    json_builder_begin_array(builder);
    for (i = 0; i < checks->len; i++)
        json_builder_add_string_value(builder, g_ptr_array_index(checks, i));
    json_builder_end_array(builder);

    json_builder_end_object(builder);
}

/*
 * The whole answer from a blame (clawt_provenance_blame()'s shape): the
 * file and lines, and an answer per commit.
 */
static JsonNode *
build_answer(ClawtDaemon *self, JsonObject *blame, const WhyLedger *ledger,
             GPtrArray *costs, const gchar *viewer)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    JsonArray *commits = json_object_has_member(blame, "commits")
        ? json_object_get_array_member(blame, "commits") : NULL;
    const gchar *relative = obj_string(blame, "path");
    guint i;

    json_builder_begin_object(builder);
    add_string(builder, "repo", obj_string(blame, "repo"));
    add_string(builder, "path", relative);
    add_int(builder, "line", obj_int(blame, "line"));
    add_int(builder, "line_end", obj_int(blame, "line_end"));
    add_string(builder, "rev", obj_string(blame, "rev"));

    json_builder_set_member_name(builder, "answers");
    json_builder_begin_array(builder);

    for (i = 0; commits != NULL && i < json_array_get_length(commits); i++) {
        JsonNode *node = json_array_get_element(commits, i);

        if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node) ||
            json_node_get_object(node) == NULL)
            continue;

        add_answer(self, builder, ledger, costs, json_node_get_object(node),
                   relative, viewer);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/* ── Answering: the job ──────────────────────────────────────────── */

/*
 * One `why`, from either door.  What git needs is copied out on the main
 * loop; blame runs on a worker; the branch candidates' tasks are looked
 * up here; the ancestry checks and every ledger read run on a worker
 * again; only the join -- task manager and rooms, main-thread objects --
 * runs back here.
 */
typedef struct {
    ClawtDaemon     *daemon;    /* ref */
    gchar           *path;
    gchar           *repo;
    gchar           *rev;
    guint            first;
    guint            last;
    gchar           *viewer;    /* the asking agent, or NULL */
    gchar           *actor;     /* who made the request, and from where */
    gchar           *via;
    GStrv            roots;     /* where the viewer may read; NULL: anywhere */
    GStrv            git_roots; /* where its history may be; NULL: roots */
    GStrv            read_roots; /* roots and git_roots: what git may read */
    gboolean         counted;   /* in daemon->why_running */
    JsonNode        *blame;     /* given by the client, or made */

    ClawtIpcPending *pending;   /* the IPC door */
    ClawtMcpGrokReply reply;    /* the tool door */
    gpointer         reply_data;

    /*
     * The branch fallback's candidates, checked on a worker: a commit a
     * `clawtilla/<id>` branch contains, and that task's base.  A branch
     * contains everything it started from too, so a commit that is an
     * ancestor of the base was not made there -- the operator's line
     * would otherwise be pinned on whichever task branched after it.
     */
    GPtrArray       *branch_checks;  /* BranchCheck */

    /*
     * The ledger, and the turns and tasks to read from it on the worker:
     * one query each, never on the main loop.  At most
     * WHY_LEDGER_LOOKUPS_MAX of them together.
     */
    ClawtProvenance *provenance;     /* ref, or NULL */
    GPtrArray       *want_turns;     /* gchar* */
    GPtrArray       *want_tasks;     /* gchar* */
    WhyLedger        ledger;

    /* each commit's turn cost, looked up on the worker too */
    GPtrArray       *costs;          /* WhyCost */
} WhyJob;

typedef struct {
    JsonObject *commit;   /* in job->blame, which outlives the check */
    gchar      *task_id;
    gchar      *sha;
    gchar      *base;     /* NULL: the task's base is not known */
    gboolean    drop;
} BranchCheck;

static void
branch_check_free(gpointer data)
{
    BranchCheck *check = data;

    g_free(check->task_id);
    g_free(check->sha);
    g_free(check->base);
    g_free(check);
}

static void
why_job_free(WhyJob *job)
{
    /* The question is answered: the agent may ask another. */
    if (job->counted && job->daemon != NULL &&
        job->daemon->why_running != NULL && job->viewer != NULL) {
        guint running = GPOINTER_TO_UINT(g_hash_table_lookup(
            job->daemon->why_running, job->viewer));

        if (running <= 1)
            g_hash_table_remove(job->daemon->why_running, job->viewer);
        else
            g_hash_table_replace(job->daemon->why_running,
                                 g_strdup(job->viewer),
                                 GUINT_TO_POINTER(running - 1));
    }

    g_free(job->path);
    g_free(job->repo);
    g_free(job->rev);
    g_free(job->viewer);
    g_free(job->actor);
    g_free(job->via);
    g_strfreev(job->roots);
    g_strfreev(job->git_roots);
    g_strfreev(job->read_roots);
    g_clear_pointer(&job->blame, json_node_unref);
    g_clear_pointer(&job->branch_checks, g_ptr_array_unref);
    g_clear_object(&job->provenance);
    g_clear_pointer(&job->want_turns, g_ptr_array_unref);
    g_clear_pointer(&job->want_tasks, g_ptr_array_unref);
    g_clear_pointer(&job->costs, g_ptr_array_unref);
    g_clear_pointer(&job->ledger.turns, g_hash_table_unref);
    g_clear_pointer(&job->ledger.tasks, g_hash_table_unref);
    g_clear_object(&job->daemon);
    g_free(job);
}

static void
why_blame_thread(GTask        *task,
                 gpointer      source,
                 gpointer      data,
                 GCancellable *cancellable)
{
    WhyJob *job = data;
    GError *error = NULL;
    JsonNode *blame;

    (void)source;
    (void)cancellable;

    blame = clawt_provenance_blame_confined(
        job->path, job->repo, job->rev, job->first, job->last,
        (const gchar * const *)job->roots,
        (const gchar * const *)job->git_roots, &error);

    if (blame == NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, blame, (GDestroyNotify)json_node_unref);
}

/* Answers whichever door asked, with the answer or the error. */
static void
why_finish(WhyJob *job, JsonNode *answer, const GError *error)
{
    if (job->pending != NULL) {
        JsonNode *request = clawt_ipc_pending_get_request(job->pending);

        clawt_ipc_pending_respond(job->pending, answer != NULL
            ? clawt_ipc_response_new(request, json_node_ref(answer))
            : clawt_ipc_error_new(request,
                                  error != NULL ? error->code
                                                : CLAWT_ERROR_FAILED,
                                  error != NULL ? error->message
                                                : "no answer"));
        job->pending = NULL;
    }

    if (job->reply != NULL) {
        if (answer != NULL) {
            g_autofree gchar *text = clawt_provenance_render_text(
                json_node_get_object(answer), TRUE);

            job->reply(text, FALSE, job->reply_data);
        } else {
            /*
             * Never what git printed: a revision or a configuration can
             * make git print a line of any file the daemon can read.
             * The whole message goes to the log, at debug.
             */
            g_autofree gchar *said = clawt_provenance_error_for_agent(error);

            if (error != NULL)
                g_debug("provenance: why for %s: %s", job->viewer,
                        error->message);
            job->reply(said, TRUE, job->reply_data);
        }
        job->reply = NULL;
    }
}

/* The join, on the main loop, and the answer to whoever asked. */
static void
why_join(WhyJob *job)
{
    g_autoptr(JsonNode) answer = NULL;

    /* Whoever asked is asking still: what an agent reads is fenced. */
    if (job->actor != NULL)
        clawt_change_actor_push(job->actor, job->via);
    answer = build_answer(
        job->daemon, json_node_get_object(job->blame),
        job->provenance != NULL ? &job->ledger : NULL, job->costs,
        job->viewer);
    if (job->actor != NULL)
        clawt_change_actor_pop();

    why_finish(job, answer, NULL);
    why_job_free(job);
}

/* The rows for each of @keys, by @read, into a new table. */
static GHashTable *
read_ledger(ClawtProvenance *provenance, GPtrArray *keys,
            GPtrArray *(*read)(ClawtProvenance *, const gchar *, GError **))
{
    GHashTable *table = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
    guint i;

    for (i = 0; keys != NULL && i < keys->len; i++) {
        const gchar *key = g_ptr_array_index(keys, i);
        GPtrArray *rows = read(provenance, key, NULL);

        if (rows == NULL)
            rows = g_ptr_array_new_with_free_func(
                (GDestroyNotify)clawt_provenance_step_free);

        g_hash_table_replace(table, g_strdup(key), rows);
    }

    return table;
}

static void
why_prepare_thread(GTask        *task,
                   gpointer      source,
                   gpointer      data,
                   GCancellable *cancellable)
{
    WhyJob *job = data;
    const gchar *repo = obj_string(json_node_get_object(job->blame), "repo");
    guint i;

    (void)source;
    (void)cancellable;

    for (i = 0; i < job->branch_checks->len; i++) {
        BranchCheck *check = g_ptr_array_index(job->branch_checks, i);

        check->drop = check->base != NULL && repo != NULL &&
                      clawt_provenance_is_ancestor_within(
                          repo, check->sha, check->base,
                          (const gchar * const *)job->read_roots);
    }

    /* Each commit's turn cost: the agent's usage files, opened here. */
    for (i = 0; job->costs != NULL && i < job->costs->len; i++) {
        WhyCost *cost = g_ptr_array_index(job->costs, i);
        guint delay = (guint)g_atomic_int_get(&why_cost_delay_ms);

        /* the test hook's slow disk */
        if (delay > 0)
            g_usleep((gulong)delay * 1000);

        cost->looked_up = clawt_usage_turn_cost(
            cost->ledger_path, cost->db_path, cost->turn, &cost->micros,
            &cost->found, &cost->unpriced, NULL);
    }

    /* The ledger has a reading lock of its own; this thread may read. */
    if (job->provenance != NULL) {
        job->ledger.turns = read_ledger(job->provenance, job->want_turns,
                                        clawt_provenance_steps_for_turn);
        job->ledger.tasks = read_ledger(job->provenance, job->want_tasks,
                                        clawt_provenance_steps_for_task);
    }

    g_task_return_boolean(task, TRUE);
}

/* Rewrites each checked commit's branch_tasks without the dropped ones. */
static void
on_why_prepared(GObject *source, GAsyncResult *result, gpointer user_data)
{
    WhyJob *job = user_data;
    guint i;

    (void)source;
    (void)g_task_propagate_boolean(G_TASK(result), NULL);

    for (i = 0; i < job->branch_checks->len; i++) {
        BranchCheck *check = g_ptr_array_index(job->branch_checks, i);
        JsonArray *kept = json_array_new();
        JsonArray *was;
        guint j;

        if (!json_object_has_member(check->commit, "branch_tasks")) {
            json_array_unref(kept);
            continue;
        }

        was = json_object_get_array_member(check->commit, "branch_tasks");

        for (j = 0; j < json_array_get_length(was); j++) {
            const gchar *id = json_array_get_string_element(was, j);
            gboolean dropped = FALSE;
            guint k;

            for (k = 0; k < job->branch_checks->len; k++) {
                BranchCheck *other = g_ptr_array_index(job->branch_checks, k);

                if (other->commit == check->commit && other->drop &&
                    g_strcmp0(other->task_id, id) == 0)
                    dropped = TRUE;
            }

            if (!dropped)
                json_array_add_string_element(kept, id);
        }

        json_object_set_array_member(check->commit, "branch_tasks", kept);
    }

    why_join(job);
}

/* Adds @key to @want once, while there is room for it. */
static void
want(GPtrArray *want, GHashTable *seen, const gchar *key)
{
    if (key == NULL || *key == '\0' || g_hash_table_contains(seen, key) ||
        g_hash_table_size(seen) >= WHY_LEDGER_LOOKUPS_MAX)
        return;

    g_hash_table_add(seen, g_strdup(key));
    g_ptr_array_add(want, g_strdup(key));
}

/*
 * The record stage (VENTURE #366): for each commit whose trailers name
 * nothing, the daemon's record of the turn that made it, read on a
 * worker, then put on the commit in the trailers' shape under
 * WHY_RECORDED_MEMBER on the main loop.
 */
static void why_after_records(WhyJob *job);

typedef struct {
    JsonObject            *commit;  /* in job->blame */
    gchar                 *sha;
    ClawtProvenanceCommit *found;
} RecordLookup;

static void
record_lookup_free(gpointer data)
{
    RecordLookup *lookup = data;

    g_free(lookup->sha);
    clawt_provenance_commit_free(lookup->found);
    g_free(lookup);
}

static void
why_records_thread(GTask        *task,
                   gpointer      source,
                   gpointer      data,
                   GCancellable *cancellable)
{
    ClawtProvenance *ledger = g_object_get_data(G_OBJECT(task), "ledger");
    GPtrArray *lookups = data;
    guint i;

    (void)source;
    (void)cancellable;

    for (i = 0; i < lookups->len; i++) {
        RecordLookup *lookup = g_ptr_array_index(lookups, i);

        lookup->found = clawt_provenance_commit_lookup(ledger, lookup->sha,
                                                       NULL);
    }

    g_task_return_boolean(task, TRUE);
}

/* One trailer value, as an array the way the commit's trailers hold it. */
static void
add_recorded(JsonObject *trailers, const gchar *key, const gchar *value)
{
    JsonArray *values;

    if (value == NULL || *value == '\0')
        return;

    values = json_array_new();
    json_array_add_string_element(values, value);
    json_object_set_array_member(trailers, key, values);
}

static void
on_why_records(GObject *source, GAsyncResult *result, gpointer user_data)
{
    WhyJob *job = user_data;
    GPtrArray *lookups = g_task_get_task_data(G_TASK(result));
    guint i;

    (void)source;
    (void)g_task_propagate_boolean(G_TASK(result), NULL);

    for (i = 0; i < lookups->len; i++) {
        RecordLookup *lookup = g_ptr_array_index(lookups, i);
        JsonObject *said;

        if (lookup->found == NULL)
            continue;

        said = json_object_new();
        add_recorded(said, CLAWT_PROVENANCE_TRAILER_TASK, lookup->found->task);
        add_recorded(said, CLAWT_PROVENANCE_TRAILER_AGENT,
                     lookup->found->agent);
        add_recorded(said, CLAWT_PROVENANCE_TRAILER_TURN, lookup->found->turn);
        add_recorded(said, CLAWT_PROVENANCE_TRAILER_REQUEST,
                     lookup->found->request);
        json_object_set_object_member(lookup->commit, WHY_RECORDED_MEMBER,
                                      said);
    }

    why_after_records(job);
}

/*
 * After blame, on the main loop: the commits with no trailers are looked
 * up in the daemon's record first (on a worker), then the rest of the
 * answer is prepared from whichever names each commit's turn.
 */
static void
why_after_blame(WhyJob *job)
{
    JsonObject *blame = json_node_get_object(job->blame);
    JsonArray *commits = json_object_has_member(blame, "commits")
        ? json_object_get_array_member(blame, "commits") : NULL;
    g_autoptr(GPtrArray) lookups = g_ptr_array_new_with_free_func(
        record_lookup_free);
    GTask *task;
    guint i;

    for (i = 0; commits != NULL && i < json_array_get_length(commits); i++) {
        JsonNode *node = json_array_get_element(commits, i);
        JsonObject *commit = (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
            ? json_node_get_object(node) : NULL;
        RecordLookup *lookup;

        if (commit == NULL)
            continue;

        /* A blame a client sent may not bring a record of its own. */
        if (json_object_has_member(commit, WHY_RECORDED_MEMBER))
            json_object_remove_member(commit, WHY_RECORDED_MEMBER);

        if (job->daemon->provenance == NULL ||
            obj_string(commit, "sha") == NULL ||
            json_object_get_boolean_member_with_default(commit, "uncommitted",
                                                        FALSE) ||
            trailers_say_anything(json_object_has_member(commit, "trailers")
                ? json_object_get_object_member(commit, "trailers") : NULL) ||
            lookups->len >= WHY_LEDGER_LOOKUPS_MAX)
            continue;

        lookup = g_new0(RecordLookup, 1);
        lookup->commit = commit;
        lookup->sha = g_strdup(obj_string(commit, "sha"));
        g_ptr_array_add(lookups, lookup);
    }

    if (lookups->len == 0) {
        why_after_records(job);
        return;
    }

    if (job->daemon->main_context != NULL)
        g_main_context_push_thread_default(job->daemon->main_context);

    task = g_task_new(NULL, NULL, on_why_records, job);
    g_object_set_data_full(G_OBJECT(task), "ledger",
                           g_object_ref(job->daemon->provenance),
                           g_object_unref);
    g_task_set_task_data(task, g_steal_pointer(&lookups),
                         (GDestroyNotify)g_ptr_array_unref);
    g_task_run_in_thread(task, why_records_thread);
    g_object_unref(task);

    if (job->daemon->main_context != NULL)
        g_main_context_pop_thread_default(job->daemon->main_context);
}

/*
 * After blame, on the main loop: the branch fallback's candidates are
 * looked up (their bases are the task store's), and the turns and tasks
 * the answer will ask the ledger about are listed; then the checks and
 * the ledger reads run on a worker before the join.
 */
static void
why_after_records(WhyJob *job)
{
    JsonObject *blame = json_node_get_object(job->blame);
    JsonArray *commits = json_object_has_member(blame, "commits")
        ? json_object_get_array_member(blame, "commits") : NULL;
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash,
                                                       g_str_equal, g_free,
                                                       NULL);
    GTask *task;
    guint i;

    job->branch_checks = g_ptr_array_new_with_free_func(branch_check_free);
    job->want_turns = g_ptr_array_new_with_free_func(g_free);
    job->want_tasks = g_ptr_array_new_with_free_func(g_free);
    job->costs = g_ptr_array_new_with_free_func(why_cost_free);

    if (job->daemon->provenance != NULL)
        job->provenance = g_object_ref(job->daemon->provenance);

    for (i = 0; commits != NULL && i < json_array_get_length(commits); i++) {
        JsonNode *node = json_array_get_element(commits, i);
        JsonObject *commit = (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
            ? json_node_get_object(node) : NULL;
        JsonObject *trailers;
        JsonArray *tasks;
        guint j;

        if (commit == NULL)
            continue;

        /*
         * The ledger keys: the commit's turns, else its task(s) -- from
         * its trailers, or from the daemon's record when it has none.
         */
        trailers = commit_said_by(commit, NULL);

        /*
         * The turn add_answer() prices: the last turn trailer, with the
         * agent's paths worked out here, where the config is read.
         */
        {
            const gchar *agent = trailer_last(
                trailers, CLAWT_PROVENANCE_TRAILER_AGENT, NULL);
            const gchar *turn = trailer_last(
                trailers, CLAWT_PROVENANCE_TRAILER_TURN, NULL);
            g_autofree gchar *state_dir = NULL;

            if (agent != NULL && turn != NULL &&
                why_cost_find(job->costs, agent, turn) == NULL &&
                (state_dir = clawt_config_agent_state_dir(
                     job->daemon->config, agent)) != NULL) {
                WhyCost *cost = g_new0(WhyCost, 1);

                cost->agent = g_strdup(agent);
                cost->turn = g_strdup(turn);
                cost->ledger_path = clawt_usage_ledger_path(state_dir);
                cost->db_path = clawt_usage_database_path(state_dir);
                g_ptr_array_add(job->costs, cost);
            }
        }

        if (trailers != NULL) {
            JsonArray *turns = json_object_has_member(
                trailers, CLAWT_PROVENANCE_TRAILER_TURN)
                ? json_object_get_array_member(
                    trailers, CLAWT_PROVENANCE_TRAILER_TURN) : NULL;
            JsonArray *named = json_object_has_member(
                trailers, CLAWT_PROVENANCE_TRAILER_TASK)
                ? json_object_get_array_member(
                    trailers, CLAWT_PROVENANCE_TRAILER_TASK) : NULL;
            guint n_turns = turns != NULL ? json_array_get_length(turns) : 0;

            for (j = 0; j < MIN(n_turns, WHY_TURNS_PER_COMMIT); j++)
                want(job->want_turns, seen,
                     json_array_get_string_element(turns, j));

            if (n_turns == 0 && named != NULL &&
                json_array_get_length(named) > 0)
                want(job->want_tasks, seen, json_array_get_string_element(
                    named, json_array_get_length(named) - 1));
        }

        if (!json_object_has_member(commit, "branch_tasks"))
            continue;

        tasks = json_object_get_array_member(commit, "branch_tasks");

        for (j = 0; tasks != NULL && j < json_array_get_length(tasks); j++) {
            const gchar *id = json_array_get_string_element(tasks, j);
            g_autoptr(ClawtTask) known = lookup_task(job->daemon, id);
            BranchCheck *check = g_new0(BranchCheck, 1);

            check->commit = commit;
            check->task_id = g_strdup(id);
            check->sha = g_strdup(obj_string(commit, "sha"));
            check->base = known != NULL
                ? g_strdup(clawt_task_get_checkout_base(known)) : NULL;
            g_ptr_array_add(job->branch_checks, check);

            want(job->want_tasks, seen, id);
        }
    }

    if (job->branch_checks->len == 0 && job->provenance == NULL &&
        job->costs->len == 0) {
        why_join(job);
        return;
    }

    if (job->daemon->main_context != NULL)
        g_main_context_push_thread_default(job->daemon->main_context);

    task = g_task_new(NULL, NULL, on_why_prepared, job);
    g_task_set_task_data(task, job, NULL);
    g_task_run_in_thread(task, why_prepare_thread);
    g_object_unref(task);

    if (job->daemon->main_context != NULL)
        g_main_context_pop_thread_default(job->daemon->main_context);
}

static void
on_why_blamed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    WhyJob *job = user_data;
    g_autoptr(GError) error = NULL;
    JsonNode *blame;

    (void)source;

    blame = g_task_propagate_pointer(G_TASK(result), &error);

    if (blame == NULL) {
        why_finish(job, NULL, error);
        why_job_free(job);
        return;
    }

    job->blame = blame;
    why_after_blame(job);
}

/*
 * Starts a job.  A blame the client already made (the CLI's fast path
 * for a repository on its own machine) goes straight on; otherwise git
 * runs on a worker.
 */
static void
why_start(WhyJob *job)
{
    GTask *task;

    if (job->blame != NULL && JSON_NODE_HOLDS_OBJECT(job->blame) &&
        json_node_get_object(job->blame) != NULL) {
        why_after_blame(job);
        return;
    }

    g_clear_pointer(&job->blame, json_node_unref);

    /* The daemon's own context, pushed so the callback lands on it. */
    if (job->daemon->main_context != NULL)
        g_main_context_push_thread_default(job->daemon->main_context);

    task = g_task_new(NULL, NULL, on_why_blamed, job);
    g_task_set_task_data(task, job, NULL);
    g_task_run_in_thread(task, why_blame_thread);
    g_object_unref(task);

    if (job->daemon->main_context != NULL)
        g_main_context_pop_thread_default(job->daemon->main_context);
}

/*
 * Where the history of @task's checkout lives, besides the checkout: a
 * worktree's git directory is under the repository it was added from
 * (<repo>/.git/worktrees/<name>, sharing <repo>/.git).  NULL for a
 * clone, whose history is inside the checkout.  The repository path is
 * the daemon's record, never the checkout's `.git` file, which the
 * agent can rewrite.
 */
static gchar *
task_git_root(ClawtTask *task)
{
    const gchar *repo = clawt_task_get_checkout_repo(task);

    if (clawt_task_get_checkout_mode(task) != CLAWT_CHECKOUT_WORKTREE ||
        repo == NULL || !g_path_is_absolute(repo))
        return NULL;

    return clawt_provenance_git_dir(repo);
}

/*
 * The directories @viewer may ask `why` about (#149 review): the
 * checkouts of the tasks it owns (viewer_owns_task()) that the task
 * manager holds, and every repository the operator lists in
 * provenance.agent_repos.  Never NULL for an agent -- an empty list
 * refuses everything.
 *
 * @out_git_roots: where those repositories' histories may be (#149
 * round 2): the same directories, and the git directory of the
 * repository each worktree checkout was added from.
 */
static GStrv
agent_roots(ClawtDaemon *self, const gchar *viewer, GStrv *out_git_roots)
{
    g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
    g_autoptr(GStrvBuilder) git = g_strv_builder_new();
    g_auto(GStrv) allowed = NULL;
    guint i;

    if (self->tasks != NULL) {
        g_autoptr(GPtrArray) tasks = clawt_task_manager_list(self->tasks, NULL,
                                                             TRUE);

        for (i = 0; i < tasks->len; i++) {
            ClawtTask *task = g_ptr_array_index(tasks, i);
            const gchar *checkout = clawt_task_get_checkout_path(task);
            g_autofree gchar *history = NULL;

            if (clawt_task_get_checkout_mode(task) == CLAWT_CHECKOUT_NONE ||
                checkout == NULL || !g_path_is_absolute(checkout) ||
                !viewer_owns_task(self, viewer, task))
                continue;

            g_strv_builder_add(builder, checkout);
            g_strv_builder_add(git, checkout);

            history = task_git_root(task);
            if (history != NULL)
                g_strv_builder_add(git, history);
        }
    }

    allowed = self->config != NULL
        ? clawt_config_get_string_list(self->config, "provenance.agent_repos")
        : NULL;

    for (i = 0; allowed != NULL && allowed[i] != NULL; i++) {
        if (g_path_is_absolute(allowed[i])) {
            g_strv_builder_add(builder, allowed[i]);
            g_strv_builder_add(git, allowed[i]);
        }
    }

    *out_git_roots = g_strv_builder_end(git);

    return g_strv_builder_end(builder);
}

/* @a and @b together, for what git may read; NULL when @a is. */
static GStrv
strv_union(const gchar * const *a, const gchar * const *b)
{
    g_autoptr(GStrvBuilder) builder = NULL;
    guint i;

    if (a == NULL)
        return NULL;

    builder = g_strv_builder_new();
    for (i = 0; a[i] != NULL; i++)
        g_strv_builder_add(builder, a[i]);
    for (i = 0; b != NULL && b[i] != NULL; i++)
        g_strv_builder_add(builder, b[i]);

    return g_strv_builder_end(builder);
}

/*
 * Fills @job's repository from what was asked: `task` resolves to its
 * checkout as it stands, or once removed to its branch in the repository.
 * Refuses a request that names neither a path nor a usable task.
 *
 * @viewer, an agent, may name only a task it owns, and a path or repo
 * only under agent_roots(); what it may read is kept in job->roots and
 * checked again on the worker, before and after git finds the top
 * level.  The operator (%NULL) may name anything.
 */
static gboolean
why_resolve(ClawtDaemon *self, WhyJob *job, JsonObject *arguments,
            const gchar *viewer, GError **error)
{
    const gchar *task_id = obj_string(arguments, "task");
    const gchar *path = obj_string(arguments, "path");
    gint64 first = obj_int(arguments, "line");
    gint64 last = obj_int(arguments, "line_end");

    if (path == NULL || *path == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "path is required");
        return FALSE;
    }

    if (first <= 0 || first > G_MAXINT || last < 0 || last > G_MAXINT) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "line is a line number, from 1");
        return FALSE;
    }

    job->path = g_strdup(path);
    job->first = (guint)first;
    job->last = (guint)last;
    job->repo = g_strdup(obj_string(arguments, "repo"));
    job->rev = g_strdup(obj_string(arguments, "rev"));

    /* Refused here as well as in git's layer: never an option to git. */
    if (job->rev != NULL && job->rev[0] == '-') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "rev must name a commit: a branch, a tag or an "
                            "object name");
        return FALSE;
    }

    if (task_id != NULL) {
        g_autoptr(ClawtTask) task = lookup_task(self, task_id);
        const gchar *checkout;

        if (task == NULL ||
            clawt_task_get_checkout_mode(task) == CLAWT_CHECKOUT_NONE) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                        "%s has no checkout to read", task_id);
            return FALSE;
        }

        if (!viewer_owns_task(self, viewer, task)) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_PERMISSION_DENIED,
                                CLAWT_PROVENANCE_NOT_YOURS);
            return FALSE;
        }

        checkout = clawt_task_get_checkout_path(task);
        g_free(job->repo);

        if (checkout != NULL && g_file_test(checkout, G_FILE_TEST_IS_DIR)) {
            job->repo = g_strdup(checkout);
        } else {
            job->repo = g_strdup(clawt_task_get_checkout_repo(task));
            g_free(job->rev);
            job->rev = g_strdup(clawt_task_get_checkout_branch(task));
        }

        /*
         * An owned task's checkout, or -- once the checkout is removed --
         * its repository, read at the task's branch (docs/provenance.org,
         * "When the checkout is gone").  A worktree's history is in the
         * repository it was added from.
         */
        if (viewer != NULL && job->repo != NULL) {
            g_autofree gchar *history = g_strcmp0(job->repo, checkout) == 0
                ? task_git_root(task) : NULL;

            job->roots = g_new0(gchar *, 2);
            job->roots[0] = g_strdup(job->repo);
            job->git_roots = g_new0(gchar *, 3);
            job->git_roots[0] = g_strdup(job->repo);
            job->git_roots[1] = g_steal_pointer(&history);
        }
    } else if (viewer != NULL) {
        job->roots = agent_roots(self, viewer, &job->git_roots);
    }

    job->read_roots = strv_union((const gchar * const *)job->roots,
                                 (const gchar * const *)job->git_roots);

    /* An agent with nothing it may read is refused before any git. */
    if (viewer != NULL && (job->roots == NULL || job->roots[0] == NULL)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                            CLAWT_PROVENANCE_NOT_YOURS);
        return FALSE;
    }

    if (!g_path_is_absolute(job->path) && job->repo == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "a relative path needs repo or task to say "
                            "where it is");
        return FALSE;
    }

    return TRUE;
}

/* clawtilla_why, from the tools' hook. */
static void
on_tool_why(const gchar       *agent_id,
            const gchar       *room,
            JsonObject        *arguments,
            ClawtMcpGrokReply  reply,
            gpointer           reply_data,
            gpointer           user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(GError) error = NULL;
    WhyJob *job = g_new0(WhyJob, 1);

    (void)room;

    job->daemon = g_object_ref(self);
    job->viewer = g_strdup(agent_id != NULL ? agent_id : "");
    job->reply = reply;
    job->reply_data = reply_data;

    /*
     * The tool is an agent's door whoever it says it is: no agent id is
     * still not the operator, so it is an agent that owns nothing.
     */
    if (arguments == NULL ||
        !why_resolve(self, job, arguments, job->viewer, &error)) {
        g_autofree gchar *said = clawt_provenance_error_for_agent(error);

        reply(error != NULL ? said : "path and line are required", TRUE,
              reply_data);
        why_job_free(job);
        return;
    }

    /* At most WHY_PER_AGENT_MAX at once; why_job_free() gives it back. */
    {
        guint running;

        if (self->why_running == NULL)
            self->why_running = g_hash_table_new_full(g_str_hash,
                                                      g_str_equal, g_free,
                                                      NULL);

        running = GPOINTER_TO_UINT(g_hash_table_lookup(self->why_running,
                                                       job->viewer));

        if (running >= WHY_PER_AGENT_MAX) {
            g_autofree gchar *busy = g_strdup_printf(
                "you already have %u why questions running; ask again when "
                "one has answered", (guint)WHY_PER_AGENT_MAX);

            reply(busy, TRUE, reply_data);
            why_job_free(job);
            return;
        }

        g_hash_table_replace(self->why_running, g_strdup(job->viewer),
                             GUINT_TO_POINTER(running + 1));
        job->counted = TRUE;
    }

    why_start(job);
}

/* ── Recording what a turn committed (VENTURE #366) ──────────────── */

/*
 * How many commits one turn's end reads from the checkout, newest
 * first.  A turn that made more than this is not the case being kept.
 */
#define RECORD_COMMITS_MAX (256)

/*
 * How far before the turn began a commit's own time may be and still be
 * the turn's: the clock git stamps with is not the daemon's (a guest's,
 * a container's), and a commit made in the turn's first second would
 * otherwise round below the start.  A commit older than this was made
 * before the turn -- an earlier turn whose end was never seen, or the
 * base branch's work brought in by a rebase -- and is not this turn's to
 * claim, so it is left unrecorded rather than misnamed.
 */
#define RECORD_CLOCK_SLACK_SECONDS (60)

/* How many journal rows one turn's commits add to its task. */
#define RECORD_JOURNAL_ROWS (20)

static guint record_delay_ms;

void
clawt_daemon_provenance_set_record_delay(guint milliseconds)
{
    g_atomic_int_set(&record_delay_ms, (gint)milliseconds);
}

/* Copied inputs for one turn's record.  The worker never reads the task. */
typedef struct {
    ClawtDaemon     *daemon;    /* ref */
    ClawtProvenance *ledger;    /* ref */
    gchar           *checkout;
    gchar           *base;
    gchar           *branch;
    GStrv            read_roots;
    gchar           *task_id;
    gchar           *agent_id;
    gchar           *turn_id;
    gchar           *request;
    gint64           started;   /* seconds */
    GPtrArray       *fresh;     /* gchar*: the shas recorded now */
} TurnRecord;

static void
turn_record_free(gpointer data)
{
    TurnRecord *job = data;

    if (job == NULL)
        return;

    g_clear_object(&job->daemon);
    g_clear_object(&job->ledger);
    g_free(job->checkout);
    g_free(job->base);
    g_free(job->branch);
    g_strfreev(job->read_roots);
    g_free(job->task_id);
    g_free(job->agent_id);
    g_free(job->turn_id);
    g_free(job->request);
    g_clear_pointer(&job->fresh, g_ptr_array_unref);
    g_free(job);
}

/*
 * git and the ledger, off the loop.  Every failure is a debug line: the
 * record is a convenience for `why`, and a checkout that has gone, or a
 * git that will not run confined, costs the turn nothing.
 */
static void
turn_record_thread(GTask *task, gpointer source, gpointer task_data,
                   GCancellable *cancellable)
{
    TurnRecord *job = task_data;
    g_autoptr(GPtrArray) commits = NULL;
    g_autoptr(GPtrArray) made = NULL;
    g_autoptr(GError) error = NULL;
    guint delay = (guint)g_atomic_int_get(&record_delay_ms);
    guint i;

    (void)source;
    (void)cancellable;

    /* the test hook's slow repository */
    if (delay > 0)
        g_usleep((gulong)delay * 1000);

    if (!g_file_test(job->checkout, G_FILE_TEST_IS_DIR)) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    commits = clawt_provenance_commits_between(
        job->checkout, job->base, job->branch,
        (const gchar * const *)job->read_roots, RECORD_COMMITS_MAX, &error);

    if (commits == NULL) {
        g_debug("provenance: %s: the commits of turn %s were not read: %s",
                job->task_id, job->turn_id, error->message);
        g_task_return_boolean(task, TRUE);
        return;
    }

    made = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_provenance_commit_free);

    for (i = 0; i < commits->len; i++) {
        ClawtProvenanceCommit *commit = g_ptr_array_index(commits, i);

        if (commit->at < job->started - RECORD_CLOCK_SLACK_SECONDS)
            continue;

        commit->task = g_strdup(job->task_id);
        commit->agent = g_strdup(job->agent_id);
        commit->turn = g_strdup(job->turn_id);
        commit->request = g_strdup(job->request);
        g_ptr_array_add(made, clawt_provenance_commit_copy(commit));
    }

    if (made->len > 0 &&
        !clawt_provenance_record_commits(job->ledger, made, &job->fresh,
                                         &error))
        g_debug("provenance: %s: the commits of turn %s were not recorded: "
                "%s", job->task_id, job->turn_id, error->message);

    g_task_return_boolean(task, TRUE);
}

/*
 * Back on the loop: the task's journal names each commit the turn made,
 * which is what the task record reads back.  A journal row alone, as
 * for a later turn: nothing a client draws has changed.
 */
static void
on_turn_recorded(GObject *source, GAsyncResult *result, gpointer user_data)
{
    TurnRecord *job = g_task_get_task_data(G_TASK(result));
    ClawtDaemon *self = job->daemon;
    ClawtTaskStore *store;
    ClawtTask *task;
    guint i;

    (void)source;
    (void)user_data;
    (void)g_task_propagate_boolean(G_TASK(result), NULL);

    if (self->provenance_records_running > 0)
        self->provenance_records_running--;

    if (job->fresh == NULL || job->fresh->len == 0 || self->tasks == NULL)
        return;

    task = clawt_task_manager_get(self->tasks, job->task_id);
    store = clawt_task_manager_get_store(self->tasks);

    if (task == NULL || store == NULL)
        return;

    /* Oldest first, as they were made: rev-list gave newest first. */
    for (i = job->fresh->len; i > 0; i--) {
        const gchar *sha = g_ptr_array_index(job->fresh, i - 1);
        g_autofree gchar *what = NULL;

        if (job->fresh->len - i >= RECORD_JOURNAL_ROWS) {
            what = g_strdup_printf("and %u more commits in turn %s",
                                   i, job->turn_id);
            (void)clawt_task_store_add_journal(store, job->task_id,
                                               clawt_task_get_state(task),
                                               what, NULL);
            break;
        }

        what = g_strdup_printf("commit %.12s in turn %s", sha, job->turn_id);
        (void)clawt_task_store_add_journal(store, job->task_id,
                                           clawt_task_get_state(task), what,
                                           NULL);
    }
}

void
clawt_daemon_provenance_turn_ending(ClawtDaemon *self,
                                    ClawtAgent  *agent,
                                    const gchar *room_id)
{
    g_autofree gchar *git_root = NULL;
    g_autoptr(GStrvBuilder) roots = NULL;
    const gchar *task_id;
    const gchar *turn_id;
    const gchar *request;
    ClawtTask *task;
    TurnRecord *job;
    GTask *record;
    gint64 started;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent == NULL || self->tasks == NULL || self->provenance == NULL)
        return;

    task_id = clawt_agent_get_turn_task_id_in(agent, room_id);
    turn_id = clawt_agent_get_turn_id_in(agent, room_id);
    started = clawt_agent_get_turn_started_in(agent, room_id);
    task = task_id != NULL ? clawt_task_manager_get(self->tasks, task_id)
                           : NULL;

    /*
     * No turn start, no window to judge a commit by: recording nothing
     * is the honest answer, and `why` falls back to the branch.
     */
    if (task == NULL || turn_id == NULL || started <= 0 ||
        clawt_task_get_checkout_mode(task) == CLAWT_CHECKOUT_NONE ||
        clawt_task_get_checkout_path(task) == NULL ||
        clawt_task_get_checkout_base(task) == NULL)
        return;

    request = clawt_task_get_request_message(task);

    if (request == NULL)
        request = clawt_agent_get_turn_message_id_in(agent, room_id);

    /*
     * What git may read: the checkout, and for a worktree the repository
     * it was added from -- the daemon's record of it, never the
     * checkout's own `.git` file, which the agent can rewrite.
     */
    git_root = task_git_root(task);
    roots = g_strv_builder_new();
    g_strv_builder_add(roots, clawt_task_get_checkout_path(task));
    if (git_root != NULL)
        g_strv_builder_add(roots, git_root);

    job = g_new0(TurnRecord, 1);
    job->daemon = g_object_ref(self);
    job->ledger = g_object_ref(self->provenance);
    job->checkout = g_strdup(clawt_task_get_checkout_path(task));
    job->base = g_strdup(clawt_task_get_checkout_base(task));
    job->branch = g_strdup(clawt_task_get_checkout_branch(task));
    job->read_roots = g_strv_builder_end(roots);
    job->task_id = g_strdup(task_id);
    job->agent_id = g_strdup(clawt_agent_get_id(agent));
    job->turn_id = g_strdup(turn_id);
    job->request = g_strdup(request);
    job->started = started / G_USEC_PER_SEC;

    self->provenance_records_running++;

    /* The daemon's own context, pushed so the callback lands on it. */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);

    record = g_task_new(NULL, NULL, on_turn_recorded, NULL);
    g_task_set_source_tag(record, clawt_daemon_provenance_turn_ending);
    g_task_set_task_data(record, job, turn_record_free);
    g_task_run_in_thread(record, turn_record_thread);
    g_object_unref(record);

    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);
}

/* ── IPC ─────────────────────────────────────────────────────────── */

JsonNode *
clawt_daemon_handle_provenance(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
){
    *handled = TRUE;

    if (g_strcmp0(kind, "provenance.why") == 0) {
        g_autoptr(GError) error = NULL;
        WhyJob *job = g_new0(WhyJob, 1);

        job->daemon = g_object_ref(self);
        job->actor = g_strdup(clawt_change_actor_get());
        job->via = g_strdup(clawt_change_actor_get_via());

        if (payload == NULL ||
            !why_resolve(self, job, payload, NULL, &error)) {
            why_job_free(job);
            return clawt_ipc_error_new(request,
                                       error != NULL ? error->code
                                           : CLAWT_ERROR_INVALID_ARGUMENT,
                                       error != NULL ? error->message
                                           : "path and line are required");
        }

        if (json_object_has_member(payload, "blame")) {
            JsonNode *blame = json_object_get_member(payload, "blame");

            if (blame != NULL && JSON_NODE_HOLDS_OBJECT(blame))
                job->blame = json_node_copy(blame);
        }

        job->pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (job->pending == NULL) {
            why_job_free(job);
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");
        }

        why_start(job);
        return NULL;
    }

    if (g_strcmp0(kind, "provenance.steps") == 0) {
        g_autoptr(JsonBuilder) builder = json_builder_new();
        g_autoptr(GPtrArray) rows = NULL;
        g_autoptr(GError) error = NULL;
        const gchar *turn = clawt_ipc_payload_string(payload, "turn");
        const gchar *task = clawt_ipc_payload_string(payload, "task");
        const gchar *rehearsal = clawt_ipc_payload_string(payload,
                                                          "rehearsal_id");
        guint i;

        if (self->provenance == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "this daemon keeps no provenance "
                                       "ledger: provenance.db would not "
                                       "open (see its log)");

        if (turn != NULL)
            rows = clawt_provenance_steps_for_turn(self->provenance, turn,
                                                   &error);
        else if (task != NULL)
            rows = clawt_provenance_steps_for_task(self->provenance, task,
                                                   &error);
        else if (rehearsal != NULL)
            rows = clawt_provenance_steps_for_rehearsal(self->provenance,
                                                        rehearsal, &error);
        else
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "turn, task or rehearsal_id is "
                                       "required");

        if (rows == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       error->message);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "steps");
        json_builder_begin_array(builder);
        for (i = 0; i < rows->len; i++)
            clawt_provenance_step_to_json(g_ptr_array_index(rows, i), builder);
        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    *handled = FALSE;
    return NULL;
}

/* ── Setup ───────────────────────────────────────────────────────── */

void
clawt_daemon_provenance_setup(ClawtDaemon *self)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    gint64 keep_days;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->state_dir == NULL || self->provenance != NULL)
        return;

    /* Where `why` makes its empty work trees without XDG_RUNTIME_DIR. */
    clawt_provenance_set_state_dir(self->state_dir);

    path = g_build_filename(self->state_dir, PROVENANCE_DATABASE_NAME, NULL);
    self->provenance = clawt_provenance_new(path, &error);

    if (self->provenance == NULL) {
        /*
         * A warning rather than a refusal to start: without the ledger
         * `why` still answers from git and the task tree, and says it
         * has no steps.
         */
        g_warning("provenance: could not open %s, so no steps are kept: %s",
                  path, error != NULL ? error->message : "unknown");
    } else {
        keep_days = clawt_config_get_int(self->config, "provenance.keep_days");
        clawt_provenance_prune(self->provenance,
                               (guint)CLAMP(keep_days, 0, 36500));
    }

    if (self->bus != NULL && self->provenance != NULL)
        self->provenance_bus_handler = g_signal_connect(
            self->bus, "event", G_CALLBACK(on_bus_event), self);

    if (self->mcp_tools != NULL) {
        static const ClawtMcpProvenanceHooks hooks = {
            on_tool_call,
            on_tool_why
        };

        clawt_mcp_tools_set_provenance_hooks(self->mcp_tools, &hooks, self,
                                             NULL);
    }
}

void
clawt_daemon_provenance_prune(ClawtDaemon *self)
{
    gint64 keep_days;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->provenance == NULL)
        return;

    keep_days = clawt_config_get_int(self->config, "provenance.keep_days");
    clawt_provenance_prune(self->provenance, (guint)CLAMP(keep_days, 0, 36500));
}

void
clawt_daemon_provenance_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->mcp_tools != NULL)
        clawt_mcp_tools_set_provenance_hooks(self->mcp_tools, NULL, NULL,
                                             NULL);

    if (self->provenance_bus_handler != 0 && self->bus != NULL)
        g_signal_handler_disconnect(self->bus, self->provenance_bus_handler);

    self->provenance_bus_handler = 0;

    /*
     * Closed, not only let go of: a turn's commits still being read on a
     * worker hold the ledger too, and its last rows would wait for them.
     */
    if (self->provenance != NULL)
        clawt_provenance_close(self->provenance);

    g_clear_object(&self->provenance);

    /* A question still running finds no table and gives nothing back. */
    g_clear_pointer(&self->why_running, g_hash_table_unref);
}
