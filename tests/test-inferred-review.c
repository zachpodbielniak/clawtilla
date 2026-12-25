/*
 * test-inferred-review.c - A result inferred at a turn's end is reviewed
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #491, item 1.  A turn that ends without clawtilla_task_complete
 * used to complete its task with the turn's last words as the result;
 * the delegator read `completed` and the ticket closed over a progress
 * note.  Now the task goes to `review`, with the delegator as reviewer:
 *
 *   - an agent delegator is asked once (review-requested) and told the
 *     result was not written as a report;
 *   - the operator as delegator gets the inbox's review-<task> decision;
 *   - an accept completes the task, a send-back returns it to the
 *     assignee;
 *   - the assignee's own clawtilla_task_complete during that review
 *     settles it as an ordinary completion, and withdraws the decision;
 *   - a reviewer configured on the task still wins, and is asked again
 *     with the assignee's report;
 *   - a task in this review is not finished, so its parent's turn ending
 *     does not complete the parent.
 *
 * Every agent here is a real link on the daemon's agent socket, and
 * every turn is the frames libreclaw writes: the delegation arrives as
 * chat.message_in, the turn is chat.typing up and down, its words are
 * chat.message_out on the task's thread.  A test of turn-end behaviour
 * against an agent with no link tests the stopped-agent path instead.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

/* Every wait here gives up after this long rather than hanging. */
#define WAIT_SECONDS (10)

/* How long a frame that must not come is waited for. */
#define QUIET_SECONDS (2)

typedef struct {
	gchar             *id;
	GSocketConnection *connection;
	GDataInputStream  *input;
	gchar             *line;      /* the line the pending read returned */
	gboolean           reading;
	gboolean           closed;
} Link;

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
	guint         review_requests;
} Fixture;

static void
on_review_requested(ClawtTaskManager *manager, const gchar *task_id,
                    gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)manager;
	(void)task_id;
	fixture->review_requests++;
}

/*
 * chief is the chief of staff and may delegate to anybody; worker leads
 * team build, so it may hand work to helper; auditor is somebody else to
 * name as a reviewer.  Everything under a temporary directory.
 */
static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-inferred-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
		NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"orchestration:\n"
		"  turn_reply_settle_ms: 0\n"
		"  mailbox:\n    digest_seconds: 0\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"teams:\n  - id: build\n"
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"  - id: worker\n    team: build\n    team_role: lead\n"
		"  - id: helper\n    team: build\n"
		"  - id: auditor\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir);
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	/* Thread-default, so the link sockets' sources land on this loop. */
	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path,
		fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));
	clawt_daemon_render_flush(fixture->daemon);

	g_signal_connect(fixture->daemon->tasks, "review-requested",
		G_CALLBACK(on_review_requested), fixture);
}

static void
link_close(Link *link)
{
	if (link->connection != NULL)
		g_io_stream_close(G_IO_STREAM(link->connection), NULL, NULL);
	g_clear_object(&link->input);
	g_clear_object(&link->connection);
	g_clear_pointer(&link->line, g_free);
	g_clear_pointer(&link->id, g_free);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_signal_handlers_disconnect_by_func(fixture->daemon->tasks,
		on_review_requested, fixture);
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

/* ── Waiting without spinning ────────────────────────────────────── */

static gboolean
on_watchdog(gpointer user_data)
{
	gboolean *expired = user_data;

	*expired = TRUE;
	return G_SOURCE_REMOVE;
}

typedef gboolean (*Condition)(gpointer data);

/*
 * Iterates the loop, blocking, until @condition holds or the watchdog
 * fires.  Each iteration dispatches something -- a socket read, an
 * idle, the watchdog itself -- so this sleeps while nothing happens.
 */
static guint wait_seconds = WAIT_SECONDS;

static gboolean
wait_until(Fixture *fixture, Condition condition, gpointer data)
{
	gboolean expired = FALSE;
	GSource *watchdog = g_timeout_source_new_seconds(wait_seconds);

	g_source_set_callback(watchdog, on_watchdog, &expired, NULL);
	g_source_attach(watchdog, fixture->context);

	while (!condition(data) && !expired)
		g_main_context_iteration(fixture->context, TRUE);

	g_source_destroy(watchdog);
	g_source_unref(watchdog);

	return condition(data);
}

/* ── The agents' end of the link ─────────────────────────────────── */

static void
send_frame(Link *link, const gchar *kind, JsonObject *payload)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *framed = NULL;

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
	framed = g_strconcat(line, "\n", NULL);

	g_assert_true(g_output_stream_write_all(g_io_stream_get_output_stream(
		G_IO_STREAM(link->connection)), framed, strlen(framed), NULL,
		NULL, &error));
	g_assert_no_error(error);
	json_object_unref(payload);
}

