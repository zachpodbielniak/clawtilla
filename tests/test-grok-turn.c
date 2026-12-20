/*
 * test-grok-turn.c - A Grok CLI turn ends once, with its last words
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #194.  The forge team's Grok agents had their tasks closed on
 * the first sentence of a turn: "I'll read both review reports..." was
 * the recorded result of a security fix whose commit landed three hours
 * later with no report anywhere.  Three things were wrong, and each has
 * tests here:
 *
 *   - the reply of a Grok turn reaches the daemon as one message per
 *     stretch of text (libreclaw sends a reply's segments separately),
 *     and the first settled the task.  The tests replay what libreclaw
 *     sends for such a turn: typing on, a prose step for each stretch a
 *     tool call followed, typing off, then the parts in order;
 *
 *   - Grok calls every MCP tool through its use_tool meta-tool, so
 *     clawtilla_task_progress streamed as a step named "use_tool", read
 *     as the turn carrying on, and released the hold it had just set;
 *
 *   - the assignee's real report, sent with clawtilla_task_complete once
 *     the task had closed, was refused.  Since 0.95.1 (VENTURE #491) the
 *     turn's words wait for the delegator's review instead, and the
 *     report completes the task there; an inference that still closes a
 *     task is amended inside orchestration.task_amend_minutes.
 */

#include <clawtilla.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    ClawtDaemon  *daemon;
    GMainContext *context;

    ClawtLinkServer *links;
    ClawtAgent      *worker;
    ClawtAgent      *chief;
    ClawtTask       *task;
    const gchar     *room;

    /* Bodies of the messages the bus announced in the task's room. */
    GPtrArray       *said;
} Fixture;

/* The task's room, as a bus "message" event names it. */
static void
on_bus_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    Fixture *fixture = user_data;

    (void)bus;

    if (g_strcmp0(clawt_event_get_kind(event), "message") != 0 ||
        g_strcmp0(clawt_event_get_detail(event, "from"), "worker") != 0)
        return;

    g_ptr_array_add(fixture->said,
                    g_strdup(clawt_event_get_detail(event, "body")));
}

/*
 * A daemon with a delegator and a worker, everything under a temporary
 * directory (see test-daemon.c for why each of these is pinned), and a
 * task the chief gave the worker, delivered into their room.
 */
static void
fixture_setup(Fixture *fixture, const gchar *orchestration_yaml)
{
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-grok-turn-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);
    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "orchestration:\n"
        "%s"
        "skills:\n  dir: \"%s/skills\"\n"
        "agents:\n  - id: chief\n  - id: worker\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n",
        fixture->dir, fixture->dir, fixture->dir,
        orchestration_yaml != NULL ? orchestration_yaml
                                   : "  turn_reply_settle_ms: 50\n",
        fixture->dir, fixture->dir);
    g_file_set_contents(fixture->config_path, yaml, -1, &error);
    g_assert_no_error(error);

    /*
     * Thread-default, so the link server's socket sources land on the
     * loop the tests run: the burst test talks to it over a real socket.
     */
    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);
    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);
    g_assert_true(clawt_daemon_start(fixture->daemon, NULL));

    fixture->said = g_ptr_array_new_with_free_func(g_free);
    g_signal_connect(clawt_daemon_get_event_bus(fixture->daemon), "event",
                     G_CALLBACK(on_bus_event), fixture);

    fixture->links = clawt_daemon_get_link_server(fixture->daemon);
    fixture->worker = clawt_agent_manager_get(fixture->daemon->agents,
                                              "worker");
    fixture->chief = clawt_agent_manager_get(fixture->daemon->agents,
                                             "chief");
    fixture->room = clawt_room_get_id(clawt_room_manager_get_direct(
        fixture->daemon->rooms, "chief", "worker"));
    fixture->task = clawt_task_manager_create(fixture->daemon->tasks,
        "chief", "worker", "Fix the review findings", NULL, NULL);
    g_assert_nonnull(fixture->task);

    clawt_agent_deliver_turn(fixture->worker, fixture->room, 1, TRUE,
                             "chief", clawt_task_get_id(fixture->task));
}