typedef struct {
	Fixture     *fixture;
	const gchar *agent_id;
} LinkedWait;

static gboolean
is_linked(gpointer data)
{
	LinkedWait *wait = data;
	ClawtAgent *agent = clawt_agent_manager_get(
		wait->fixture->daemon->agents, wait->agent_id);

	return agent != NULL && clawt_agent_get_link(agent) != NULL;
}

/*
 * Dials the daemon's agent socket as @agent_id with a token the daemon
 * knows, and says hello, as libreclaw does; returns once the daemon has
 * the link.
 */
static void
link_open(Fixture *fixture, Link *link, const gchar *agent_id)
{
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = g_strdup_printf("%s-token", agent_id);
	LinkedWait wait = { fixture, agent_id };
	JsonObject *hello = json_object_new();

	/* After the start's render has landed, which would put the token on
	 * disk back over this one (VENTURE #421). */
	clawt_daemon_render_flush(fixture->daemon);
	clawt_daemon_note_agent_token(fixture->daemon, agent_id, token);

	address = g_unix_socket_address_new(fixture->daemon->link_socket);
	link->connection = g_socket_client_connect(client,
		G_SOCKET_CONNECTABLE(address), NULL, &error);
	g_assert_no_error(error);
	link->input = g_data_input_stream_new(g_io_stream_get_input_stream(
		G_IO_STREAM(link->connection)));
	link->id = g_strdup(agent_id);

	json_object_set_string_member(hello, "agent_id", agent_id);
	json_object_set_string_member(hello, "token", token);
	send_frame(link, "control.hello", hello);

	g_assert_true(wait_until(fixture, is_linked, &wait));
}

static void
on_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Link *link = user_data;
	g_autoptr(GError) error = NULL;

	link->reading = FALSE;
	link->line = g_data_input_stream_read_line_finish(
		G_DATA_INPUT_STREAM(source), result, NULL, &error);
	if (link->line == NULL)
		link->closed = TRUE;
}

static gboolean
has_line(gpointer data)
{
	Link *link = data;

	return link->line != NULL || link->closed;
}

/*
 * The next frame of @kind the daemon sends @link, or NULL when none
 * arrives in time.  Frames of other kinds are skipped.
 */
static JsonObject *
link_expect(Fixture *fixture, Link *link, const gchar *kind)
{
	for (;;) {
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *line = NULL;
		JsonObject *frame;

		if (!link->reading && link->line == NULL && !link->closed) {
			link->reading = TRUE;
			g_data_input_stream_read_line_async(link->input,
				G_PRIORITY_DEFAULT, NULL, on_line, link);
		}

		if (!wait_until(fixture, has_line, link) || link->line == NULL)
			return NULL;

		line = g_steal_pointer(&link->line);
		if (!json_parser_load_from_data(parser, line, -1, NULL))
			continue;

		frame = json_node_get_object(json_parser_get_root(parser));
		if (g_strcmp0(json_object_get_string_member_with_default(frame,
			"kind", NULL), kind) == 0)
			return json_object_ref(frame);
	}
}

/*
 * The next chat.message_in for @link whose body contains @needle; its
 * payload.  Waits through earlier deliveries.
 */
static JsonObject *
link_expect_message(Fixture *fixture, Link *link, const gchar *needle)
{
	for (;;) {
		g_autoptr(JsonObject) frame = link_expect(fixture, link,
			"chat.message_in");
		JsonObject *payload;

		if (frame == NULL)
			return NULL;

		payload = json_object_get_object_member(frame, "payload");
		if (strstr(json_object_get_string_member_with_default(payload,
			"body", ""), needle) != NULL)
			return json_object_ref(payload);
	}
}

/*
 * One turn of @link's in @room, as libreclaw writes it: typing up,
 * typing down, then the closing text on @task_id's thread -- and no
 * clawtilla_task_complete.
 */
static void
link_turn(Link *link, const gchar *room, const gchar *task_id,
          const gchar *closing)
{
	JsonObject *payload;

	payload = json_object_new();
	json_object_set_string_member(payload, "room_id", room);
	json_object_set_string_member(payload, "sender", link->id);
	json_object_set_boolean_member(payload, "typing", TRUE);
	send_frame(link, "chat.typing", payload);

	payload = json_object_new();
	json_object_set_string_member(payload, "room_id", room);
	json_object_set_string_member(payload, "sender", link->id);
	json_object_set_boolean_member(payload, "typing", FALSE);
	send_frame(link, "chat.typing", payload);

	payload = json_object_new();
	json_object_set_string_member(payload, "room_id", room);
	json_object_set_string_member(payload, "sender", link->id);
	json_object_set_string_member(payload, "body", closing);
	json_object_set_string_member(payload, "thread_id", task_id);
	send_frame(link, "chat.message_out", payload);
}

static void
link_typing(Link *link, const gchar *room, gboolean on)
{
	JsonObject *payload = json_object_new();

	json_object_set_string_member(payload, "room_id", room);
	json_object_set_string_member(payload, "sender", link->id);
	json_object_set_boolean_member(payload, "typing", on);
	send_frame(link, "chat.typing", payload);
}

/*
 * The turn a delivery starts on a real libreclaw, ending with nothing
 * said: typing up and down in the delivery's room.  The daemon hands an
 * agent its next queued item when that turn ends, so a reviewer that
 * never "ran" the turn its notice started would never hear more.
 */
static void
link_quiet_turn(Link *link, JsonObject *delivered)
{
	const gchar *room = json_object_get_string_member(delivered, "room_id");

	link_typing(link, room, TRUE);
	link_typing(link, room, FALSE);
}

/* ── Tools and requests ──────────────────────────────────────────── */

/* A clawtilla_* call as @agent_id in its turn in @room; the text. */
static gchar *
call_tool(Fixture *fixture, const gchar *agent_id, const gchar *room,
          const gchar *name, const gchar *arguments_json,
          gboolean *out_is_error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *request = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
		name, arguments_json);
	JsonObject *result;
	JsonArray *content;

	g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
	response = clawt_mcp_tools_call(clawt_daemon_get_mcp_tools(
		fixture->daemon), agent_id, room, json_parser_get_root(parser));
	result = json_object_get_object_member(json_node_get_object(response),
		"result");
	content = json_object_get_array_member(result, "content");

	if (out_is_error != NULL)
		*out_is_error = json_object_get_boolean_member(result, "isError");

	return g_strdup(json_object_get_string_member(
		json_array_get_object_element(content, 0), "text"));
}

/* call_tool() with arguments it takes and frees: a printf'd call. */
static gchar *
call_tool_owned(Fixture *fixture, const gchar *agent_id, const gchar *room,
                const gchar *name, gchar *arguments_json,
                gboolean *out_is_error)
{
	g_autofree gchar *owned = arguments_json;

	return call_tool(fixture, agent_id, room, name, owned, out_is_error);
}

typedef struct {
	ClawtTask      *task;
	ClawtTaskState  state;
} StateWait;

static gboolean
is_in_state(gpointer data)
{
	StateWait *wait = data;

	return clawt_task_get_state(wait->task) == wait->state;
}

static void
wait_for_state(Fixture *fixture, ClawtTask *task, ClawtTaskState state)
{
	StateWait wait = { task, state };

	wait_until(fixture, is_in_state, &wait);
	g_assert_cmpint(clawt_task_get_state(task), ==, state);
}

/*
 * The work @to was given, as it arrived on its link: the room it is in
 * and the task it is.  Returns the task.
 */
static ClawtTask *
receive_work(Fixture *fixture, Link *to, const gchar *needle, gchar **room)
{
	g_autoptr(JsonObject) in = link_expect_message(fixture, to, needle);
	const gchar *task_id;
	ClawtTask *task;

	g_assert_nonnull(in);
	task_id = json_object_get_string_member_with_default(in, "task_id",
		NULL);
	g_assert_nonnull(task_id);
	*room = g_strdup(json_object_get_string_member(in, "room_id"));
	task = clawt_task_manager_get(fixture->daemon->tasks, task_id);
	g_assert_nonnull(task);

	return task;
}

/* chief delegates @work to worker; worker's link receives it. */
static ClawtTask *
chief_delegates(Fixture *fixture, Link *worker, const gchar *work,
                const gchar *extra, gchar **room)
{
	g_autofree gchar *args = g_strdup_printf(
		"{\"agent_id\":\"worker\",\"task\":\"%s\"%s}", work,
		extra != NULL ? extra : "");
	gboolean is_error = TRUE;
	g_autofree gchar *said = call_tool(fixture, "chief", NULL,
		"clawtilla_delegate", args, &is_error);

	g_assert_false(is_error);
	(void)said;

	return receive_work(fixture, worker, work, room);
}