static void
fixture_teardown(Fixture *fixture)
{
    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);

    while (g_main_context_iteration(fixture->context, FALSE))
        ;

    g_main_context_pop_thread_default(fixture->context);
    g_clear_pointer(&fixture->context, g_main_context_unref);
    g_clear_pointer(&fixture->said, g_ptr_array_unref);
    clawt_test_remove_tree(fixture->dir);
    g_clear_pointer(&fixture->dir, g_free);
    g_clear_pointer(&fixture->config_path, g_free);
}

/* ── What libreclaw sends ─────────────────────────────────────────── */

static void
typing(Fixture *fixture, gboolean on)
{
    g_signal_emit_by_name(fixture->links, "typing", "worker", fixture->room,
                          on);
}

/* A stretch of the turn's prose that a tool call followed. */
static void
prose(Fixture *fixture, const gchar *text)
{
    ClawtTurnStep *step = clawt_turn_step_new(CLAWT_STEP_TEXT, "worker",
                                              fixture->room, text, NULL,
                                              NULL, FALSE);

    clawt_daemon_note_step(fixture->daemon, step);
    clawt_turn_step_free(step);
}

/*
 * A Grok tool call: every MCP tool goes through use_tool, and libreclaw's
 * preview of its arguments -- the step's detail -- is the first string in
 * them, the `tool_name`.
 */
static void
grok_call(Fixture *fixture, const gchar *tool_name)
{
    ClawtTurnStep *step = clawt_turn_step_new(CLAWT_STEP_TOOL, "worker",
                                              fixture->room, NULL,
                                              "use_tool", tool_name, FALSE);

    clawt_daemon_note_step(fixture->daemon, step);
    clawt_turn_step_free(step);
}

static void
grok_search(Fixture *fixture, const gchar *query)
{
    ClawtTurnStep *step = clawt_turn_step_new(CLAWT_STEP_TOOL, "worker",
                                              fixture->room, NULL,
                                              "search_tool", query, FALSE);

    clawt_daemon_note_step(fixture->daemon, step);
    clawt_turn_step_free(step);
}

/* One part of the reply, in the task's thread. */
static void
part(Fixture *fixture, const gchar *body)
{
    g_signal_emit_by_name(fixture->links, "message", "worker", fixture->room,
                          body, clawt_task_get_id(fixture->task));
}

/* Runs the daemon's loop until @task leaves @state, or 5 s pass. */
static void
spin_while(Fixture *fixture, ClawtTaskState state)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    while (clawt_task_get_state(fixture->task) == state &&
           g_get_monotonic_time() < deadline)
        g_main_context_iteration(fixture->context, FALSE);
}

static gboolean
said(Fixture *fixture, const gchar *body)
{
    guint i;

    for (i = 0; i < fixture->said->len; i++) {
        if (g_strcmp0(g_ptr_array_index(fixture->said, i), body) == 0)
            return TRUE;
    }

    return FALSE;
}

static guint
notices(Fixture *fixture)
{
    return clawt_mailbox_depth(clawt_agent_get_mailbox(fixture->chief));
}

/*
 * Settle notices in the delegator's mailbox -- "Task <id> is finished" --
 * leaving out ordinary messages, such as a held turn's closing line,
 * which reaches the room's other member as any reply does.
 */
static guint
settle_notices(Fixture *fixture)
{
    g_autoptr(GPtrArray) items = clawt_mailbox_list(
        clawt_agent_get_mailbox(fixture->chief), NULL);
    guint i;
    guint n = 0;

    for (i = 0; i < items->len; i++) {
        const gchar *body = clawt_mailbox_item_get_body(
            g_ptr_array_index(items, i));

        if (g_test_verbose())
            g_test_message("chief's mailbox: %s", body);

        /*
         * A turn's last words go to chief for review (VENTURE #491):
         * that notice is the settle these tests count, as "is
         * finished" was before.
         */
        if (body != NULL && (strstr(body, " is finished") != NULL ||
                             strstr(body, "waiting for your review") != NULL))
            n++;
    }

    return n;
}