/* The operator delegates @work to worker, as `clawtilla task create`. */
static ClawtTask *
operator_delegates(Fixture *fixture, Link *worker, const gchar *work,
                   gchar **room)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new("task.create", "t1");
	g_autoptr(JsonNode) reply = NULL;
	JsonObject *payload = json_object_new();

	json_object_set_string_member(payload, "prompt", work);
	json_object_set_string_member(payload, "agent", "worker");
	clawt_ipc_frame_set_payload(frame, json_node_init_object(
		json_node_alloc(), payload));
	json_object_unref(payload);
	reply = clawt_daemon_handle_request(fixture->daemon, frame);
	g_assert_false(clawt_ipc_frame_is_error(reply));

	return receive_work(fixture, worker, work, room);
}

static gchar *
review_decision_id(ClawtTask *task)
{
	return g_strconcat("review-", clawt_task_get_id(task), NULL);
}

static gboolean
decision_is_open(Fixture *fixture, ClawtTask *task)
{
	g_autofree gchar *id = review_decision_id(task);
	g_autoptr(ClawtDecision) decision = clawt_decision_store_get(
		clawt_daemon_get_decisions(fixture->daemon), id);

	return decision != NULL &&
	       clawt_decision_get_state(decision) == CLAWT_DECISION_OPEN;
}

/* ── The tests ───────────────────────────────────────────────────── */

/*
 * An agent delegated it: the turn's end puts the task in review with
 * that agent as reviewer -- asked once, told the result was not a
 * report -- and nobody is told it is finished.  Its accept completes it.
 */
static void
test_agent_delegator_reviews(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	g_autoptr(JsonObject) notice = NULL;
	ClawtTask *task;
	gboolean is_error = TRUE;

	fixture_setup(&fixture);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");

	task = chief_delegates(&fixture, &worker, "Survey the mounts", NULL,
		&room);
	link_turn(&worker, room, clawt_task_get_id(task),
		"Started on the mounts; more to come.");
	wait_for_state(&fixture, task, CLAWT_TASK_REVIEW);

	g_assert_cmpstr(clawt_task_get_reviewer(task), ==, "chief");
	g_assert_true(clawt_task_get_review_inferred(task));
	g_assert_true(clawt_task_get_result_inferred(task));
	g_assert_cmpstr(clawt_task_get_result(task), ==,
		"Started on the mounts; more to come.");
	g_assert_cmpuint(fixture.review_requests, ==, 1);
	g_assert_false(clawt_task_state_is_finished(clawt_task_get_state(task)));

	/* The chief is asked, over its link, and told what kind of result. */
	notice = link_expect_message(&fixture, &chief, "waiting for your review");
	g_assert_nonnull(notice);
	g_assert_nonnull(strstr(json_object_get_string_member(notice, "body"),
		"not written as a report"));
	link_quiet_turn(&chief, notice);

	/*
	 * The review notice quotes the last words, and they are not the
	 * answer yet: the raw reply is recorded in the room, not handed to
	 * the chief as if it were one.
	 */
	{
		g_autoptr(JsonObject) raw = NULL;

		wait_seconds = QUIET_SECONDS;
		raw = link_expect_message(&fixture, &chief,
			"Started on the mounts; more to come.");
		wait_seconds = WAIT_SECONDS;
		g_assert_null(raw);
	}

	/* Its accept completes the task, and does not ask again. */
	said = call_tool_owned(&fixture, "chief", NULL, "clawtilla_task_review",
		g_strdup_printf("{\"task_id\":\"%s\",\"accept\":true}",
			clawt_task_get_id(task)), &is_error);
	g_assert_false(is_error);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_COMPLETED);
	g_assert_cmpuint(fixture.review_requests, ==, 1);

	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * The operator delegated it: the review is the inbox's review-<task>
 * decision, and answering it `accept` completes the task.
 */
static void
test_operator_delegator_gets_a_decision(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *id = NULL;
	g_autoptr(ClawtDecision) answered = NULL;
	ClawtTask *task;

	fixture_setup(&fixture);
	link_open(&fixture, &worker, "worker");

	task = operator_delegates(&fixture, &worker, "Tidy the backups", &room);
	link_turn(&worker, room, clawt_task_get_id(task),
		"Looking at the backups now.");
	wait_for_state(&fixture, task, CLAWT_TASK_REVIEW);

	g_assert_cmpstr(clawt_task_get_reviewer(task), ==, "user");
	g_assert_cmpuint(fixture.review_requests, ==, 1);
	g_assert_true(decision_is_open(&fixture, task));

	id = review_decision_id(task);
	answered = clawt_decision_store_answer(
		clawt_daemon_get_decisions(fixture.daemon), id, "accept", NULL);
	g_assert_nonnull(answered);
	g_assert_true(clawt_daemon_review_settle(fixture.daemon, answered,
		"answered"));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_COMPLETED);

	link_close(&worker);
	fixture_teardown(&fixture);
}

/* Sent back: the task is the assignee's again, with the notes. */
static void
test_send_back_returns_it(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	g_autoptr(JsonObject) notes = NULL;
	ClawtTask *task;
	gboolean is_error = TRUE;

	fixture_setup(&fixture);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");

	task = chief_delegates(&fixture, &worker, "Check the certificates",
		NULL, &room);
	link_turn(&worker, room, clawt_task_get_id(task), "On it.");
	wait_for_state(&fixture, task, CLAWT_TASK_REVIEW);

	said = call_tool_owned(&fixture, "chief", NULL, "clawtilla_task_review",
		g_strdup_printf("{\"task_id\":\"%s\",\"accept\":false,"
			"\"notes\":\"List every certificate and its expiry.\"}",
			clawt_task_get_id(task)), &is_error);
	g_assert_false(is_error);

	g_assert_true(clawt_task_state_is_active(clawt_task_get_state(task)));
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "worker");
	/* Judged and sent back: the next result is a new one. */
	g_assert_false(clawt_task_get_result_inferred(task));
	notes = link_expect_message(&fixture, &worker,
		"List every certificate and its expiry.");
	g_assert_nonnull(notes);

	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * The assignee says it is done while its inferred result waits: an
 * ordinary completion, the report as the result, no review -- and the
 * delegator gets the settle notice.  For the operator, the open inbox
 * decision is withdrawn.
 */
static void
test_assignee_report_completes_it(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *op_room = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *op_said = NULL;
	g_autoptr(JsonObject) settled = NULL;
	g_autoptr(JsonObject) asked = NULL;
	ClawtTask *task;
	ClawtTask *op_task;
	gboolean is_error = TRUE;

	fixture_setup(&fixture);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");

	task = chief_delegates(&fixture, &worker, "Rotate the keys", NULL,
		&room);
	link_turn(&worker, room, clawt_task_get_id(task), "Rotating now.");
	wait_for_state(&fixture, task, CLAWT_TASK_REVIEW);
	asked = link_expect_message(&fixture, &chief, "waiting for your review");
	g_assert_nonnull(asked);
	link_quiet_turn(&chief, asked);

	said = call_tool_owned(&fixture, "worker", room, "clawtilla_task_complete",
		g_strdup_printf("{\"task_id\":\"%s\",\"result\":"
			"\"All four keys rotated.\"}", clawt_task_get_id(task)),
		&is_error);
	g_assert_false(is_error);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_COMPLETED);
	g_assert_cmpstr(clawt_task_get_result(task), ==,
		"All four keys rotated.");
	g_assert_false(clawt_task_get_result_inferred(task));
	g_assert_null(clawt_task_get_reviewer(task));
	g_assert_cmpuint(fixture.review_requests, ==, 1);

	settled = link_expect_message(&fixture, &chief, "All four keys rotated.");
	g_assert_nonnull(settled);
	g_assert_nonnull(strstr(json_object_get_string_member(settled, "body"),
		"reported it done itself"));

	/* The operator's decision goes with the review it asked about. */
	op_task = operator_delegates(&fixture, &worker, "Prune the logs",
		&op_room);
	link_turn(&worker, op_room, clawt_task_get_id(op_task), "Pruning.");
	wait_for_state(&fixture, op_task, CLAWT_TASK_REVIEW);
	g_assert_true(decision_is_open(&fixture, op_task));

	op_said = call_tool_owned(&fixture, "worker", op_room,
		"clawtilla_task_complete",
		g_strdup_printf("{\"task_id\":\"%s\",\"result\":\"Logs pruned.\"}",
			clawt_task_get_id(op_task)), &is_error);
	g_assert_false(is_error);
	g_assert_cmpint(clawt_task_get_state(op_task), ==,
		CLAWT_TASK_COMPLETED);
	g_assert_false(decision_is_open(&fixture, op_task));

	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A reviewer named for the task wins over the delegator.  The
 * assignee's report then replaces the inferred result and the reviewer
 * is asked again -- an ordinary completion of a reviewed task.
 */