/* ── The reply's parts ────────────────────────────────────────────── */

/*
 * The turn from the bug, as libreclaw delivered it: an opening sentence,
 * work, a status line, more work, the report.  Three messages after the
 * typing indicator dropped, and only the last is the answer.  The first
 * two were streamed during the turn as prose steps -- a tool call
 * followed each -- which is how they are told apart.
 *
 * Fails on da93e114: the task completes with the opening sentence.
 */
static void
test_the_last_part_is_the_result(void)
{
    Fixture fixture = { 0 };

    fixture_setup(&fixture, NULL);

    typing(&fixture, TRUE);
    prose(&fixture, "I'll read both review reports, then fix them.");
    grok_call(&fixture, "clawtilla__clawtilla_computer_exec");

    /*
     * libreclaw's 25 s refresh of the indicator, mid-turn: a level, not
     * a new turn, and it must not forget the step above.
     */
    typing(&fixture, TRUE);

    prose(&fixture, "The commit is b0068922. The gate is next.");
    grok_call(&fixture, "clawtilla__clawtilla_computer_exec");
    typing(&fixture, FALSE);

    part(&fixture, "I'll read both review reports, then fix them.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_RUNNING);
    part(&fixture, "The commit is b0068922. The gate is next.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_RUNNING);
    part(&fixture, "Hand-back: b0068922, gate clean, 0 warnings.");

    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Hand-back: b0068922, gate clean, 0 warnings.");

    /* One settle notice, and the earlier parts kept in the room. */
    g_assert_cmpuint(notices(&fixture), ==, 1);
    g_assert_true(said(&fixture,
                       "I'll read both review reports, then fix them."));
    g_assert_true(said(&fixture,
                       "The commit is b0068922. The gate is next."));

    fixture_teardown(&fixture);
}

/*
 * A turn that ended on a tool call has no text after it: its one part
 * is the stretch the turn already streamed, and nothing will follow it.
 * The daemon cannot know that until a moment has passed, so the part is
 * held for orchestration.turn_reply_settle_ms and then settles the task.
 *
 * Fails on da93e114: the task completes the moment the part arrives,
 * which is the behaviour that closed tasks on an opening line.
 */
static void
test_a_turn_ending_on_a_tool_call_settles_after_the_wait(void)
{
    Fixture fixture = { 0 };

    fixture_setup(&fixture, NULL);

    typing(&fixture, TRUE);
    prose(&fixture, "Done: the docs are fixed.");
    grok_call(&fixture, "clawtilla__clawtilla_post_room");
    typing(&fixture, FALSE);

    part(&fixture, "Done: the docs are fixed.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_RUNNING);
    g_assert_cmpuint(notices(&fixture), ==, 0);

    spin_while(&fixture, CLAWT_TASK_RUNNING);

    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Done: the docs are fixed.");
    g_assert_cmpuint(notices(&fixture), ==, 1);

    fixture_teardown(&fixture);
}

/*
 * The agent's next turn in the room ends the wait: what was held was the
 * last turn's answer, settled against that turn and not the new one.
 *
 * Fails on da93e114 at the first check, for the reason above.
 */
static void
test_the_next_turn_settles_a_held_part(void)
{
    Fixture fixture = { 0 };

    fixture_setup(&fixture, "  turn_reply_settle_ms: 600000\n");

    typing(&fixture, TRUE);
    prose(&fixture, "Fixed and committed.");
    grok_call(&fixture, "clawtilla__clawtilla_computer_exec");
    typing(&fixture, FALSE);
    part(&fixture, "Fixed and committed.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_RUNNING);

    typing(&fixture, TRUE);

    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Fixed and committed.");

    fixture_teardown(&fixture);
}

/*
 * A reply that was not split -- Claude Code, or any turn with no prose
 * steps -- is the answer at once, as it always was: nothing is held and
 * no main loop has to run for the task to settle.
 */
static void
test_an_unsplit_reply_settles_at_once(void)
{
    Fixture fixture = { 0 };

    fixture_setup(&fixture, NULL);

    typing(&fixture, TRUE);
    grok_call(&fixture, "Bash");
    typing(&fixture, FALSE);
    part(&fixture, "All done.");

    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==, "All done.");

    fixture_teardown(&fixture);
}

/*
 * Prose that reasoning interrupted streams as two steps but is one
 * block of the reply, so one part: it is both steps, joined, and an
 * earlier part like any other.
 *
 * Fails with a one-step-per-part match: the part matches no step and is
 * taken as the answer, which is the original bug again.
 */
static void
test_a_part_may_be_several_steps(void)
{
    Fixture fixture = { 0 };
    ClawtTurnStep *step;

    fixture_setup(&fixture, "  turn_reply_settle_ms: 600000\n");

    typing(&fixture, TRUE);
    prose(&fixture, "Reading the reports.");
    step = clawt_turn_step_new(CLAWT_STEP_THINKING, "worker", fixture.room,
                               "Which one first?", NULL, NULL, FALSE);
    clawt_daemon_note_step(fixture.daemon, step);
    clawt_turn_step_free(step);
    prose(&fixture, "Mongoose's first.");
    grok_call(&fixture, "clawtilla__clawtilla_computer_exec");
    typing(&fixture, FALSE);

    part(&fixture, "Reading the reports.\nMongoose's first.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_RUNNING);
    part(&fixture, "Hand-back: both fixed.");

    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Hand-back: both fixed.");

    fixture_teardown(&fixture);
}

/*
 * libreclaw dropped steps it could not report in time ("N steps not
 * shown"): a part with no step no longer proves it is the last, so the
 * first unmatched part is held and the next one releases it as an
 * earlier part.  Without the rule, the first part settles the task.
 */
static void
test_dropped_steps_make_every_part_wait(void)
{
    Fixture fixture = { 0 };
    ClawtTurnStep *step;

    fixture_setup(&fixture, NULL);

    typing(&fixture, TRUE);
    prose(&fixture, "Starting.");
    grok_call(&fixture, "clawtilla__clawtilla_computer_exec");
    step = clawt_turn_step_new(CLAWT_STEP_STATUS, "worker", fixture.room,
        "3 steps not shown -- this turn produced them faster than they "
        "could be reported.", NULL, NULL, FALSE);
    clawt_daemon_note_step(fixture.daemon, step);
    clawt_turn_step_free(step);
    typing(&fixture, FALSE);

    part(&fixture, "Starting.");
    part(&fixture, "A stretch whose step was dropped.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_RUNNING);
    part(&fixture, "Hand-back: done.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_RUNNING);

    /* The last part waits out the window, then settles. */
    spin_while(&fixture, CLAWT_TASK_RUNNING);
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Hand-back: done.");
    g_assert_true(said(&fixture, "A stretch whose step was dropped."));

    fixture_teardown(&fixture);
}

/* ── Over the agent's real socket, in one burst ───────────────────── */

/* One frame of libreclaw's wire format, newline-terminated, onto @out. */
static void
frame(GString *out, const gchar *kind, JsonObject *payload)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    g_autofree gchar *line = NULL;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "v");
    json_builder_add_int_value(builder, 1);
    json_builder_set_member_name(builder, "kind");
    json_builder_add_string_value(builder, kind);
    json_builder_set_member_name(builder, "payload");
    json_builder_add_value(builder, json_node_init_object(
        json_node_alloc(), payload));
    json_builder_end_object(builder);

    root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);
    line = json_generator_to_data(generator, NULL);

    g_string_append(out, line);
    g_string_append_c(out, '\n');
    json_object_unref(payload);
}

static JsonObject *
in_room(Fixture *fixture)
{
    JsonObject *payload = json_object_new();

    json_object_set_string_member(payload, "room_id", fixture->room);

    return payload;
}

static void
burst_step(Fixture *fixture, GString *out, const gchar *kind,
           const gchar *text, const gchar *tool, const gchar *detail)
{
    JsonObject *payload = in_room(fixture);

    json_object_set_string_member(payload, "kind", kind);
    if (text != NULL)
        json_object_set_string_member(payload, "text", text);
    if (tool != NULL)
        json_object_set_string_member(payload, "tool", tool);
    if (detail != NULL)
        json_object_set_string_member(payload, "detail", detail);

    frame(out, "chat.step", payload);
}

static void
burst_typing(Fixture *fixture, GString *out, gboolean on)
{
    JsonObject *payload = in_room(fixture);

    json_object_set_string_member(payload, "sender", "worker");
    json_object_set_boolean_member(payload, "typing", on);
    frame(out, "chat.typing", payload);
}

static void
burst_part(Fixture *fixture, GString *out, const gchar *body)
{
    JsonObject *payload = in_room(fixture);

    json_object_set_string_member(payload, "body", body);
    json_object_set_string_member(payload, "thread_id",
                                  clawt_task_get_id(fixture->task));
    json_object_set_string_member(payload, "sender", "worker");
    frame(out, "chat.message_out", payload);
}

/*
 * The whole of a Grok turn, as libreclaw a22eaa1 writes it to the
 * agent's socket -- steps, typing off, one chat.message_out per part --
 * sent by a hand-driven client in ONE write, hello included, so all of
 * it is in the daemon's read buffer together.  The last part's own
 * stretch was streamed too (the case that is ambiguous on its own), and
 * the answer follows it in the same burst.
 *
 * The window is ten minutes, so a timer cannot be what settles this:
 * the order of the frames on the one stream is.  However the loop
 * schedules the reads, the task must close on the answer, at once, and
 * never on an earlier part.
 */
static void
test_a_burst_on_the_socket_settles_on_the_answer(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GSocketClient) socket_client = g_socket_client_new();
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GString) burst = g_string_new(NULL);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *token_path = NULL;
    JsonObject *hello;
    gint64 deadline;

    fixture_setup(&fixture, "  turn_reply_settle_ms: 600000\n");

    /* The agent's token, as the daemon would have written it. */
    state_dir = clawt_config_agent_state_dir(fixture.daemon->config,
                                             "worker");
    g_assert_cmpint(g_mkdir_with_parents(state_dir, 0700), ==, 0);
    token_path = g_build_filename(state_dir, "token", NULL);
    g_file_set_contents(token_path, "burst-token\n", -1, &error);
    g_assert_no_error(error);
    /*
     * The daemon checks its own copy, not the file (VENTURE #421):
     * after the start's render has landed, so it cannot replace this.
     */
    clawt_daemon_render_flush(fixture.daemon);
    clawt_daemon_note_agent_token(fixture.daemon, "worker", "burst-token");

    hello = json_object_new();
    json_object_set_string_member(hello, "agent_id", "worker");
    json_object_set_string_member(hello, "token", "burst-token");
    frame(burst, "control.hello", hello);

    burst_typing(&fixture, burst, TRUE);
    burst_step(&fixture, burst, "text",
               "I'll read both review reports, then fix them.", NULL, NULL);
    burst_step(&fixture, burst, "tool", NULL, "use_tool",
               "clawtilla__clawtilla_computer_exec");
    burst_typing(&fixture, burst, TRUE);    /* the 25 s refresh */
    burst_step(&fixture, burst, "text",
               "Committed b0068922. Running the gate.", NULL, NULL);
    burst_step(&fixture, burst, "tool", NULL, "use_tool",
               "clawtilla__clawtilla_computer_exec");
    burst_typing(&fixture, burst, FALSE);
    burst_part(&fixture, burst,
               "I'll read both review reports, then fix them.");
    burst_part(&fixture, burst, "Committed b0068922. Running the gate.");
    burst_part(&fixture, burst, "Hand-back: b0068922, gate clean.");

    address = g_unix_socket_address_new(fixture.daemon->link_socket);
    connection = g_socket_client_connect(socket_client,
                                         G_SOCKET_CONNECTABLE(address),
                                         NULL, &error);
    g_assert_no_error(error);
    g_output_stream_write_all(
        g_io_stream_get_output_stream(G_IO_STREAM(connection)),
        burst->str, burst->len, NULL, NULL, &error);
    g_assert_no_error(error);

    /*
     * Until the task finishes, from whatever state it is in: nothing of
     * the burst has been read yet, so it may not even be running.
     */
    deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    while (clawt_task_state_is_active(clawt_task_get_state(fixture.task)) &&
           g_get_monotonic_time() < deadline)
        g_main_context_iteration(fixture.context, FALSE);

    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Hand-back: b0068922, gate clean.");
    g_assert_true(said(&fixture,
                       "I'll read both review reports, then fix them."));
    g_assert_true(said(&fixture, "Committed b0068922. Running the gate."));
    g_assert_cmpuint(notices(&fixture), ==, 1);

    g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
    fixture_teardown(&fixture);
}

/* ── task_progress through use_tool ───────────────────────────────── */

/*
 * leopard's turn: commit, start the gate, set a wait and report progress
 * in one batch of use_tool calls, then a closing line.  The progress
 * note must hold the task open past the turn's end, as it does for a
 * Claude Code agent.  search_tool is a lookup, not work, and does not
 * release it either.
 *
 * Fails on da93e114: the use_tool steps after the note count as work,
 * release the hold, and the turn's first part completes the task.
 */
static void
test_progress_through_use_tool_holds_the_task(void)
{
    Fixture fixture = { 0 };
    const gchar *task_id;

    fixture_setup(&fixture, NULL);
    task_id = clawt_task_get_id(fixture.task);

    typing(&fixture, TRUE);
    prose(&fixture, "Committed b0068922; starting the gate.");
    grok_call(&fixture, "clawtilla__clawtilla_computer_exec");

    g_assert_true(clawt_task_manager_note_progress(fixture.daemon->tasks,
        task_id, "Committed b0068922. The gate is running."));
    grok_call(&fixture, "clawtilla__clawtilla_task_progress");
    grok_call(&fixture, "clawtilla__clawtilla_wait_until");
    grok_search(&fixture, "clawtilla_task_status");
    g_assert_true(clawt_task_get_holds_completion(fixture.task));

    typing(&fixture, FALSE);
    part(&fixture, "Committed b0068922; starting the gate.");
    part(&fixture, "The gate is running. This is not the hand-back.");

    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_RUNNING);
    g_assert_cmpstr(clawt_task_get_progress_note(fixture.task), ==,
                    "Committed b0068922. The gate is running.");
    g_assert_cmpuint(settle_notices(&fixture), ==, 0);

    fixture_teardown(&fixture);
}