static void
test_configured_reviewer_wins(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link auditor = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	ClawtTask *task;
	gboolean is_error = TRUE;

	fixture_setup(&fixture);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &auditor, "auditor");

	task = chief_delegates(&fixture, &worker, "Audit the firewall",
		",\"review\":\"auditor\"", &room);
	g_assert_cmpstr(clawt_task_get_reviewer(task), ==, "auditor");

	link_turn(&worker, room, clawt_task_get_id(task), "Reading rules.");
	wait_for_state(&fixture, task, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_reviewer(task), ==, "auditor");
	g_assert_false(clawt_task_get_review_inferred(task));
	g_assert_true(clawt_task_get_result_inferred(task));
	g_assert_cmpuint(fixture.review_requests, ==, 1);

	said = call_tool_owned(&fixture, "worker", room, "clawtilla_task_complete",
		g_strdup_printf("{\"task_id\":\"%s\",\"result\":"
			"\"Three rules too broad.\"}", clawt_task_get_id(task)),
		&is_error);
	g_assert_false(is_error);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_reviewer(task), ==, "auditor");
	g_assert_cmpstr(clawt_task_get_result(task), ==,
		"Three rules too broad.");
	g_assert_false(clawt_task_get_result_inferred(task));
	g_assert_cmpuint(fixture.review_requests, ==, 2);

	link_close(&auditor);
	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A child in this review is not finished: the parent's own turn ending
 * does not complete the parent over it.
 */
static void
test_parent_waits_for_a_child_in_review(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *child_room = NULL;
	g_autofree gchar *said = NULL;
	ClawtTask *parent;
	ClawtTask *child;
	gboolean is_error = TRUE;

	fixture_setup(&fixture);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	parent = chief_delegates(&fixture, &worker, "Ship the release", NULL,
		&room);

	/* worker's turn on the parent hands part of it to helper. */
	link_typing(&worker, room, TRUE);
	wait_for_state(&fixture, parent, CLAWT_TASK_RUNNING);
	said = call_tool(&fixture, "worker", room, "clawtilla_delegate",
		"{\"agent_id\":\"helper\",\"task\":\"Write the release notes\"}",
		&is_error);
	g_assert_false(is_error);
	child = receive_work(&fixture, &helper, "Write the release notes",
		&child_room);
	g_assert_cmpstr(clawt_task_get_parent_id(child), ==,
		clawt_task_get_id(parent));

	/* helper's turn ends on an inference: the child is in review. */
	link_turn(&helper, child_room, clawt_task_get_id(child),
		"Drafting the notes.");
	wait_for_state(&fixture, child, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_reviewer(child), ==, "worker");

	/* worker's turn ends: the parent is held, not completed. */
	{
		JsonObject *payload;

		link_typing(&worker, room, FALSE);
		payload = json_object_new();
		json_object_set_string_member(payload, "room_id", room);
		json_object_set_string_member(payload, "sender", "worker");
		json_object_set_string_member(payload, "body",
			"Notes are with helper.");
		json_object_set_string_member(payload, "thread_id",
			clawt_task_get_id(parent));
		send_frame(&worker, "chat.message_out", payload);
	}

	/* The reply has been taken once the room holds it. */
	{
		g_autoptr(JsonObject) relayed = link_expect_message(&fixture,
			&chief, "Notes are with helper.");

		(void)relayed;
	}
	g_assert_true(clawt_task_state_is_active(clawt_task_get_state(parent)));
	g_assert_null(clawt_task_get_result(parent));
	g_assert_cmpstr(clawt_task_get_progress_note(parent), ==,
		"Notes are with helper.");

	link_close(&helper);
	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/inferred-review/agent-delegator-reviews",
		test_agent_delegator_reviews);
	g_test_add_func("/inferred-review/operator-delegator-gets-a-decision",
		test_operator_delegator_gets_a_decision);
	g_test_add_func("/inferred-review/send-back-returns-it",
		test_send_back_returns_it);
	g_test_add_func("/inferred-review/assignee-report-completes-it",
		test_assignee_report_completes_it);
	g_test_add_func("/inferred-review/configured-reviewer-wins",
		test_configured_reviewer_wins);
	g_test_add_func("/inferred-review/parent-waits-for-a-child-in-review",
		test_parent_waits_for_a_child_in_review);

	return g_test_run();
}