/*
 * And real work after the note still releases it: a use_tool call of
 * clawtilla_computer_exec is the confined agent's shell.
 */
static void
test_work_through_use_tool_after_progress_releases(void)
{
    Fixture fixture = { 0 };

    fixture_setup(&fixture, NULL);

    typing(&fixture, TRUE);
    g_assert_true(clawt_task_manager_note_progress(fixture.daemon->tasks,
        clawt_task_get_id(fixture.task), "Halfway."));
    grok_call(&fixture, "clawtilla__clawtilla_task_progress");
    grok_call(&fixture, "clawtilla__clawtilla_computer_exec");
    g_assert_false(clawt_task_get_holds_completion(fixture.task));
    typing(&fixture, FALSE);
    part(&fixture, "Finished: the report.");

    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Finished: the report.");

    fixture_teardown(&fixture);
}

/* ── Amending an inferred result ──────────────────────────────────── */

static JsonNode *
call_tool(Fixture *fixture, const gchar *agent_id, const gchar *name,
          const gchar *arguments_json)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *request = NULL;
    g_autoptr(GError) error = NULL;

    request = g_strdup_printf(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
        name, arguments_json);
    g_assert_true(json_parser_load_from_data(parser, request, -1, &error));
    g_assert_no_error(error);

    return clawt_mcp_tools_call(clawt_daemon_get_mcp_tools(fixture->daemon),
                                agent_id, fixture->room,
                                json_parser_get_root(parser));
}

/* clawtilla_task_complete as the worker; the text, and whether it erred. */
static gchar *
complete_as_worker(Fixture *fixture, ClawtTask *task, const gchar *result,
                   gboolean *is_error)
{
    g_autofree gchar *args = g_strdup_printf(
        "{\"task_id\":\"%s\",\"result\":\"%s\"}", clawt_task_get_id(task),
        result);
    g_autoptr(JsonNode) response = call_tool(fixture, "worker",
                                             "clawtilla_task_complete", args);
    JsonObject *body = json_object_get_object_member(
        json_node_get_object(response), "result");
    JsonArray *content = json_object_get_array_member(body, "content");

    *is_error = json_object_get_boolean_member(body, "isError");

    return g_strdup(json_object_get_string_member(
        json_array_get_object_element(content, 0), "text"));
}

/*
 * The turn ended and its last words went to chief for review (VENTURE
 * #491); the assignee's report follows with clawtilla_task_complete.
 * It completes the task as an ordinary report -- the result replaced,
 * the "inferred" mark cleared -- and chief gets the settle notice.
 * Once: the report is explicit, and a second call is refused.
 */
static void
test_a_report_settles_an_inferred_review(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *text = NULL;
    g_autofree gchar *again = NULL;
    g_autofree gchar *notice = NULL;
    gboolean is_error = TRUE;

    fixture_setup(&fixture, NULL);

    typing(&fixture, TRUE);
    typing(&fixture, FALSE);
    part(&fixture, "Gate is running; report to follow.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_REVIEW);
    g_assert_true(clawt_task_get_result_inferred(fixture.task));
    g_assert_cmpuint(notices(&fixture), ==, 1);

    text = complete_as_worker(&fixture, fixture.task,
                              "Hand-back: gate clean.", &is_error);
    g_assert_false(is_error);
    g_assert_nonnull(strstr(text, "replaces"));
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Hand-back: gate clean.");
    g_assert_false(clawt_task_get_result_inferred(fixture.task));
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_COMPLETED);

    /* The delegator is told it is finished, with the report. */
    g_assert_cmpuint(notices(&fixture), ==, 2);
    {
        g_autoptr(GPtrArray) items = clawt_mailbox_list(
            clawt_agent_get_mailbox(fixture.chief), NULL);
        guint i;

        for (i = 0; i < items->len && notice == NULL; i++) {
            const gchar *body = clawt_mailbox_item_get_body(
                g_ptr_array_index(items, i));

            if (strstr(body, "is finished") != NULL)
                notice = g_strdup(body);
        }
    }
    g_assert_nonnull(notice);
    g_assert_nonnull(strstr(notice, "Hand-back: gate clean."));

    again = complete_as_worker(&fixture, fixture.task, "Another go.",
                               &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(again, "explicit report"));
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Hand-back: gate clean.");
    g_assert_cmpuint(notices(&fixture), ==, 2);

    fixture_teardown(&fixture);
}

/*
 * The amendment window survives for the inferences that still close a
 * task: work nobody here waits to judge, here a routine's run.  Outside
 * the window the inferred result stands and the refusal names it; the
 * same task moved back inside it is amended.  An explicitly completed
 * task is never amended.
 */
static void
test_amendment_is_refused_outside_the_window(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *late = NULL;
    g_autofree gchar *in_time = NULL;
    g_autofree gchar *explicit_first = NULL;
    g_autofree gchar *explicit_again = NULL;
    ClawtTask *other;
    gboolean is_error = FALSE;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;

    fixture_setup(&fixture, "  turn_reply_settle_ms: 50\n"
                            "  task_amend_minutes: 30\n");

    /* A routine's run instead of chief's delegation: nobody reviews it. */
    fixture.task = clawt_task_manager_create(fixture.daemon->tasks,
        "routine", "worker", "Check the backups", NULL, NULL);
    g_assert_nonnull(fixture.task);
    clawt_agent_deliver_turn(fixture.worker, fixture.room, 1, TRUE,
                             "routine", clawt_task_get_id(fixture.task));

    typing(&fixture, TRUE);
    typing(&fixture, FALSE);
    part(&fixture, "Looking into it.");
    g_assert_cmpint(clawt_task_get_state(fixture.task), ==,
                    CLAWT_TASK_COMPLETED);
    g_assert_true(clawt_task_get_result_inferred(fixture.task));
    g_assert_null(clawt_task_get_reviewer(fixture.task));

    clawt_task_set_finished_at(fixture.task, now - 31 * 60);
    late = complete_as_worker(&fixture, fixture.task, "The report.",
                              &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(late, "task_amend_minutes"));
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==,
                    "Looking into it.");

    clawt_task_set_finished_at(fixture.task, now - 29 * 60);
    in_time = complete_as_worker(&fixture, fixture.task, "The report.",
                                 &is_error);
    g_assert_false(is_error);
    g_assert_cmpstr(clawt_task_get_result(fixture.task), ==, "The report.");

    /* A task its assignee completed itself keeps its result. */
    other = clawt_task_manager_create(fixture.daemon->tasks, "chief",
                                      "worker", "Second job", NULL, NULL);
    g_assert_nonnull(other);
    explicit_first = complete_as_worker(&fixture, other, "Done properly.",
                                        &is_error);
    g_assert_false(is_error);
    explicit_again = complete_as_worker(&fixture, other, "Changed my mind.",
                                        &is_error);
    g_assert_true(is_error);
    g_assert_nonnull(strstr(explicit_again, "explicit report"));
    g_assert_cmpstr(clawt_task_get_result(other), ==, "Done properly.");

    fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/grok-turn/parts/last-part-is-the-result",
                    test_the_last_part_is_the_result);
    g_test_add_func("/grok-turn/parts/ends-on-a-tool-call",
                    test_a_turn_ending_on_a_tool_call_settles_after_the_wait);
    g_test_add_func("/grok-turn/parts/next-turn-settles-held",
                    test_the_next_turn_settles_a_held_part);
    g_test_add_func("/grok-turn/parts/unsplit-reply-settles-at-once",
                    test_an_unsplit_reply_settles_at_once);
    g_test_add_func("/grok-turn/parts/a-part-may-be-several-steps",
                    test_a_part_may_be_several_steps);
    g_test_add_func("/grok-turn/parts/dropped-steps-make-parts-wait",
                    test_dropped_steps_make_every_part_wait);
    g_test_add_func("/grok-turn/parts/socket-burst-settles-on-the-answer",
                    test_a_burst_on_the_socket_settles_on_the_answer);
    g_test_add_func("/grok-turn/progress/use-tool-holds",
                    test_progress_through_use_tool_holds_the_task);
    g_test_add_func("/grok-turn/progress/use-tool-work-releases",
                    test_work_through_use_tool_after_progress_releases);
    g_test_add_func("/grok-turn/amend/report-settles-an-inferred-review",
                    test_a_report_settles_an_inferred_review);
    g_test_add_func("/grok-turn/amend/outside-window-and-explicit",
                    test_amendment_is_refused_outside_the_window);

    return g_test_run();
}
