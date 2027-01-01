/*
 * test-task-room.c - A task's own room goes where the task goes
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #1023, #1024.  A task delegated with `thread: new` has a room
 * of its own, and handing the task on left that room to the agent that
 * gave it away: the delegator's corrections and every retry went there.
 * Covered here:
 *
 *   - a handoff makes the room the delegator's and the new owner's, live
 *     and held, and back with its delegator the task has none;
 *   - the giver's closing words still reach the delegator;
 *   - a held task handed on past the hop limit stays where it was;
 *   - more tasks released at once than the rate limit allows all go out;
 *   - what waited for the giver as work on the task does not reach it, and
 *     what was said about the work reaches the new owner;
 *   - an answer to what a task's assignee asked is the answer, whichever
 *     task the tool took the message to be about;
 *   - what is said about a task while its assignee's turn is on another one
 *     reaches the next turn together, or that turn is told what else waits;
 *   - and when the task ends before that turn, whoever said it is told.
 *
 * Every agent is a real link on the daemon's agent socket, writing the
 * frames libreclaw writes.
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
} Fixture;

/*
 * chief is the chief of staff and may delegate to anybody; worker leads
 * team build, so it may hand work to helper.  @orchestration is more of
 * that section, indented.  Everything under a temporary directory.
 */
static void
fixture_setup(Fixture *fixture, const gchar *orchestration)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-taskroom-XXXXXX", NULL);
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
		"%s"
		"  mailbox:\n    digest_seconds: 0\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"teams:\n  - id: build\n"
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"  - id: worker\n    team: build\n    team_role: lead\n"
		"  - id: helper\n    team: build\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir,
		orchestration != NULL ? orchestration : "", fixture->dir,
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

static void
link_typing(Link *link, const gchar *room, gboolean on)
{
	JsonObject *payload = json_object_new();

	json_object_set_string_member(payload, "room_id", room);
	json_object_set_string_member(payload, "sender", link->id);
	json_object_set_boolean_member(payload, "typing", on);
	send_frame(link, "chat.typing", payload);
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

/* ── Turns that end, and what was said about them ────────────────── */

/* A chat.typing FALSE, with `ended` as @ended when it is not NULL. */
static void
link_end(Link *link, const gchar *room, const gchar *ended)
{
	JsonObject *payload = json_object_new();

	json_object_set_string_member(payload, "room_id", room);
	json_object_set_string_member(payload, "sender", link->id);
	json_object_set_boolean_member(payload, "typing", FALSE);
	if (ended != NULL)
		json_object_set_string_member(payload, "ended", ended);
	send_frame(link, "chat.typing", payload);
}

static void
link_says(Link *link, const gchar *room, const gchar *body)
{
	JsonObject *payload = json_object_new();

	json_object_set_string_member(payload, "room_id", room);
	json_object_set_string_member(payload, "sender", link->id);
	json_object_set_string_member(payload, "body", body);
	send_frame(link, "chat.message_out", payload);
}

/* link_says(), on the thread of @task as libreclaw answers a task. */
static void
link_closes(Link *link, const gchar *room, ClawtTask *task, const gchar *body)
{
	JsonObject *payload = json_object_new();

	json_object_set_string_member(payload, "room_id", room);
	json_object_set_string_member(payload, "sender", link->id);
	json_object_set_string_member(payload, "body", body);
	json_object_set_string_member(payload, "thread_id",
		clawt_task_get_id(task));
	send_frame(link, "chat.message_out", payload);
}

static const gchar *
room_of(Fixture *fixture, const gchar *a, const gchar *b)
{
	return clawt_room_get_id(clawt_room_manager_get_direct(
		fixture->daemon->rooms, a, b));
}

/* How many messages of @sender's in @room_id contain @needle. */
static guint
count_said(Fixture *fixture, const gchar *room_id, const gchar *sender,
           const gchar *needle)
{
	ClawtRoom *room = clawt_room_manager_get(fixture->daemon->rooms,
		room_id);
	g_autoptr(GPtrArray) history = NULL;
	guint found = 0;
	guint i;

	g_assert_nonnull(room);
	history = clawt_room_get_history(room, 0);

	for (i = 0; i < history->len; i++) {
		ClawtMessage *message = g_ptr_array_index(history, i);

		found += g_strcmp0(clawt_message_get_sender_id(message),
			sender) == 0 &&
			strstr(clawt_message_get_body(message), needle) != NULL;
	}

	return found;
}

/* Everything @id has been handed whose text contains @needle. */
static GPtrArray *
handed_to(Fixture *fixture, const gchar *id, const gchar *needle)
{
	ClawtMailboxFilter all_items = { -1, 0, TRUE };
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents, id);
	GPtrArray *items = clawt_mailbox_list(clawt_agent_get_mailbox(agent),
		&all_items);
	guint i = 0;

	while (i < items->len) {
		if (strstr(clawt_mailbox_item_get_body(
			g_ptr_array_index(items, i)), needle) == NULL)
			g_ptr_array_remove_index(items, i);
		else
			i++;
	}

	return items;
}

typedef struct {
	Fixture     *fixture;
	const gchar *room;
	const gchar *sender;
	const gchar *text;
} SaidWait;

static gboolean
is_said(gpointer data)
{
	SaidWait *wait = data;

	return count_said(wait->fixture, wait->room, wait->sender,
		wait->text) > 0;
}

static void
wait_for_said(Fixture *fixture, const gchar *room, const gchar *sender,
              const gchar *text)
{
	SaidWait wait = { fixture, room, sender, text };

	g_assert_true(wait_until(fixture, is_said, &wait));
}

/*
 * Everything @link has written is dealt with.  Frames on one link are
 * handled in order, so once a turn sent now has its answer in @link's
 * operator chat, whatever the earlier frames were going to cause has
 * been caused -- which is how "nothing was said" is tested without a
 * clock.
 */
static void
link_flush(Fixture *fixture, Link *link)
{
	static guint serial = 0;
	const gchar *chat = room_of(fixture, link->id, "user");
	g_autofree gchar *marker = g_strdup_printf("marker %u.", ++serial);

	link_typing(link, chat, TRUE);
	link_end(link, chat, NULL);
	link_says(link, chat, marker);
	wait_for_said(fixture, chat, link->id, marker);
}


/* ── Handing a task on ───────────────────────────────────────────── */

typedef struct {
	Fixture     *fixture;
	const gchar *agent_id;
	const gchar *room;
	gboolean     typing;
} TypingWait;

static gboolean
is_typing_as(gpointer data)
{
	TypingWait *wait = data;

	return clawt_agent_is_typing_in(clawt_agent_manager_get(
		wait->fixture->daemon->agents, wait->agent_id),
		wait->room) == wait->typing;
}

/* @link's turn in @room begins, or ends, and the daemon knows. */
static void
turn(Fixture *fixture, Link *link, const gchar *room, gboolean on)
{
	TypingWait wait = { fixture, link->id, room, on };

	link_typing(link, room, on);
	g_assert_true(wait_until(fixture, is_typing_as, &wait));
}

static gchar *
tool_ok(Fixture *fixture, const gchar *agent_id, const gchar *room,
        const gchar *name, gchar *arguments_json)
{
	g_autofree gchar *owned = arguments_json;
	gboolean is_error = TRUE;
	gchar *said = call_tool(fixture, agent_id, room, name, owned, &is_error);

	if (is_error)
		g_test_message("%s: %s", name, said);
	g_assert_false(is_error);

	return said;
}

static void
hand_on(Fixture *fixture, const gchar *agent_id, const gchar *room,
        ClawtTask *task, const gchar *to)
{
	g_autofree gchar *said = tool_ok(fixture, agent_id, room,
		"clawtilla_handoff", g_strdup_printf(
			"{\"task_id\":\"%s\",\"agent_id\":\"%s\","
			"\"reason\":\"It is in your files.\"}",
			clawt_task_get_id(task), to));

	g_assert_nonnull(said);
}

static void
assert_members(Fixture *fixture, const gchar *room_id, const gchar *one,
               const gchar *other)
{
	ClawtRoom *room = clawt_room_manager_get(fixture->daemon->rooms, room_id);

	g_assert_nonnull(room);
	g_assert_cmpuint(clawt_room_get_members(room)->len, ==, 2);
	g_assert_true(clawt_room_has_member(room, one));
	g_assert_true(clawt_room_has_member(room, other));
}

static void
assert_nothing_handed(Fixture *fixture, const gchar *id, const gchar *needle)
{
	g_autoptr(GPtrArray) items = handed_to(fixture, id, needle);

	g_assert_cmpuint(items->len, ==, 0);
}

/* @link is handed @needle in @room; the sender it is from is @sender. */
static void
assert_heard(Fixture *fixture, Link *link, const gchar *needle,
             const gchar *room, const gchar *sender)
{
	g_autoptr(JsonObject) in = link_expect_message(fixture, link, needle);

	g_assert_nonnull(in);
	g_assert_cmpstr(json_object_get_string_member(in, "room_id"), ==, room);
	g_assert_cmpstr(json_object_get_string_member(in, "sender"), ==, sender);
}

/*
 * The whole life of a task handed on in a room of its own: the new owner
 * hears of it there from its delegator, so does the delegator's
 * correction, the giver hears nothing more, and the giver's closing line
 * is the delegator's to read.
 */
static void
test_the_room_goes_with_the_task(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	task = chief_delegates(&fixture, &worker, "Build the parser.",
		",\"thread\":\"new\"", &room);
	g_assert_cmpstr(clawt_task_get_thread_room(task), ==, room);

	turn(&fixture, &worker, room, TRUE);
	hand_on(&fixture, "worker", room, task, "helper");
	turn(&fixture, &worker, room, FALSE);

	assert_heard(&fixture, &helper, "It is in your files.", room, "chief");
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "helper");
	assert_members(&fixture, room, "chief", "helper");

	/* libreclaw posts the closing line after the turn has settled. */
	link_closes(&worker, room, task, "Handed the parser on.");
	wait_for_said(&fixture, room_of(&fixture, "chief", "worker"), "worker",
		"Handed the parser on.");

	/* The delegator's correction, in the task's own session, between
	 * two turns of the new owner's. */
	turn(&fixture, &helper, room, TRUE);
	turn(&fixture, &helper, room, FALSE);
	said = tool_ok(&fixture, "chief", NULL, "clawtilla_message_agent",
		g_strdup("{\"agent_id\":\"helper\","
		         "\"body\":\"Mind the tabs.\"}"));
	assert_heard(&fixture, &helper, "Mind the tabs.", room, "chief");
	link_flush(&fixture, &worker);
	assert_nothing_handed(&fixture, "worker", "Mind the tabs.");

	/* A turn that just ends is the new owner's result, for review. */
	turn(&fixture, &helper, room, TRUE);
	turn(&fixture, &helper, room, FALSE);
	link_closes(&helper, room, task, "The parser is built.");
	wait_for_state(&fixture, task, CLAWT_TASK_REVIEW);

	link_close(&chief);
	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/*
 * The delegator moves a task whose assignee is in the middle of a turn:
 * that turn still ends, and what it calls until then is still judged.
 */
static void
test_a_turn_running_when_it_moved_still_ends(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	const gchar *chat;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	task = chief_delegates(&fixture, &worker, "Build the lexer.",
		",\"thread\":\"new\"", &room);
	turn(&fixture, &worker, room, TRUE);

	chat = room_of(&fixture, "chief", "user");
	turn(&fixture, &chief, chat, TRUE);
	hand_on(&fixture, "chief", chat, task, "helper");
	turn(&fixture, &chief, chat, FALSE);
	assert_heard(&fixture, &helper, "It is in your files.", room, "chief");
	assert_members(&fixture, room, "chief", "helper");

	g_assert_true(clawt_daemon_agent_may_type_in_room(fixture.daemon,
		"worker", room));
	turn(&fixture, &worker, room, FALSE);
	g_assert_false(clawt_daemon_agent_may_type_in_room(fixture.daemon,
		"worker", room));

	link_close(&chief);
	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/*
 * The notice goes out as the delegator's.  While the delegator is over its
 * rate the handoff waits, and one the room refuses leaves the task and its
 * room with whoever had them.
 */
static void
test_a_notice_that_cannot_go_out_moves_nothing(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *second = NULL;
	g_autoptr(ClawtHandoff) deep = NULL;
	g_autoptr(ClawtHandoff) settled = NULL;
	ClawtTask *task;
	ClawtTask *stopped;

	fixture_setup(&fixture, "  rate_limit_per_minute: 1\n");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	/* Its one message this minute. */
	task = chief_delegates(&fixture, &worker, "Build the parser.",
		",\"thread\":\"new\"", &room);
	turn(&fixture, &worker, room, TRUE);
	hand_on(&fixture, "worker", room, task, "helper");
	turn(&fixture, &worker, room, FALSE);
	link_flush(&fixture, &worker);

	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "worker");
	assert_members(&fixture, room, "chief", "worker");
	assert_nothing_handed(&fixture, "helper", "It is in your files.");
	g_assert_nonnull(fixture.daemon->rate_held);

	/* A minute later. */
	clawt_loop_guard_reset(fixture.daemon->guard);
	clawt_daemon_handoff_pump(fixture.daemon);
	assert_heard(&fixture, &helper, "It is in your files.", room, "chief");
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "helper");
	assert_members(&fixture, room, "chief", "helper");

	/* One busy with what it was just given would be waited for. */
	turn(&fixture, &helper, room, TRUE);
	turn(&fixture, &helper, room, FALSE);
	clawt_loop_guard_reset(fixture.daemon->guard);
	stopped = chief_delegates(&fixture, &worker, "Build the printer.",
		",\"thread\":\"new\"", &second);
	clawt_loop_guard_reset(fixture.daemon->guard);
	turn(&fixture, &worker, second, TRUE);
	deep = clawt_handoff_new(clawt_task_get_id(stopped), "worker", "helper",
		"Yours.");
	clawt_handoff_set_depth(deep, 99);
	g_assert_true(clawt_handoff_store_queue(fixture.daemon->handoffs, deep,
		NULL));
	turn(&fixture, &worker, second, FALSE);
	clawt_daemon_handoff_pump(fixture.daemon);
	settled = clawt_handoff_store_get(fixture.daemon->handoffs,
		clawt_handoff_get_id(deep));
	g_assert_cmpint(clawt_handoff_get_state(settled), ==,
		CLAWT_HANDOFF_FAILED);
	g_assert_cmpstr(clawt_task_get_assignee(stopped), ==, "worker");
	assert_members(&fixture, second, "chief", "worker");

	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/* Held for another task, handed on, then released: the same room. */
static void
test_a_held_task_takes_its_room_along(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *held_room = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *done = NULL;
	g_autoptr(GPtrArray) live = NULL;
	const gchar *chat;
	ClawtTask *first;
	ClawtTask *held = NULL;
	guint i;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	first = chief_delegates(&fixture, &worker, "Write the grammar.", NULL,
		&room);
	said = tool_ok(&fixture, "chief", NULL, "clawtilla_delegate",
		g_strdup_printf("{\"agent_id\":\"worker\","
		                "\"task\":\"Test the grammar.\","
		                "\"thread\":\"new\",\"after\":[\"%s\"]}",
		                clawt_task_get_id(first)));
	live = clawt_task_manager_list(fixture.daemon->tasks, NULL, FALSE);
	for (i = 0; i < live->len; i++)
		if (g_ptr_array_index(live, i) != first)
			held = g_ptr_array_index(live, i);
	g_assert_nonnull(held);
	g_assert_cmpint(clawt_task_get_state(held), ==, CLAWT_TASK_BLOCKED);
	held_room = g_strdup(clawt_task_get_thread_room(held));
	g_assert_nonnull(held_room);

	chat = room_of(&fixture, "chief", "user");
	turn(&fixture, &chief, chat, TRUE);
	hand_on(&fixture, "chief", chat, held, "helper");
	turn(&fixture, &chief, chat, FALSE);
	g_assert_cmpstr(clawt_task_get_assignee(held), ==, "helper");
	g_assert_cmpint(clawt_task_get_state(held), ==, CLAWT_TASK_BLOCKED);
	assert_members(&fixture, held_room, "chief", "helper");
	assert_nothing_handed(&fixture, "helper", "Test the grammar.");

	turn(&fixture, &worker, room, TRUE);
	done = tool_ok(&fixture, "worker", room, "clawtilla_task_complete",
		g_strdup_printf("{\"task_id\":\"%s\",\"result\":\"Written.\"}",
		                clawt_task_get_id(first)));
	turn(&fixture, &worker, room, FALSE);
	assert_heard(&fixture, &helper, "Test the grammar.", held_room, "chief");
	link_flush(&fixture, &worker);
	assert_nothing_handed(&fixture, "worker", "Test the grammar.");

	link_close(&chief);
	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/* Its delegator is the room's other half, so there is no room of two. */
static void
test_back_with_its_delegator_it_has_no_room(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	g_autoptr(ClawtHandoff) handoff = NULL;
	g_autoptr(GError) error = NULL;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	said = tool_ok(&fixture, "worker", NULL, "clawtilla_delegate",
		g_strdup("{\"agent_id\":\"helper\",\"task\":\"Read the spec.\","
		         "\"thread\":\"new\"}"));
	task = receive_work(&fixture, &helper, "Read the spec.", &room);
	g_assert_cmpstr(clawt_task_get_thread_room(task), ==, room);

	/* From chief, since an agent does not assign to its own lead. */
	handoff = clawt_handoff_new(clawt_task_get_id(task), "chief", "worker",
		"It needs your keys.");
	g_assert_true(clawt_handoff_store_queue(fixture.daemon->handoffs, handoff,
		&error));
	g_assert_no_error(error);
	clawt_daemon_handoff_pump(fixture.daemon);

	assert_heard(&fixture, &worker, "It needs your keys.",
		room_of(&fixture, "chief", "worker"), "chief");
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "worker");
	g_assert_null(clawt_task_get_thread_room(task));

	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/* A handoff that would be refused at release is refused before it moves. */
static void
test_a_held_task_too_deep_stays_put(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *args = NULL;
	g_autofree gchar *chat = NULL;
	g_autoptr(ClawtHandoff) handoff = NULL;
	g_autoptr(ClawtHandoff) settled = NULL;
	g_autoptr(GPtrArray) live = NULL;
	g_autoptr(GError) error = NULL;
	ClawtAgent *agent;
	ClawtTask *first;
	ClawtTask *held = NULL;
	gboolean is_error = FALSE;
	guint i;

	fixture_setup(&fixture, "  max_hops: 3\n");
	link_open(&fixture, &worker, "worker");
	first = chief_delegates(&fixture, &worker, "Write the grammar.", NULL,
		&room);
	said = tool_ok(&fixture, "chief", NULL, "clawtilla_delegate",
		g_strdup_printf("{\"agent_id\":\"worker\","
		                "\"task\":\"Test the grammar.\","
		                "\"after\":[\"%s\"]}", clawt_task_get_id(first)));
	live = clawt_task_manager_list(fixture.daemon->tasks, NULL, FALSE);
	for (i = 0; i < live->len; i++)
		if (g_ptr_array_index(live, i) != first)
			held = g_ptr_array_index(live, i);
	g_assert_nonnull(held);

	/* A turn two hands from whoever asked: what it sends is the third. */
	agent = clawt_agent_manager_get(fixture.daemon->agents, "worker");
	chat = g_strdup(room_of(&fixture, "worker", "user"));
	clawt_agent_deliver_turn(agent, chat, 2, TRUE, "user", NULL);
	turn(&fixture, &worker, chat, TRUE);
	args = g_strdup_printf("{\"task_id\":\"%s\",\"agent_id\":\"helper\","
		"\"reason\":\"Yours.\"}", clawt_task_get_id(held));
	refused = call_tool(&fixture, "worker", chat, "clawtilla_handoff", args,
		&is_error);
	g_test_message("%s", refused);
	g_assert_true(is_error);
	g_assert_nonnull(strstr(refused, "limited to 3"));
	turn(&fixture, &worker, chat, FALSE);

	/* One queued before the limit was lowered is judged when it runs. */
	handoff = clawt_handoff_new(clawt_task_get_id(held), "worker", "helper",
		"Yours.");
	clawt_handoff_set_depth(handoff, 3);
	g_assert_true(clawt_handoff_store_queue(fixture.daemon->handoffs, handoff,
		&error));
	g_assert_no_error(error);
	clawt_daemon_handoff_pump(fixture.daemon);

	settled = clawt_handoff_store_get(fixture.daemon->handoffs,
		clawt_handoff_get_id(handoff));
	g_assert_nonnull(settled);
	g_assert_cmpint(clawt_handoff_get_state(settled), ==,
		CLAWT_HANDOFF_FAILED);
	g_assert_cmpstr(clawt_task_get_assignee(held), ==, "worker");
	g_assert_cmpint(clawt_task_get_state(held), ==, CLAWT_TASK_BLOCKED);
	g_assert_true(clawt_task_store_has_delivery(fixture.daemon->task_store,
		clawt_task_get_id(held)));

	link_close(&worker);
	fixture_teardown(&fixture);
}

/* A finished task is not handed to the agent judging it. */
static void
test_a_result_is_not_handed_to_its_reviewer(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *refused = NULL;
	g_autofree gchar *args = NULL;
	g_autoptr(ClawtHandoff) handoff = NULL;
	g_autoptr(ClawtHandoff) settled = NULL;
	g_autoptr(GError) error = NULL;
	ClawtTask *task;
	gboolean is_error = FALSE;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &worker, "worker");
	task = chief_delegates(&fixture, &worker, "Write the grammar.",
		",\"review\":\"helper\"", &room);
	turn(&fixture, &worker, room, TRUE);
	said = tool_ok(&fixture, "worker", room, "clawtilla_task_complete",
		g_strdup_printf("{\"task_id\":\"%s\",\"result\":\"Written.\"}",
		                clawt_task_get_id(task)));
	wait_for_state(&fixture, task, CLAWT_TASK_REVIEW);
	g_assert_cmpstr(clawt_task_get_reviewer(task), ==, "helper");

	args = g_strdup_printf("{\"task_id\":\"%s\",\"agent_id\":\"helper\","
		"\"reason\":\"Yours.\"}", clawt_task_get_id(task));
	refused = call_tool(&fixture, "worker", room, "clawtilla_handoff", args,
		&is_error);
	g_assert_true(is_error);
	g_assert_nonnull(strstr(refused, "reviewing the result"));

	/* Asked for while it was still being done, and run after. */
	handoff = clawt_handoff_new(clawt_task_get_id(task), "worker", "helper",
		"Yours.");
	g_assert_true(clawt_handoff_store_queue(fixture.daemon->handoffs, handoff,
		&error));
	g_assert_no_error(error);
	turn(&fixture, &worker, room, FALSE);
	clawt_daemon_handoff_pump(fixture.daemon);

	settled = clawt_handoff_store_get(fixture.daemon->handoffs,
		clawt_handoff_get_id(handoff));
	g_assert_cmpint(clawt_handoff_get_state(settled), ==,
		CLAWT_HANDOFF_DENIED);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "worker");
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_REVIEW);

	link_close(&worker);
	fixture_teardown(&fixture);
}

/* ── What still waited for the one that gave it away ─────────────── */

/* chief delegates @work to worker, which may not take it yet. */
static ClawtTask *
chief_queues(Fixture *fixture, const gchar *work)
{
	g_autofree gchar *said = tool_ok(fixture, "chief", NULL,
		"clawtilla_delegate", g_strdup_printf(
			"{\"agent_id\":\"worker\",\"task\":\"%s\","
			"\"thread\":\"new\"}", work));
	g_autoptr(GPtrArray) live = clawt_task_manager_list(
		fixture->daemon->tasks, "worker", FALSE);

	g_assert_nonnull(said);
	g_assert_cmpuint(live->len, ==, 1);

	return g_ptr_array_index(live, 0);
}

/* chief hands @task to helper, in a turn of its own. */
static void
chief_moves(Fixture *fixture, Link *chief, ClawtTask *task)
{
	const gchar *chat = room_of(fixture, "chief", "user");

	turn(fixture, chief, chat, TRUE);
	hand_on(fixture, "chief", chat, task, "helper");
	turn(fixture, chief, chat, FALSE);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "helper");
}

/*
 * The operator writes to @link's agent, and that is the next thing it is
 * handed: nothing older came first, and it takes mail at all.
 */
static void
assert_next_is_the_operators(Fixture *fixture, Link *link, const gchar *text)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) in = NULL;

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture->daemon->router,
		"user", link->id, text, NULL, 0, &error), >=, 0);
	g_assert_no_error(error);

	in = link_expect_message(fixture, link, "");
	g_assert_nonnull(in);
	g_assert_nonnull(strstr(json_object_get_string_member(in, "body"),
		text));
}

/*
 * #1033.  A team lead takes one turn at a time, so a task given to it
 * while it works waits in its mailbox.  Handed on from there, the task
 * was still delivered to the lead when its turn ended: into a room it was
 * no longer in, where its turn was refused and it took nothing again.
 */
static void
test_a_brief_still_queued_is_withdrawn(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	const gchar *chat;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	chat = room_of(&fixture, "worker", "user");
	turn(&fixture, &worker, chat, TRUE);
	task = chief_queues(&fixture, "Build the parser.");
	room = g_strdup(clawt_task_get_thread_room(task));
	said = tool_ok(&fixture, "chief", NULL, "clawtilla_message_agent",
		g_strdup("{\"agent_id\":\"worker\","
		         "\"body\":\"Mind the tabs.\"}"));

	chief_moves(&fixture, &chief, task);
	assert_members(&fixture, room, "chief", "helper");

	/* What was said about the work went with it, saying whom it was for:
	 * after the turn that the handoff itself starts. */
	turn(&fixture, &helper, room, TRUE);
	turn(&fixture, &helper, room, FALSE);
	{
		g_autoptr(JsonObject) in = link_expect_message(&fixture, &helper,
			"Mind the tabs.");

		g_assert_nonnull(in);
		g_assert_cmpstr(json_object_get_string_member(in, "room_id"), ==,
			room);
		g_assert_nonnull(strstr(json_object_get_string_member(in, "body"),
			"This was for worker"));
	}

	turn(&fixture, &worker, chat, FALSE);
	link_flush(&fixture, &worker);
	assert_next_is_the_operators(&fixture, &worker, "What next?");
	turn(&fixture, &worker, chat, TRUE);
	turn(&fixture, &worker, chat, FALSE);
	assert_next_is_the_operators(&fixture, &worker, "And then?");

	link_close(&chief);
	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/*
 * The other half: the brief is already with the agent's runtime, which
 * begins its turn on it after the task has gone.  That turn is accepted,
 * is not the new owner starting, and ends.
 */
static void
test_a_brief_already_delivered_still_ends(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	const gchar *chat;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	task = chief_delegates(&fixture, &worker, "Build the lexer.",
		",\"thread\":\"new\"", &room);
	chief_moves(&fixture, &chief, task);
	assert_members(&fixture, room, "chief", "helper");

	turn(&fixture, &worker, room, TRUE);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_PENDING);
	turn(&fixture, &worker, room, FALSE);
	link_closes(&worker, room, task, "The lexer is built.");
	link_flush(&fixture, &worker);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_PENDING);
	g_assert_false(clawt_agent_get_busy(clawt_agent_manager_get(
		fixture.daemon->agents, "worker")));

	/* Once: it may not type there again. */
	g_assert_false(clawt_daemon_agent_may_type_in_room(fixture.daemon,
		"worker", room));

	chat = room_of(&fixture, "worker", "user");
	assert_next_is_the_operators(&fixture, &worker, "What next?");
	turn(&fixture, &worker, chat, TRUE);
	turn(&fixture, &worker, chat, FALSE);

	turn(&fixture, &helper, room, TRUE);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_RUNNING);
	turn(&fixture, &helper, room, FALSE);

	link_close(&chief);
	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

static gboolean
is_unlinked(gpointer data)
{
	return !is_linked(data);
}

/* And one the runtime lost goes back to the queue, not to the agent. */
static void
test_a_brief_the_link_lost_is_not_sent_again(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	LinkedWait gone = { &fixture, "worker" };
	g_autofree gchar *room = NULL;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	task = chief_delegates(&fixture, &worker, "Build the printer.",
		",\"thread\":\"new\"", &room);
	chief_moves(&fixture, &chief, task);

	link_close(&worker);
	g_assert_true(wait_until(&fixture, is_unlinked, &gone));
	memset(&worker, 0, sizeof(worker));
	link_open(&fixture, &worker, "worker");

	assert_next_is_the_operators(&fixture, &worker, "What next?");

	link_close(&chief);
	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/* The handoffs that wait now run, and what they started has settled. */
static void
pump(Fixture *fixture, Link *link)
{
	link_flush(fixture, link);
	clawt_daemon_handoff_pump(fixture->daemon);
	link_flush(fixture, link);
}

/* How many times @id has been given @task to do, its notice included. */
static guint
count_briefs(Fixture *fixture, const gchar *id, ClawtTask *task)
{
	g_autoptr(GPtrArray) items = handed_to(fixture, id, "");
	guint found = 0;
	guint i;

	for (i = 0; i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);

		found += clawt_mailbox_item_get_brief(item) > 0 &&
			clawt_mailbox_item_get_state(item) != CLAWT_MAILBOX_DEAD &&
			g_strcmp0(clawt_mailbox_item_get_task_id(item),
				clawt_task_get_id(task)) == 0;
	}

	return found;
}

/*
 * A routine's run, and a trigger's, say what to do and nothing of how a
 * task ends, which was all a brief was known by: the agent that gave it
 * away did the work too, or its new owner had it twice.
 */
static void
test_a_routines_brief_is_withdrawn(gconstpointer data)
{
	gboolean own_room = GPOINTER_TO_INT(data);
	const gchar *sender = own_room ? "routine" : "user";
	const gchar *target = "worker";
	Fixture fixture = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autoptr(GError) error = NULL;
	const gchar *chat;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");
	chat = room_of(&fixture, "worker", "user");
	turn(&fixture, &worker, chat, TRUE);

	if (own_room)
		target = clawt_room_get_id(clawt_room_manager_get_routine(
			fixture.daemon->rooms, "nightly", "worker"));
	task = clawt_task_manager_create(fixture.daemon->tasks, sender, "worker",
		"Sweep the logs.", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpint(clawt_mailbox_router_send_brief(fixture.daemon->router,
		sender, target, "Sweep the logs.", task, &error), >=, 0);
	g_assert_no_error(error);
	g_assert_cmpuint(count_briefs(&fixture, "worker", task), ==, 1);

	hand_on(&fixture, "worker", chat, task, "helper");
	turn(&fixture, &worker, chat, FALSE);
	pump(&fixture, &worker);

	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "helper");
	g_assert_cmpuint(count_briefs(&fixture, "worker", task), ==, 0);
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 1);
	{
		g_autoptr(GPtrArray) twice = handed_to(&fixture, "helper",
			"This was for worker");

		g_assert_cmpuint(twice->len, ==, 0);
	}

	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/*
 * Away and back while the first brief still waited: one brief, the one it
 * came back with, whether the first was never delivered or was delivered
 * and lost with its link.  A handoff waits for an agent that has yet to
 * take what it was handed, so the second runs once that is over.
 */
static void
test_there_and_back_is_one_brief(gconstpointer data)
{
	gboolean delivered = GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	LinkedWait gone = { &fixture, "worker" };
	g_autofree gchar *room = NULL;
	const gchar *chat;
	const gchar *chiefs;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	chat = room_of(&fixture, "worker", "user");
	chiefs = room_of(&fixture, "chief", "user");

	if (delivered) {
		task = chief_delegates(&fixture, &worker, "Build the printer.",
			",\"thread\":\"new\"", &room);
	} else {
		turn(&fixture, &worker, chat, TRUE);
		task = chief_queues(&fixture, "Build the printer.");
	}

	chief_moves(&fixture, &chief, task);
	turn(&fixture, &chief, chiefs, TRUE);
	hand_on(&fixture, "chief", chiefs, task, "worker");
	turn(&fixture, &chief, chiefs, FALSE);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "helper");

	/* Its turn ends, or its link goes with the brief it had. */
	if (delivered) {
		link_close(&worker);
		g_assert_true(wait_until(&fixture, is_unlinked, &gone));
		memset(&worker, 0, sizeof(worker));
	} else {
		turn(&fixture, &worker, chat, FALSE);
	}
	pump(&fixture, &chief);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "worker");

	if (delivered)
		link_open(&fixture, &worker, "worker");
	{
		g_autoptr(JsonObject) in = link_expect_message(&fixture, &worker,
			"Build the printer.");

		g_assert_nonnull(in);
		g_assert_nonnull(strstr(json_object_get_string_member(in, "body"),
			"has handed you task"));
	}
	g_assert_cmpuint(count_briefs(&fixture, "worker", task), ==, 1);
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 0);

	link_close(&chief);
	link_close(&worker);
	fixture_teardown(&fixture);
}

/*
 * On to one agent, back and on again, for the same reason: said in the
 * task's own room by its delegator, which had said just that before.
 */
static void
test_handed_on_twice_for_one_reason(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	const gchar *owners[] = { "helper", "worker", "helper", "worker", NULL };
	const gchar *chiefs;
	ClawtTask *task;
	guint i;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	chiefs = room_of(&fixture, "chief", "user");
	task = chief_queues(&fixture, "Build the parser.");

	for (i = 0; owners[i] != NULL; i++) {
		turn(&fixture, &chief, chiefs, TRUE);
		hand_on(&fixture, "chief", chiefs, task, owners[i]);
		turn(&fixture, &chief, chiefs, FALSE);
		pump(&fixture, &chief);
		g_assert_cmpstr(clawt_task_get_assignee(task), ==, owners[i]);
	}

	link_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * And where its runtime had the first brief all along: that one cannot be
 * taken back, so the second says that it is the same work.
 */
static void
test_back_to_one_that_was_briefed(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	const gchar *chiefs;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	chiefs = room_of(&fixture, "chief", "user");
	task = chief_delegates(&fixture, &worker, "Build the printer.",
		",\"thread\":\"new\"", &room);
	chief_moves(&fixture, &chief, task);
	{
		g_autoptr(GPtrArray) first = handed_to(&fixture, "helper",
			"do it once");

		g_assert_cmpuint(first->len, ==, 0);
	}

	turn(&fixture, &chief, chiefs, TRUE);
	hand_on(&fixture, "chief", chiefs, task, "worker");
	turn(&fixture, &chief, chiefs, FALSE);
	turn(&fixture, &worker, room, TRUE);
	turn(&fixture, &worker, room, FALSE);
	link_closes(&worker, room, task, "The printer is built.");
	pump(&fixture, &worker);

	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "worker");
	{
		g_autoptr(JsonObject) in = link_expect_message(&fixture, &worker,
			"has handed you task");

		g_assert_nonnull(in);
		g_assert_nonnull(strstr(json_object_get_string_member(in, "body"),
			"do it once"));
	}

	link_close(&chief);
	link_close(&worker);
	fixture_teardown(&fixture);
}

/*
 * What was said about the work, for an owner whose mailbox takes nothing
 * just now: it waits, given to nobody, and is passed on when it can be.
 */
static void
test_what_cannot_be_passed_on_waits(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autofree gchar *said = NULL;
	ClawtMailbox *full;
	const gchar *chat;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	full = clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture.daemon->agents, "helper"));

	chat = room_of(&fixture, "worker", "user");
	turn(&fixture, &worker, chat, TRUE);
	task = chief_queues(&fixture, "Build the parser.");
	said = tool_ok(&fixture, "chief", NULL, "clawtilla_message_agent",
		g_strdup("{\"agent_id\":\"worker\","
		         "\"body\":\"Mind the tabs.\"}"));

	/* Room for the notice and no more. */
	clawt_mailbox_set_policy(full, 1, CLAWT_OVERFLOW_REJECT, 5, 60, 1, 0);
	chief_moves(&fixture, &chief, task);
	turn(&fixture, &worker, chat, FALSE);
	link_flush(&fixture, &worker);
	assert_next_is_the_operators(&fixture, &worker, "What next?");
	assert_nothing_handed(&fixture, "helper", "Mind the tabs.");

	clawt_mailbox_set_policy(full, 100, CLAWT_OVERFLOW_REJECT, 5, 60, 1, 0);
	clawt_mailbox_router_sweep(fixture.daemon->router);
	{
		g_autoptr(GPtrArray) passed = handed_to(&fixture, "helper",
			"Mind the tabs.");

		g_assert_cmpuint(passed->len, ==, 1);
	}

	link_close(&chief);
	link_close(&worker);
	fixture_teardown(&fixture);
}

/* The daemon stops and starts, and what that led to has settled. */
static void
restart(Fixture *fixture)
{
	guint i;

	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	fixture->daemon = clawt_daemon_new(fixture->config_path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));
	for (i = 0; i < 3; i++) {
		clawt_store_writer_flush();
		while (g_main_context_iteration(fixture->context, FALSE))
			;
	}
}

/*
 * And over a restart, which forgets what waits to be passed on: nothing
 * but the mark in its mailbox says it is not the giver's to read.
 */
static void
test_what_waits_to_be_passed_on_is_stored(gconstpointer data)
{
	gboolean at_the_sweep = GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autoptr(GError) error = NULL;
	ClawtMailbox *full;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	full = clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture.daemon->agents, "helper"));
	task = chief_queues(&fixture, "Build the parser.");
	/* In their own conversation, where worker still reads what it gets. */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"chief", "worker", "Mind the tabs.", clawt_task_get_id(task), 0,
		&error), >=, 0);
	g_assert_no_error(error);
	clawt_mailbox_set_policy(full, 1, CLAWT_OVERFLOW_REJECT, 5, 60, 1, 0);
	chief_moves(&fixture, &chief, task);
	assert_nothing_handed(&fixture, "helper", "Mind the tabs.");
	link_close(&chief);

	restart(&fixture);
	if (at_the_sweep) {
		clawt_mailbox_router_sweep(fixture.daemon->router);
	} else {
		link_open(&fixture, &worker, "worker");
		assert_next_is_the_operators(&fixture, &worker, "What next?");
	}
	{
		g_autoptr(GPtrArray) passed = handed_to(&fixture, "helper",
			"Mind the tabs.");

		g_assert_cmpuint(passed->len, ==, 1);
	}

	if (!at_the_sweep)
		link_close(&worker);
	fixture_teardown(&fixture);
}

/* On to a third before the second has read it: one line above it, not two. */
static void
test_passed_on_twice_is_wrapped_once(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	g_autofree gchar *said = NULL;
	g_autoptr(GPtrArray) again = NULL;
	const gchar *chiefs;
	const gchar *body;
	const gchar *line = "[clawtilla] This was for ";
	ClawtTask *task;
	guint i;
	guint waiting = 0;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	chiefs = room_of(&fixture, "chief", "user");
	task = chief_queues(&fixture, "Build the parser.");
	said = tool_ok(&fixture, "chief", NULL, "clawtilla_message_agent",
		g_strdup("{\"agent_id\":\"worker\","
		         "\"body\":\"Mind the tabs.\"}"));
	chief_moves(&fixture, &chief, task);
	turn(&fixture, &chief, chiefs, TRUE);
	hand_on(&fixture, "chief", chiefs, task, "worker");
	turn(&fixture, &chief, chiefs, FALSE);
	pump(&fixture, &chief);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "worker");

	again = handed_to(&fixture, "worker", line);
	for (i = 0; i < again->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(again, i);

		if (clawt_mailbox_item_get_state(item) != CLAWT_MAILBOX_PENDING)
			continue;
		waiting++;
		body = clawt_mailbox_item_get_body(item);
		g_assert_true(g_str_has_prefix(body,
			"[clawtilla] This was for worker about task "));
		g_assert_null(strstr(body + strlen(line), "This was for"));
		g_assert_nonnull(strstr(body, "Mind the tabs."));
	}
	g_assert_cmpuint(waiting, ==, 1);

	link_close(&chief);
	fixture_teardown(&fixture);
}

/* A handoff of @task to helper as a stop leaves it: told, and not moved. */
static ClawtHandoff *
half_handed(Fixture *fixture, ClawtTask *task)
{
	ClawtHandoff *handoff = clawt_handoff_new(clawt_task_get_id(task),
		"chief", "helper", "Yours.");
	g_autoptr(ClawtMessage) notice = clawt_message_new("helper", "chief",
		"[clawtilla] chief has handed you the parser.");
	g_autoptr(GError) error = NULL;

	clawt_handoff_set_owner(handoff, clawt_task_get_assignee(task));
	g_assert_true(clawt_handoff_store_queue(fixture->daemon->handoffs,
		handoff, &error));
	g_assert_no_error(error);
	clawt_message_set_composed(notice, TRUE);
	clawt_message_set_task_id(notice, clawt_task_get_id(task));
	clawt_message_set_brief(notice, clawt_task_get_owner_round(task) + 1);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->daemon->router, notice,
		&error), >=, 0);
	g_assert_no_error(error);

	return handoff;
}

/*
 * The notice went out and the task did not follow: it went to somebody
 * else, or it was over.  helper never had it, and is not told that it does.
 */
static void
test_a_notice_for_nothing_is_taken_back(gconstpointer data)
{
	gboolean went_elsewhere = GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link helper = { 0 };
	g_autoptr(ClawtHandoff) handoff = NULL;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	task = chief_queues(&fixture, "Build the parser.");
	handoff = half_handed(&fixture, task);
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 1);

	if (went_elsewhere) {
		g_assert_true(clawt_task_transfer_owner(task, "chief"));
		clawt_task_manager_save(fixture.daemon->tasks, task, "moved");
	} else {
		g_assert_true(clawt_task_manager_cancel(fixture.daemon->tasks,
			clawt_task_get_id(task), "Not needed.", "user") > 0);
		clawt_daemon_handoff_pump(fixture.daemon);
	}

	link_open(&fixture, &helper, "helper");
	assert_next_is_the_operators(&fixture, &helper, "What next?");
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 0);

	link_close(&chief);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/* What takes the first notice back before the task is handed over again. */
typedef enum {
	AGAIN_STOPPED,   /* a stop dropped the queued handoff */
	AGAIN_RETRIED,   /* the task failed, and was retried */
	AGAIN_ASKED      /* nothing but the giver, handing it over again */
} AgainAfter;

/*
 * A notice that was taken back is not one that was given: the next handoff
 * to the same agent tells it, once.
 */
static void
test_taken_back_and_handed_over_again(gconstpointer data)
{
	AgainAfter after = GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link helper = { 0 };
	g_autoptr(ClawtHandoff) handoff = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) in = NULL;
	g_autofree gchar *id = NULL;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	task = chief_queues(&fixture, "Build the parser.");
	id = g_strdup(clawt_task_get_id(task));
	handoff = half_handed(&fixture, task);
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 1);

	if (after == AGAIN_STOPPED) {
		clawt_daemon_handoff_drop_queued(fixture.daemon, "chief",
			"the daemon stopped");
		g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 0);
	} else if (after == AGAIN_RETRIED) {
		g_assert_true(clawt_task_manager_fail(fixture.daemon->tasks, id,
			"Broke."));
		/* helper comes for its mail while the task is over. */
		link_open(&fixture, &helper, "helper");
		link_flush(&fixture, &helper);
		link_close(&helper);
		g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 0);
		g_assert_true(clawt_task_manager_retry(fixture.daemon->tasks, id,
			"user", &error));
		g_assert_no_error(error);
		task = clawt_task_manager_get(fixture.daemon->tasks, id);
	}

	chief_moves(&fixture, &chief, task);
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 1);

	/* And it is one helper is given. */
	link_open(&fixture, &helper, "helper");
	in = link_expect_message(&fixture, &helper, "in your files");
	g_assert_nonnull(in);

	link_close(&chief);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/*
 * helper has read that the task is its own, and the handoff is dropped: it
 * is told that it is not, once, and a later handoff tells it again.
 */
static void
test_one_that_read_it_is_told_otherwise(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link helper = { 0 };
	g_autoptr(ClawtHandoff) handoff = NULL;
	g_autoptr(GPtrArray) told = NULL;
	g_autoptr(GPtrArray) again = NULL;
	g_autoptr(JsonObject) read = NULL;
	g_autoptr(JsonObject) in = NULL;
	g_autoptr(JsonObject) anew = NULL;
	const gchar *room;
	ClawtTask *task;
	guint i;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &helper, "helper");
	task = chief_queues(&fixture, "Build the parser.");
	/* chief is at work, so the handoff waits where the stop left it. */
	turn(&fixture, &chief, room_of(&fixture, "chief", "user"), TRUE);
	handoff = half_handed(&fixture, task);
	read = link_expect_message(&fixture, &helper, "handed you the parser");
	g_assert_nonnull(read);
	link_flush(&fixture, &helper);

	clawt_daemon_handoff_drop_queued(fixture.daemon, "chief",
		"the daemon stopped");
	in = link_expect_message(&fixture, &helper, "is not yours after all");
	g_assert_nonnull(in);
	g_assert_nonnull(strstr(json_object_get_string_member(in, "body"),
		"it is worker's"));
	told = handed_to(&fixture, "helper", "is not yours after all");
	g_assert_cmpuint(told->len, ==, 1);
	g_assert_false(clawt_mailbox_item_get_invites_reply(
		g_ptr_array_index(told, 0)));
	g_assert_null(clawt_mailbox_item_get_task_id(
		g_ptr_array_index(told, 0)));

	/* In the conversation it was told the other in; both have their turn. */
	room = clawt_mailbox_item_get_room(g_ptr_array_index(told, 0));
	g_assert_cmpstr(room, ==, room_of(&fixture, "chief", "helper"));
	for (i = 0; i < 2; i++) {
		turn(&fixture, &helper, room, TRUE);
		turn(&fixture, &helper, room, FALSE);
	}

	/* The one it read before is the brief of nothing now. */
	chief_moves(&fixture, &chief, task);
	anew = link_expect_message(&fixture, &helper, "in your files");
	g_assert_nonnull(anew);
	again = handed_to(&fixture, "helper", "is not yours after all");
	g_assert_cmpuint(again->len, ==, 1);

	link_close(&chief);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/*
 * It has the notice and is busy, with that very work perhaps: the task is
 * its own now, not once it is done.
 */
static void
test_one_that_was_told_is_not_waited_for(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link helper = { 0 };
	g_autoptr(ClawtHandoff) handoff = NULL;
	const gchar *chat;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &helper, "helper");
	chat = room_of(&fixture, "helper", "user");
	task = chief_queues(&fixture, "Build the parser.");
	turn(&fixture, &helper, chat, TRUE);
	handoff = half_handed(&fixture, task);
	g_assert_true(clawt_agent_get_busy(clawt_agent_manager_get(
		fixture.daemon->agents, "helper")));

	clawt_daemon_handoff_pump(fixture.daemon);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "helper");
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 1);

	link_close(&chief);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/* A stop between the notice and the move: the notice is not sent again. */
static void
test_a_stop_inside_a_handoff(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autoptr(ClawtHandoff) handoff = NULL;
	g_autoptr(ClawtMessage) notice = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *chat;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	chat = room_of(&fixture, "worker", "user");
	turn(&fixture, &worker, chat, TRUE);
	task = chief_queues(&fixture, "Build the parser.");

	/* As the disk is then: the row queued, the notice there. */
	handoff = clawt_handoff_new(clawt_task_get_id(task), "chief", "helper",
		"Yours.");
	g_assert_true(clawt_handoff_store_queue(fixture.daemon->handoffs, handoff,
		&error));
	g_assert_no_error(error);
	notice = clawt_message_new("helper", "chief",
		"[clawtilla] chief has handed you the parser.");
	clawt_message_set_composed(notice, TRUE);
	clawt_message_set_task_id(notice, clawt_task_get_id(task));
	clawt_message_set_brief(notice, clawt_task_get_owner_round(task) + 1);
	g_assert_cmpint(clawt_mailbox_router_send(fixture.daemon->router, notice,
		&error), >=, 0);
	g_assert_no_error(error);

	pump(&fixture, &chief);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "helper");
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 1);
	g_assert_cmpuint(count_briefs(&fixture, "worker", task), ==, 0);

	link_close(&chief);
	link_close(&worker);
	fixture_teardown(&fixture);
}

/* How far a handoff had got when the daemon stopped. */
typedef enum {
	CUT_BEFORE,      /* asked for, and nothing done */
	CUT_TOLD,        /* the new owner has the notice, not the task */
	CUT_MOVED,       /* and the task; the giver's mail is where it was */
	CUT_WITHDRAWN    /* and that is gone too; the handoff is not settled */
} CutAt;

/* The daemon stops there and starts: the task is one agent's, once. */
static void
test_a_restart_inside_a_handoff(gconstpointer data)
{
	CutAt cut = GPOINTER_TO_INT(data);
	Fixture fixture = { 0 };
	g_autoptr(ClawtHandoff) handoff = NULL;
	g_autoptr(ClawtHandoff) settled = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	task = chief_queues(&fixture, "Build the parser.");
	id = g_strdup(clawt_task_get_id(task));
	handoff = clawt_handoff_new(id, "chief", "helper", "Yours.");
	clawt_handoff_set_owner(handoff, "worker");
	g_assert_true(clawt_handoff_store_queue(fixture.daemon->handoffs, handoff,
		&error));
	g_assert_no_error(error);

	if (cut >= CUT_TOLD) {
		g_autoptr(ClawtMessage) notice = clawt_message_new("helper", "chief",
			"[clawtilla] chief has handed you the parser.");

		clawt_message_set_composed(notice, TRUE);
		clawt_message_set_task_id(notice, id);
		clawt_message_set_brief(notice, clawt_task_get_owner_round(task) + 1);
		g_assert_cmpint(clawt_mailbox_router_send(fixture.daemon->router,
			notice, &error), >=, 0);
		g_assert_no_error(error);
	}
	if (cut >= CUT_MOVED) {
		g_assert_true(clawt_task_transfer_owner(task, "helper"));
		clawt_room_manager_get_task(fixture.daemon->rooms, id, "chief",
			"helper");
		clawt_task_manager_save(fixture.daemon->tasks, task, "moved");
	}
	if (cut >= CUT_WITHDRAWN)
		clawt_mailbox_router_task_moved(fixture.daemon->router, task,
			"worker");

	restart(&fixture);

	task = clawt_task_manager_get(fixture.daemon->tasks, id);
	g_assert_nonnull(task);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "helper");
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 1);
	settled = clawt_handoff_store_get(fixture.daemon->handoffs,
		clawt_handoff_get_id(handoff));
	g_assert_cmpint(clawt_handoff_get_state(settled), !=,
		CLAWT_HANDOFF_QUEUED);

	/* The giver's own is gone by the time it takes mail again. */
	{
		Link worker = { 0 };

		link_open(&fixture, &worker, "worker");
		assert_next_is_the_operators(&fixture, &worker, "What next?");
		link_close(&worker);
	}
	g_assert_cmpuint(count_briefs(&fixture, "worker", task), ==, 0);

	fixture_teardown(&fixture);
}

static void
on_answered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	gboolean *done = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = clawt_client_request_finish(
		CLAWT_CLIENT(source), result, &error);

	g_assert_no_error(error);
	g_assert_nonnull(reply);
	*done = TRUE;
}

static gboolean
is_done(gpointer data)
{
	return *(gboolean *)data;
}

static void
ask(Fixture *fixture, const gchar *kind, JsonNode *payload)
{
	g_autofree gchar *path = g_build_filename(fixture->dir, "daemon.sock",
		NULL);
	g_autoptr(ClawtClient) client = clawt_client_new(path);
	g_autoptr(GError) error = NULL;
	gboolean done = FALSE;

	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	clawt_client_request_async(client, kind, payload, NULL, on_answered,
		&done);
	g_assert_true(wait_until(fixture, is_done, &done));
	clawt_client_disconnect(client);
}

/*
 * The agent that gave a task away is renamed, and is then given it again.
 * It takes mail under a new name, which is still one that had the task
 * before: what it is sent now is the brief, not one to take out.  (A
 * rename is refused while mail waits, so no brief is renamed on its way.)
 */
static void
test_back_to_a_renamed_agent(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	LinkedWait gone = { &fixture, "worker" };
	g_autofree gchar *room = NULL;
	const gchar *chiefs;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	chiefs = room_of(&fixture, "chief", "user");
	task = chief_delegates(&fixture, &worker, "Build the printer.",
		",\"thread\":\"new\"", &room);
	chief_moves(&fixture, &chief, task);
	turn(&fixture, &worker, room, TRUE);
	turn(&fixture, &worker, room, FALSE);
	link_closes(&worker, room, task, "Handed on.");
	pump(&fixture, &worker);
	link_close(&worker);
	g_assert_true(wait_until(&fixture, is_unlinked, &gone));
	/* The chief reads those words. */
	g_free(room);
	room = g_strdup(room_of(&fixture, "worker", "chief"));
	turn(&fixture, &chief, room, TRUE);
	turn(&fixture, &chief, room, FALSE);

	ask(&fixture, "agent.rename",
	    clawt_ipc_payload_new("from", "worker", "to", "smith", NULL));
	g_assert_true(clawt_task_has_left(task, "smith"));

	turn(&fixture, &chief, chiefs, TRUE);
	hand_on(&fixture, "chief", chiefs, task, "smith");
	turn(&fixture, &chief, chiefs, FALSE);
	pump(&fixture, &chief);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "smith");
	/* The one it has read, and the one it is given now. */
	g_assert_cmpuint(count_briefs(&fixture, "smith", task), ==, 2);
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 0);
	{
		Link smith = { 0 };
		g_autoptr(JsonObject) in = NULL;

		link_open(&fixture, &smith, "smith");
		in = link_expect_message(&fixture, &smith, "has handed you task");
		g_assert_nonnull(in);
		link_close(&smith);
	}

	link_close(&chief);
	fixture_teardown(&fixture);
}

/* The new owner is removed: the giver does not have the work again. */
static void
test_the_new_owner_is_removed(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	const gchar *chat;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	chat = room_of(&fixture, "worker", "user");
	turn(&fixture, &worker, chat, TRUE);
	task = chief_queues(&fixture, "Build the parser.");
	chief_moves(&fixture, &chief, task);

	ask(&fixture, "agent.remove",
	    clawt_ipc_payload_new("agent", "helper", NULL));
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_FAILED);

	turn(&fixture, &worker, chat, FALSE);
	assert_next_is_the_operators(&fixture, &worker, "What next?");
	g_assert_cmpuint(count_briefs(&fixture, "worker", task), ==, 0);

	link_close(&chief);
	link_close(&worker);
	fixture_teardown(&fixture);
}

/*
 * The new owner is in its turn on the task, and takes what it is sent into
 * that turn: what was said to the giver is steered into it, and several
 * such are not lost in being handed over together.
 */
static void
test_what_was_said_meets_a_running_turn(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	LinkedWait gone = { &fixture, "worker" };
	g_autofree gchar *room = NULL;
	const gchar *words[] = { "Mind the tabs.", "And the spaces.", NULL };
	const gchar *chat;
	ClawtTask *task;
	guint i;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");
	clawt_link_set_can_steer(clawt_agent_get_link(clawt_agent_manager_get(
		fixture.daemon->agents, "helper")), TRUE);

	chat = room_of(&fixture, "worker", "user");
	turn(&fixture, &worker, chat, TRUE);
	task = chief_queues(&fixture, "Build the parser.");
	room = g_strdup(clawt_task_get_thread_room(task));
	for (i = 0; words[i] != NULL; i++) {
		g_autoptr(GError) error = NULL;

		g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
			"chief", room, words[i], clawt_task_get_id(task), 0, &error),
			>=, 0);
		g_assert_no_error(error);
	}

	/* Its mailbox takes the notice alone, and then its turn begins. */
	{
		ClawtMailbox *mailbox = clawt_agent_get_mailbox(
			clawt_agent_manager_get(fixture.daemon->agents, "helper"));

		clawt_mailbox_set_policy(mailbox, 1, CLAWT_OVERFLOW_REJECT, 5, 60, 1,
			0);
		chief_moves(&fixture, &chief, task);
		clawt_mailbox_set_policy(mailbox, 100, CLAWT_OVERFLOW_REJECT, 5, 60,
			1, 0);
	}
	turn(&fixture, &helper, room, TRUE);
	clawt_mailbox_router_sweep(fixture.daemon->router);

	for (i = 0; words[i] != NULL; i++) {
		g_autoptr(JsonObject) in = link_expect_message(&fixture, &helper,
			words[i]);
		g_autoptr(GPtrArray) items = handed_to(&fixture, "helper", words[i]);

		g_assert_nonnull(in);
		g_assert_cmpstr(json_object_get_string_member(in, "room_id"), ==,
			room);
		g_assert_cmpuint(items->len, ==, 1);
	}
	g_assert_cmpuint(count_briefs(&fixture, "helper", task), ==, 1);
	turn(&fixture, &helper, room, FALSE);

	link_close(&worker);
	g_assert_true(wait_until(&fixture, is_unlinked, &gone));
	link_close(&chief);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/* ── More released than may be sent in a minute ──────────────────── */

static guint
count_held(Fixture *fixture, GPtrArray *tasks, ClawtTaskState state)
{
	guint found = 0;
	guint i;

	for (i = 0; i < tasks->len; i++) {
		ClawtTask *task = g_ptr_array_index(tasks, i);

		g_assert_cmpint(clawt_task_get_state(task), !=, CLAWT_TASK_FAILED);
		found += clawt_task_get_state(task) == state &&
			clawt_task_store_has_delivery(fixture->daemon->task_store,
				clawt_task_get_id(task));
	}

	return found;
}

static void
test_a_burst_of_releases_waits_its_turn(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *done = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	g_autoptr(GPtrArray) handed = NULL;
	ClawtTask *first;
	guint i;

	/* The board's own limits are not what this is about. */
	fixture_setup(&fixture, "  rate_limit_per_minute: 3\n"
		"  tree_message_budget: 0\n  pair_message_budget: 0\n");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");
	first = chief_delegates(&fixture, &worker, "Write the grammar.", NULL,
		&room);

	for (i = 0; i < 5; i++) {
		g_autofree gchar *said = tool_ok(&fixture, "chief", NULL,
			"clawtilla_delegate", g_strdup_printf(
				"{\"agent_id\":\"helper\",\"task\":\"Burst %u.\","
				"\"after\":[\"%s\"]}", i, clawt_task_get_id(first)));

		g_assert_nonnull(said);
	}
	waiting = clawt_task_manager_list(fixture.daemon->tasks, NULL, FALSE);
	g_ptr_array_remove(waiting, first);
	g_assert_cmpuint(waiting->len, ==, 5);

	/* What chief sent so far is not part of the burst. */
	clawt_loop_guard_reset(fixture.daemon->guard);

	turn(&fixture, &worker, room, TRUE);
	done = tool_ok(&fixture, "worker", room, "clawtilla_task_complete",
		g_strdup_printf("{\"task_id\":\"%s\",\"result\":\"Written.\"}",
		                clawt_task_get_id(first)));
	turn(&fixture, &worker, room, FALSE);

	g_assert_cmpuint(count_held(&fixture, waiting, CLAWT_TASK_PENDING), ==, 2);
	g_assert_nonnull(fixture.daemon->rate_held);
	g_assert_cmpint(clawt_daemon_tasks_send_rate_held(fixture.daemon), >, 0);

	/*
	 * A comment on one that waits is kept and not said: it would start a
	 * turn on work nobody has been given, and the work would never go.
	 */
	for (i = 0; i < waiting->len; i++) {
		ClawtTask *late = g_ptr_array_index(waiting, i);
		gboolean told = TRUE;

		if (!clawt_task_store_has_delivery(fixture.daemon->task_store,
		                                   clawt_task_get_id(late)))
			continue;

		g_assert_cmpint(clawt_daemon_task_comment(fixture.daemon,
			clawt_task_get_id(late), "user", "operator", NULL,
			"Mind the tabs.", &told, NULL), >, 0);
		g_assert_false(told);
	}
	assert_nothing_handed(&fixture, "helper", "Mind the tabs.");

	/* Nor is it lost when something else started one of them. */
	for (i = 0; i < waiting->len; i++) {
		const gchar *id = clawt_task_get_id(g_ptr_array_index(waiting, i));

		if (clawt_task_store_has_delivery(fixture.daemon->task_store, id)) {
			clawt_task_manager_start(fixture.daemon->tasks, id);
			break;
		}
	}
	g_assert_cmpuint(count_held(&fixture, waiting, CLAWT_TASK_RUNNING), ==, 1);

	/* A minute later. */
	clawt_loop_guard_reset(fixture.daemon->guard);
	g_assert_cmpint(clawt_daemon_tasks_send_rate_held(fixture.daemon), ==, 0);
	g_assert_cmpuint(count_held(&fixture, waiting, CLAWT_TASK_PENDING), ==, 0);
	handed = handed_to(&fixture, "helper", "Burst ");
	g_assert_cmpuint(handed->len, ==, 5);

	link_close(&worker);
	link_close(&helper);
	fixture_teardown(&fixture);
}

/* ── Answering the assignee ──────────────────────────────────────── */

/*
 * chief gave worker one task, and worker asks chief something from it,
 * in a turn that is over or not when the answer comes.
 * What chief sends worker in the turn that question started is the
 * answer: once, in the session that asked, and with nothing after it.
 */
static void
answers_the_assignee(const gchar *extra, gboolean still_working)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *asked = NULL;
	g_autofree gchar *said = NULL;
	g_autoptr(JsonObject) question = NULL;
	g_autoptr(JsonObject) answer = NULL;
	g_autoptr(GPtrArray) got = NULL;
	const gchar *pair;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	chief_delegates(&fixture, &worker, "Write the grammar.", extra, &room);

	turn(&fixture, &worker, room, TRUE);
	asked = tool_ok(&fixture, "worker", room, "clawtilla_message_agent",
		g_strdup("{\"agent_id\":\"chief\",\"body\":\"LL or LR?\"}"));
	if (!still_working)
		turn(&fixture, &worker, room, FALSE);

	question = link_expect_message(&fixture, &chief, "LL or LR?");
	g_assert_nonnull(question);
	pair = json_object_get_string_member(question, "room_id");

	turn(&fixture, &chief, pair, TRUE);
	said = tool_ok(&fixture, "chief", pair, "clawtilla_message_agent",
		g_strdup("{\"agent_id\":\"worker\",\"body\":\"LR, please.\"}"));
	turn(&fixture, &chief, pair, FALSE);
	link_says(&chief, pair, "Told them.");
	link_flush(&fixture, &chief);
	if (still_working)
		turn(&fixture, &worker, room, FALSE);

	answer = link_expect_message(&fixture, &worker, "LR, please.");
	g_assert_nonnull(answer);
	g_assert_cmpstr(json_object_get_string_member(answer, "room_id"), ==,
		room);

	link_flush(&fixture, &chief);
	link_flush(&fixture, &worker);
	assert_nothing_handed(&fixture, "worker", "Told them.");
	got = handed_to(&fixture, "worker", "LR, please.");
	g_assert_cmpuint(got->len, ==, 1);
	g_assert_false(clawt_mailbox_item_get_invites_reply(
		g_ptr_array_index(got, 0)));

	link_close(&chief);
	link_close(&worker);
	fixture_teardown(&fixture);
}

static void
test_an_answer_to_the_assignee(void)
{
	answers_the_assignee(NULL, TRUE);
}

static void
test_an_answer_into_the_task_room(void)
{
	answers_the_assignee(",\"thread\":\"new\"", FALSE);
	answers_the_assignee(",\"thread\":\"new\"", TRUE);
}

/* ── What waits for a turn on another task ───────────────────────── */

#define QUIET_SECONDS (1)

static const gchar *const COMMENTS[] = {
	"Keep the old column.", "Use the staging DB.", "Leave the index alone."
};
#define REVIEW_NOTES "List every table."

typedef struct {
	const gchar *routing_mode;   /* NULL: the default */
	const gchar *steer;          /* NULL: the default */
	const gchar *delegated_with;
	gboolean     first_result_in_review;
} Setting;

/* helper's turn on `running` goes on; `waiting` is open and has no turn. */
typedef struct {
	Fixture    fixture;
	Link       helper;
	ClawtTask *waiting;
	gchar     *waiting_room;
	ClawtTask *running;
	gchar     *running_room;
} BusyHelper;

static ClawtTask *
chief_gives_helper(BusyHelper *busy, const gchar *work, const gchar *extra,
                   gchar **room)
{
	g_autofree gchar *said = tool_ok(&busy->fixture, "chief", NULL,
		"clawtilla_delegate", g_strdup_printf(
			"{\"agent_id\":\"helper\",\"task\":\"%s\"%s}", work,
			extra != NULL ? extra : ""));

	g_assert_nonnull(said);

	return receive_work(&busy->fixture, &busy->helper, work, room);
}

static void
helper_stops_with_work_left(BusyHelper *busy)
{
	g_autofree gchar *said = tool_ok(&busy->fixture, "helper",
		busy->waiting_room, "clawtilla_task_progress", g_strdup_printf(
			"{\"task_id\":\"%s\",\"note\":\"Half of it is there.\"}",
			clawt_task_get_id(busy->waiting)));

	g_assert_nonnull(said);
	turn(&busy->fixture, &busy->helper, busy->waiting_room, FALSE);
	g_assert_cmpint(clawt_task_get_state(busy->waiting), ==,
		CLAWT_TASK_RUNNING);
}

static void
helper_hands_in_a_first_result(BusyHelper *busy)
{
	turn(&busy->fixture, &busy->helper, busy->waiting_room, FALSE);
	link_closes(&busy->helper, busy->waiting_room, busy->waiting,
		"Two tables so far.");
	wait_for_state(&busy->fixture, busy->waiting, CLAWT_TASK_REVIEW);
}

static void
busy_helper_setup(BusyHelper *busy, const Setting *setting)
{
	ClawtAgent *agent;
	ClawtAgentConfig *config;

	fixture_setup(&busy->fixture, NULL);
	link_open(&busy->fixture, &busy->helper, "helper");
	agent = clawt_agent_manager_get(busy->fixture.daemon->agents, "helper");
	clawt_link_set_can_steer(clawt_agent_get_link(agent), TRUE);
	config = clawt_agent_get_config(agent);
	if (setting->routing_mode != NULL)
		clawt_agent_config_set_from_string(config, "session.routing_mode",
			setting->routing_mode);
	if (setting->steer != NULL)
		clawt_agent_config_set_from_string(config, "steer", setting->steer);

	busy->waiting = chief_gives_helper(busy, "Write the migration.",
		setting->delegated_with, &busy->waiting_room);
	turn(&busy->fixture, &busy->helper, busy->waiting_room, TRUE);
	if (setting->first_result_in_review)
		helper_hands_in_a_first_result(busy);
	else
		helper_stops_with_work_left(busy);

	busy->running = chief_gives_helper(busy, "Build the parser.", NULL,
		&busy->running_room);
	turn(&busy->fixture, &busy->helper, busy->running_room, TRUE);
}

static void
busy_helper_teardown(BusyHelper *busy)
{
	link_close(&busy->helper);
	fixture_teardown(&busy->fixture);
	g_clear_pointer(&busy->waiting_room, g_free);
	g_clear_pointer(&busy->running_room, g_free);
}

static void
chief_comments(BusyHelper *busy, ClawtTask *task, const gchar *text)
{
	g_autoptr(GError) error = NULL;
	gboolean told = FALSE;

	g_assert_cmpint(clawt_daemon_task_comment(busy->fixture.daemon,
		clawt_task_get_id(task), "chief", "chief", NULL, text, &told,
		&error), >, 0);
	g_assert_no_error(error);
	g_assert_true(told);
}

static gboolean
asks_to_steer(JsonObject *delivery)
{
	return json_object_get_boolean_member_with_default(delivery, "steer",
		FALSE);
}

/* What helper was handed about @task since it last looked, in order. */
static GPtrArray *
handed_about(BusyHelper *busy, ClawtTask *task)
{
	GPtrArray *deliveries = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	g_autoptr(JsonObject) delivery = NULL;

	wait_seconds = QUIET_SECONDS;
	while ((delivery = link_expect_message(&busy->fixture, &busy->helper,
		"")) != NULL) {
		if (g_strcmp0(json_object_get_string_member_with_default(delivery,
			"task_id", NULL), clawt_task_get_id(task)) == 0)
			g_ptr_array_add(deliveries, g_steal_pointer(&delivery));
		g_clear_pointer(&delivery, json_object_unref);
	}
	wait_seconds = WAIT_SECONDS;

	return deliveries;
}

static guint
count_carried(JsonObject *delivery, const gchar *const *texts, guint n_texts)
{
	const gchar *body = json_object_get_string_member(delivery, "body");
	guint carried = 0;
	guint i;

	for (i = 0; i < n_texts; i++) {
		if (strstr(body, texts[i]) == NULL)
			continue;
		g_test_message("carried: %s", texts[i]);
		carried++;
	}

	return carried;
}

/* "2 newer comments wait" is 2; "more" and "later" do as well. */
static guint
count_announced(JsonObject *delivery)
{
	const gchar *body = json_object_get_string_member(delivery, "body");
	g_autoptr(GRegex) regex = g_regex_new("\\b(\\d+) (newer|more|later)\\b",
		G_REGEX_CASELESS, 0, NULL);
	g_autoptr(GMatchInfo) match = NULL;
	g_autofree gchar *number = NULL;

	if (!g_regex_match(regex, body, 0, &match))
		return 0;

	number = g_match_info_fetch(match, 1);
	return (guint)g_ascii_strtoull(number, NULL, 10);
}

static void
assert_first_turn_knows_of_all(BusyHelper *busy, const gchar *const *texts,
                               guint n_texts)
{
	g_autoptr(GPtrArray) deliveries = handed_about(busy, busy->waiting);
	guint known_to_the_first_turn = 0;
	guint i;

	for (i = 0; i < deliveries->len; i++) {
		JsonObject *delivery = g_ptr_array_index(deliveries, i);
		guint known;

		g_test_message("delivery %u of %u", i + 1, deliveries->len);
		known = count_carried(delivery, texts, n_texts) +
			count_announced(delivery);
		if (i == 0)
			known_to_the_first_turn = known;
	}
	g_assert_cmpuint(known_to_the_first_turn, ==, n_texts);
}

static void
test_comments_wait_together_or_are_announced(gconstpointer data)
{
	BusyHelper busy = { 0 };
	guint i;

	busy_helper_setup(&busy, data);
	g_assert_cmpstr(busy.waiting_room, ==, busy.running_room);

	for (i = 0; i < G_N_ELEMENTS(COMMENTS); i++)
		chief_comments(&busy, busy.waiting, COMMENTS[i]);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	assert_first_turn_knows_of_all(&busy, COMMENTS, G_N_ELEMENTS(COMMENTS));

	busy_helper_teardown(&busy);
}

static void
test_review_notes_wait_together_with_comments(void)
{
	static const Setting in_review = { .first_result_in_review = TRUE };
	const gchar *said_in_order[] = {
		REVIEW_NOTES, COMMENTS[0], COMMENTS[1], COMMENTS[2]
	};
	BusyHelper busy = { 0 };
	g_autofree gchar *said = NULL;
	guint i;

	busy_helper_setup(&busy, &in_review);
	g_assert_cmpstr(busy.waiting_room, ==, busy.running_room);

	said = tool_ok(&busy.fixture, "chief", NULL, "clawtilla_task_review",
		g_strdup_printf("{\"task_id\":\"%s\",\"accept\":false,"
			"\"notes\":\"" REVIEW_NOTES "\"}",
			clawt_task_get_id(busy.waiting)));
	for (i = 0; i < G_N_ELEMENTS(COMMENTS); i++)
		chief_comments(&busy, busy.waiting, COMMENTS[i]);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	assert_first_turn_knows_of_all(&busy, said_in_order,
		G_N_ELEMENTS(said_in_order));

	busy_helper_teardown(&busy);
}

static void
helper_took_into_its_turn(BusyHelper *busy, const gchar *room,
                          JsonObject *delivery)
{
	JsonObject *steered = json_object_new();

	json_object_set_string_member(steered, "room_id", room);
	json_object_set_string_member(steered, "message_id",
		json_object_get_string_member(delivery, "message_id"));
	json_object_set_string_member(steered, "outcome", "delivered");
	json_object_set_boolean_member(steered, "asked", TRUE);
	send_frame(&busy->helper, "chat.steered", steered);
}

/* Each of @texts came by itself, was steered, and @room's turn took it. */
static void
assert_steered_into_the_turn(BusyHelper *busy, ClawtTask *task,
                             const gchar *room, const gchar *const *texts,
                             guint n_texts)
{
	g_autoptr(GPtrArray) deliveries = handed_about(busy, task);
	ClawtMailbox *mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(
		busy->fixture.daemon->agents, "helper"));
	guint turns_before_the_steers = clawt_mailbox_turn_count_open(mailbox) -
		n_texts;
	guint i;

	g_assert_cmpuint(deliveries->len, ==, n_texts);
	for (i = 0; i < n_texts; i++) {
		JsonObject *delivery = g_ptr_array_index(deliveries, i);

		g_assert_nonnull(strstr(json_object_get_string_member(delivery,
			"body"), texts[i]));
		g_assert_cmpstr(json_object_get_string_member(delivery, "room_id"),
			==, room);
		g_assert_true(asks_to_steer(delivery));
		helper_took_into_its_turn(busy, room, delivery);
	}

	turn(&busy->fixture, &busy->helper, room, FALSE);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==,
		turns_before_the_steers - 1);
}

static void
test_comments_on_the_running_task_are_steered(void)
{
	static const Setting defaults = { NULL };
	BusyHelper busy = { 0 };
	guint i;

	busy_helper_setup(&busy, &defaults);
	for (i = 0; i < G_N_ELEMENTS(COMMENTS); i++)
		chief_comments(&busy, busy.running, COMMENTS[i]);
	assert_steered_into_the_turn(&busy, busy.running, busy.running_room,
		COMMENTS, G_N_ELEMENTS(COMMENTS));

	busy_helper_teardown(&busy);
}

static void
test_comments_in_the_tasks_own_room_do_not_wait(void)
{
	static const Setting own_room = {
		.delegated_with = ",\"thread\":\"new\""
	};
	BusyHelper busy = { 0 };
	g_autoptr(GPtrArray) at_once = NULL;
	guint i;

	busy_helper_setup(&busy, &own_room);
	g_assert_cmpstr(busy.waiting_room, !=, busy.running_room);

	chief_comments(&busy, busy.waiting, COMMENTS[0]);
	at_once = handed_about(&busy, busy.waiting);
	g_assert_cmpuint(at_once->len, ==, 1);
	g_assert_cmpstr(json_object_get_string_member(
		g_ptr_array_index(at_once, 0), "room_id"), ==, busy.waiting_room);
	g_assert_false(asks_to_steer(g_ptr_array_index(at_once, 0)));

	turn(&busy.fixture, &busy.helper, busy.waiting_room, TRUE);
	for (i = 1; i < G_N_ELEMENTS(COMMENTS); i++)
		chief_comments(&busy, busy.waiting, COMMENTS[i]);
	assert_steered_into_the_turn(&busy, busy.waiting, busy.waiting_room,
		COMMENTS + 1, G_N_ELEMENTS(COMMENTS) - 1);

	busy_helper_teardown(&busy);
}

/* ── How what waits about a task is handed over ───────────────────── */

static const Setting DEFAULTS = { NULL };

static ClawtAgent *
helper_agent(BusyHelper *busy)
{
	return clawt_agent_manager_get(busy->fixture.daemon->agents, "helper");
}

static ClawtMailbox *
helper_mailbox(BusyHelper *busy)
{
	return clawt_agent_get_mailbox(helper_agent(busy));
}

/* The one delivery about @task since helper last looked. */
static JsonObject *
handed_once(BusyHelper *busy, ClawtTask *task)
{
	g_autoptr(GPtrArray) deliveries = handed_about(busy, task);

	g_assert_cmpuint(deliveries->len, ==, 1);
	return json_object_ref(g_ptr_array_index(deliveries, 0));
}

static void
assert_handed_nothing(BusyHelper *busy, ClawtTask *task)
{
	g_autoptr(GPtrArray) deliveries = handed_about(busy, task);

	g_assert_cmpuint(deliveries->len, ==, 0);
}

/* @delivery carries each of @texts once, in this order. */
static void
assert_in_order(JsonObject *delivery, const gchar *const *texts,
                guint n_texts)
{
	const gchar *at = json_object_get_string_member(delivery, "body");
	guint i;

	for (i = 0; i < n_texts; i++) {
		at = strstr(at, texts[i]);
		g_assert_nonnull(at);
		at += strlen(texts[i]);
		g_assert_null(strstr(at, texts[i]));
	}
}

/* The label of section @index, from 0, of a delivery with @count. */
static gchar *
section_label(JsonObject *delivery, guint index, guint count)
{
	g_auto(GStrv) labels = NULL;

	g_assert_cmpuint(clawt_merge_split(json_object_get_string_member(
		delivery, "body"), NULL, &labels, NULL), ==, count);
	return g_strdup(labels[index]);
}

static void
chief_comments_three_times(BusyHelper *busy, ClawtTask *task)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(COMMENTS); i++)
		chief_comments(busy, task, COMMENTS[i]);
}

/* The running turn does something, which a turn does once it can. */
static void
helper_acts(BusyHelper *busy, const gchar *room)
{
	JsonObject *step = json_object_new();

	json_object_set_string_member(step, "room_id", room);
	json_object_set_string_member(step, "sender", "helper");
	json_object_set_string_member(step, "kind", "tool");
	json_object_set_string_member(step, "text", "Read");
	send_frame(&busy->helper, "chat.step", step);
}

/*
 * The notes of a review and the comments written after them: one
 * delivery, the notes first although they are sent high, the last marked
 * as the newest, and every one of them read for its author.
 */
static void
test_waiting_in_the_order_written(void)
{
	static const Setting in_review = { .first_result_in_review = TRUE };
	const gchar *in_order[] = {
		REVIEW_NOTES, COMMENTS[0], COMMENTS[1], COMMENTS[2]
	};
	ClawtMailboxFilter unread = { CLAWT_MAILBOX_PENDING, 0, TRUE };
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) delivery = NULL;
	g_autoptr(GPtrArray) left = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *last = NULL;
	guint i;

	busy_helper_setup(&busy, &in_review);
	said = tool_ok(&busy.fixture, "chief", NULL, "clawtilla_task_review",
		g_strdup_printf("{\"task_id\":\"%s\",\"accept\":false,"
			"\"notes\":\"" REVIEW_NOTES "\"}",
			clawt_task_get_id(busy.waiting)));
	chief_comments_three_times(&busy, busy.waiting);
	assert_handed_nothing(&busy, busy.waiting);

	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	delivery = handed_once(&busy, busy.waiting);
	assert_in_order(delivery, in_order, G_N_ELEMENTS(in_order));
	first = section_label(delivery, 0, 4);
	last = section_label(delivery, 3, 4);
	g_assert_null(strstr(first, "newest"));
	g_assert_cmpstr(last, ==, "from 'chief', the newest");

	left = clawt_mailbox_list(helper_mailbox(&busy), &unread);
	g_assert_cmpuint(left->len, ==, 0);
	for (i = 0; i < G_N_ELEMENTS(in_order); i++) {
		g_autoptr(GPtrArray) items = handed_to(&busy.fixture, "helper",
			in_order[i]);

		g_assert_cmpuint(items->len, ==, 1);
		g_assert_cmpint(clawt_mailbox_item_get_state(
			g_ptr_array_index(items, 0)), ==, CLAWT_MAILBOX_ACKED);
	}

	busy_helper_teardown(&busy);
}

/* A task given during the turn, and what was said about it since. */
static void
test_waiting_task_and_its_comments(void)
{
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) delivery = NULL;
	g_autoptr(GPtrArray) items = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *label = NULL;
	ClawtTask *task;

	busy_helper_setup(&busy, &DEFAULTS);
	said = tool_ok(&busy.fixture, "chief", NULL, "clawtilla_delegate",
		g_strdup("{\"agent_id\":\"helper\",\"task\":\"Draw the logo.\"}"));
	items = handed_to(&busy.fixture, "helper", "Draw the logo.");
	g_assert_cmpuint(items->len, ==, 1);
	task = clawt_task_manager_get(busy.fixture.daemon->tasks,
		clawt_mailbox_item_get_task_id(g_ptr_array_index(items, 0)));
	chief_comments_three_times(&busy, task);
	assert_handed_nothing(&busy, task);

	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	delivery = handed_once(&busy, task);
	assert_in_order(delivery, COMMENTS, G_N_ELEMENTS(COMMENTS));
	label = section_label(delivery, 0, 4);
	g_assert_cmpstr(label, ==, "the task, from 'chief'");

	busy_helper_teardown(&busy);
}

/* With `steer: never` the running task's own comments wait as well. */
static void
test_waiting_on_the_running_task(void)
{
	static const Setting never = { .steer = "never" };
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) delivery = NULL;

	busy_helper_setup(&busy, &never);
	chief_comments_three_times(&busy, busy.running);
	assert_handed_nothing(&busy, busy.running);

	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	delivery = handed_once(&busy, busy.running);
	assert_in_order(delivery, COMMENTS, G_N_ELEMENTS(COMMENTS));

	busy_helper_teardown(&busy);
}

/*
 * What is over orchestration.max_message_bytes stays behind, the delivery
 * says so, and it is steered into the turn once that can take it.
 */
static void
test_waiting_over_the_size_limit(void)
{
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) delivery = NULL;
	g_autoptr(JsonObject) rest = NULL;
	g_autoptr(GPtrArray) items = NULL;
	g_autofree gchar *last = NULL;
	gsize size;

	busy_helper_setup(&busy, &DEFAULTS);
	chief_comments_three_times(&busy, busy.waiting);
	items = handed_to(&busy.fixture, "helper", COMMENTS[0]);
	size = strlen(clawt_mailbox_item_get_body(g_ptr_array_index(items, 0)));
	clawt_mailbox_router_set_max_message_bytes(busy.fixture.daemon->router,
		size * 2 + size / 2);

	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	delivery = handed_once(&busy, busy.waiting);
	assert_in_order(delivery, COMMENTS, 2);
	g_assert_null(strstr(json_object_get_string_member(delivery, "body"),
		COMMENTS[2]));
	g_assert_cmpuint(count_announced(delivery), ==, 1);
	last = section_label(delivery, 1, 2);
	g_assert_null(strstr(last, "newest"));

	turn(&busy.fixture, &busy.helper, busy.waiting_room, TRUE);
	assert_handed_nothing(&busy, busy.waiting);
	helper_acts(&busy, busy.waiting_room);
	rest = handed_once(&busy, busy.waiting);
	assert_in_order(rest, COMMENTS + 2, 1);
	g_assert_true(asks_to_steer(rest));

	busy_helper_teardown(&busy);
}

/* No more than CLAWT_MERGE_MAX_PARTS at once; the oldest go first. */
static void
test_waiting_over_the_part_limit(void)
{
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) delivery = NULL;
	guint i;

	busy_helper_setup(&busy, &DEFAULTS);
	for (i = 0; i < CLAWT_MERGE_MAX_PARTS + 2; i++) {
		g_autofree gchar *text = g_strdup_printf("Remark %c.", 'a' + i);
		g_autofree gchar *id = NULL;
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("chief",
			"helper", text);

		/* Into the mailbox: a pair may not say so much on its own. */
		clawt_mailbox_item_set_room(item, busy.waiting_room);
		clawt_mailbox_item_set_task_id(item,
			clawt_task_get_id(busy.waiting));
		id = clawt_mailbox_post(helper_mailbox(&busy), item, NULL);
		g_assert_nonnull(id);
	}

	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	delivery = handed_once(&busy, busy.waiting);
	g_assert_nonnull(strstr(json_object_get_string_member(delivery, "body"),
		"Remark a."));
	g_assert_null(strstr(json_object_get_string_member(delivery, "body"),
		"Remark q."));
	g_assert_cmpuint(count_announced(delivery), ==, 2);

	busy_helper_teardown(&busy);
}

/* Between a delivery and its turn nothing overtakes, or goes by itself. */
static void
test_waiting_for_a_turn_that_is_due(void)
{
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) first = NULL;
	g_autoptr(JsonObject) other = NULL;

	busy_helper_setup(&busy, &DEFAULTS);
	chief_comments(&busy, busy.waiting, COMMENTS[0]);
	chief_comments(&busy, busy.running, "Mind the gap.");
	first = handed_once(&busy, busy.running);
	g_assert_true(asks_to_steer(first));
	helper_took_into_its_turn(&busy, busy.running_room, first);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	g_clear_pointer(&first, json_object_unref);
	first = handed_once(&busy, busy.waiting);

	/* Its turn is due: the other task's words wait for that one's end. */
	chief_comments(&busy, busy.running, COMMENTS[1]);
	chief_comments(&busy, busy.running, COMMENTS[2]);
	assert_handed_nothing(&busy, busy.running);
	turn(&busy.fixture, &busy.helper, busy.waiting_room, TRUE);
	helper_acts(&busy, busy.waiting_room);
	assert_handed_nothing(&busy, busy.running);
	turn(&busy.fixture, &busy.helper, busy.waiting_room, FALSE);
	other = handed_once(&busy, busy.running);
	assert_in_order(other, COMMENTS + 1, 2);

	busy_helper_teardown(&busy);
}

/* A delivery no turn ever takes does not hold the rest for good. */
static void
test_a_due_turn_is_given_up(void)
{
	BusyHelper busy = { 0 };
	g_autoptr(GPtrArray) handed = NULL;
	ClawtAgent *agent;
	gint64 now;

	busy_helper_setup(&busy, &DEFAULTS);
	agent = helper_agent(&busy);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	chief_comments(&busy, busy.waiting, COMMENTS[0]);
	now = g_get_monotonic_time();
	g_assert_true(clawt_agent_has_turn_due_in(agent, busy.waiting_room, now,
		G_USEC_PER_SEC));
	g_assert_true(clawt_agent_has_turn_due_in(agent, NULL, now,
		G_USEC_PER_SEC));
	g_assert_false(clawt_agent_has_turn_due_in(agent, "dm:helper:worker",
		now, G_USEC_PER_SEC));
	g_assert_false(clawt_agent_has_turn_due_in(agent, busy.waiting_room,
		now + 2 * G_USEC_PER_SEC, G_USEC_PER_SEC));

	busy_helper_teardown(&busy);
}

/* A message about no task goes at once, and so does another room's. */
static void
test_other_messages_do_not_wait(void)
{
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) chat = NULL;
	g_autoptr(JsonObject) person = NULL;
	g_autoptr(GError) error = NULL;

	busy_helper_setup(&busy, &DEFAULTS);
	chief_comments(&busy, busy.waiting, COMMENTS[0]);
	g_assert_cmpint(clawt_mailbox_router_send_to(busy.fixture.daemon->router,
		"chief", "helper", "Are you well?", NULL, 0, &error), >, 0);
	g_assert_no_error(error);
	chat = link_expect_message(&busy.fixture, &busy.helper, "Are you well?");
	g_assert_nonnull(chat);

	g_assert_cmpint(clawt_daemon_task_comment(busy.fixture.daemon,
		clawt_task_get_id(busy.waiting), "user", "operator", NULL,
		"Ship it on Friday.", NULL, &error), >, 0);
	g_assert_no_error(error);
	person = link_expect_message(&busy.fixture, &busy.helper,
		"Ship it on Friday.");
	g_assert_nonnull(person);
	g_assert_cmpstr(json_object_get_string_member(person, "room_id"), !=,
		busy.waiting_room);

	busy_helper_teardown(&busy);
}

/* ── Every way a turn ends hands them over, once ─────────────────── */

typedef enum {
	ENDS_BY_ERROR,
	ENDS_BY_INTERRUPT,
	ENDS_WITH_ITS_TASK,
	ENDS_UNSEEN,
	ENDS_WITH_THE_LINK,
	ENDS_WITH_THE_DAEMON
} TurnEnd;

static gboolean
has_no_link(gpointer data)
{
	return clawt_agent_get_link(data) == NULL;
}

/* The link goes, which the daemon sees, and helper has a new one. */
static void
helper_dials_again(BusyHelper *busy)
{
	link_close(&busy->helper);
	g_assert_true(wait_until(&busy->fixture, has_no_link,
		helper_agent(busy)));
	memset(&busy->helper, 0, sizeof(busy->helper));
	link_open(&busy->fixture, &busy->helper, "helper");
}

static void
test_waiting_outlives_the_turn(gconstpointer data)
{
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) delivery = NULL;
	g_autoptr(JsonObject) again = NULL;
	g_autofree gchar *waiting = NULL;

	busy_helper_setup(&busy, &DEFAULTS);
	waiting = g_strdup(clawt_task_get_id(busy.waiting));
	chief_comments_three_times(&busy, busy.waiting);
	assert_handed_nothing(&busy, busy.waiting);

	switch ((TurnEnd)GPOINTER_TO_INT(data)) {
	case ENDS_BY_ERROR:
		link_end(&busy.helper, busy.running_room, "error");
		break;
	case ENDS_BY_INTERRUPT:
		clawt_daemon_turn_settle(busy.fixture.daemon, "helper");
		break;
	case ENDS_WITH_ITS_TASK:
		g_assert_cmpuint(clawt_task_manager_cancel(
			busy.fixture.daemon->tasks, clawt_task_get_id(busy.running),
			"Not needed.", "chief"), >, 0);
		assert_handed_nothing(&busy, busy.waiting);
		turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
		break;
	case ENDS_UNSEEN:
		clawt_agent_clear_typing(helper_agent(&busy));
		clawt_mailbox_router_sweep(busy.fixture.daemon->router);
		break;
	case ENDS_WITH_THE_LINK:
		clawt_agent_clear_typing(helper_agent(&busy));
		helper_dials_again(&busy);
		break;
	case ENDS_WITH_THE_DAEMON:
		/* Forgotten after the restart, which ends the read it had out. */
		link_close(&busy.helper);
		restart(&busy.fixture);
		memset(&busy.helper, 0, sizeof(busy.helper));
		link_open(&busy.fixture, &busy.helper, "helper");
		busy.waiting = clawt_task_manager_get(busy.fixture.daemon->tasks,
			waiting);
		g_assert_nonnull(busy.waiting);

		/* The turn that was cut is run again, and is waited for. */
		again = link_expect_message(&busy.fixture, &busy.helper,
			"Build the parser.");
		g_assert_nonnull(again);
		assert_handed_nothing(&busy, busy.waiting);
		turn(&busy.fixture, &busy.helper, busy.running_room, TRUE);
		turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
		break;
	}

	delivery = handed_once(&busy, busy.waiting);
	assert_in_order(delivery, COMMENTS, G_N_ELEMENTS(COMMENTS));
	turn(&busy.fixture, &busy.helper, busy.waiting_room, TRUE);
	turn(&busy.fixture, &busy.helper, busy.waiting_room, FALSE);
	clawt_mailbox_router_sweep(busy.fixture.daemon->router);
	assert_handed_nothing(&busy, busy.waiting);

	busy_helper_teardown(&busy);
}

/* A link that goes before the turn: the whole delivery, once more. */
static void
test_waiting_is_handed_over_again(void)
{
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) lost = NULL;
	g_autoptr(JsonObject) again = NULL;

	busy_helper_setup(&busy, &DEFAULTS);
	chief_comments_three_times(&busy, busy.waiting);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	lost = handed_once(&busy, busy.waiting);
	helper_dials_again(&busy);
	again = handed_once(&busy, busy.waiting);
	assert_in_order(again, COMMENTS, G_N_ELEMENTS(COMMENTS));

	busy_helper_teardown(&busy);
}

/* What waited about a task that ended is not handed over. */
static void
test_waiting_ends_with_its_task(void)
{
	BusyHelper busy = { 0 };

	busy_helper_setup(&busy, &DEFAULTS);
	chief_comments_three_times(&busy, busy.waiting);
	g_assert_cmpuint(clawt_task_manager_cancel(busy.fixture.daemon->tasks,
		clawt_task_get_id(busy.waiting), "Not needed.", "chief"), >, 0);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	assert_handed_nothing(&busy, busy.waiting);

	busy_helper_teardown(&busy);
}

/* helper, in its turn on the other task, ends the one comments wait about. */
static void
helper_completes_the_waiting_one(BusyHelper *busy)
{
	g_autofree gchar *said = tool_ok(&busy->fixture, "helper",
		busy->running_room, "clawtilla_task_complete", g_strdup_printf(
			"{\"task_id\":\"%s\",\"result\":\"Migrated.\"}",
			clawt_task_get_id(busy->waiting)));

	g_assert_nonnull(said);
	g_assert_cmpint(clawt_task_get_state(busy->waiting), ==,
		CLAWT_TASK_COMPLETED);
}

/*
 * chief comments on a task while helper's turn is on another one, and that
 * turn ends the task: the comments reach nobody, and chief is told so, once
 * (VENTURE #1145).  Its turn on that says nothing to anybody, and leaves the
 * task it has open itself as it was, stalled and all, although that is
 * worked on in the same conversation.
 */
static void
test_waiting_is_said_to_be_lost(void)
{
	BusyHelper busy = { 0 };
	Link chief = { 0 };
	g_autoptr(JsonObject) settled = NULL;
	g_autoptr(JsonObject) told = NULL;
	g_autoptr(GPtrArray) notices = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *own_id = NULL;
	ClawtDaemon *daemon;
	ClawtAgent *agent;
	ClawtTask *own;
	const gchar *room;
	guint queued;

	busy_helper_setup(&busy, &DEFAULTS);
	daemon = busy.fixture.daemon;
	room = busy.waiting_room;
	link_open(&busy.fixture, &chief, "chief");
	agent = clawt_agent_manager_get(daemon->agents, "chief");
	own = clawt_task_manager_create(daemon->tasks, "user", "chief",
		"Ship the release.", NULL, &error);
	g_assert_no_error(error);
	own_id = g_strdup(clawt_task_get_id(own));
	clawt_task_set_thread_room(own, room);
	clawt_task_manager_start(daemon->tasks, own_id);

	chief_comments_three_times(&busy, busy.waiting);
	helper_completes_the_waiting_one(&busy);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	assert_handed_nothing(&busy, busy.waiting);

	settled = link_expect_message(&busy.fixture, &chief, "is finished");
	g_assert_nonnull(settled);

	/* chief takes one turn at a time, and the first is on the result. */
	turn(&busy.fixture, &chief, room, TRUE);
	turn(&busy.fixture, &chief, room, FALSE);
	told = link_expect_message(&busy.fixture, &chief, "not read");
	g_assert_nonnull(told);
	g_assert_cmpstr(json_object_get_string_member(told, "room_id"), ==,
		room);
	g_assert_nonnull(strstr(json_object_get_string_member(told, "body"),
		clawt_task_get_id(busy.waiting)));
	g_assert_nonnull(strstr(json_object_get_string_member(told, "body"),
		"Your 3 messages"));

	/* The turn on the notice. */
	clawt_task_set_stuck_since(own, 42);
	g_hash_table_add(daemon->stuck_marked, g_strdup(own_id));
	queued = clawt_mailbox_depth(clawt_agent_get_mailbox(
		helper_agent(&busy)));
	turn(&busy.fixture, &chief, room, TRUE);
	g_assert_false(clawt_agent_get_turn_replies_in(agent, room));
	g_assert_cmpint(clawt_task_get_stuck_since(own), ==, 42);
	turn(&busy.fixture, &chief, room, FALSE);
	link_closes(&chief, room, busy.waiting, "Noted, thanks.");
	link_flush(&busy.fixture, &chief);

	g_assert_cmpint(clawt_task_get_state(own), ==, CLAWT_TASK_RUNNING);
	g_assert_null(clawt_task_get_progress_note(own));
	g_assert_null(clawt_task_get_result(own));
	assert_nothing_handed(&busy.fixture, "helper", "Noted, thanks.");
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(
		helper_agent(&busy))), ==, queued);
	assert_handed_nothing(&busy, busy.waiting);
	notices = handed_to(&busy.fixture, "chief", "not read");
	g_assert_cmpuint(notices->len, ==, 1);

	link_close(&chief);
	busy_helper_teardown(&busy);
}

/* One more about the same ended task, dropped by the next daemon. */
static void
test_told_once_over_a_restart(void)
{
	BusyHelper busy = { 0 };
	g_autoptr(GPtrArray) before = NULL;
	g_autoptr(GPtrArray) after = NULL;
	g_autoptr(GPtrArray) dead = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *waiting = NULL;
	LinkedWait gone = { &busy.fixture, "helper" };

	busy_helper_setup(&busy, &DEFAULTS);
	waiting = g_strdup(clawt_task_get_id(busy.waiting));
	chief_comments(&busy, busy.waiting, COMMENTS[0]);
	helper_completes_the_waiting_one(&busy);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	link_flush(&busy.fixture, &busy.helper);
	before = handed_to(&busy.fixture, "chief", "not read");
	g_assert_cmpuint(before->len, ==, 1);

	link_close(&busy.helper);
	g_assert_true(wait_until(&busy.fixture, is_unlinked, &gone));
	g_assert_cmpint(clawt_mailbox_router_send_to(
		busy.fixture.daemon->router, "chief", "helper", COMMENTS[1],
		waiting, 0, &error), ==, 1);
	g_assert_no_error(error);
	restart(&busy.fixture);
	memset(&busy.helper, 0, sizeof(busy.helper));
	link_open(&busy.fixture, &busy.helper, "helper");
	clawt_mailbox_router_drain(busy.fixture.daemon->router, "helper");

	dead = clawt_mailbox_dead_letters(clawt_agent_get_mailbox(
		helper_agent(&busy)));
	g_assert_cmpuint(dead->len, ==, 2);
	after = handed_to(&busy.fixture, "chief", "not read");
	g_assert_cmpuint(after->len, ==, 1);

	busy_helper_teardown(&busy);
}

/*
 * What waits to be passed on when the task ends, with nobody to take it:
 * its sender is told as well.
 */
static void
test_what_was_not_passed_on_is_said_to_be_lost(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autoptr(JsonObject) settled = NULL;
	g_autoptr(JsonObject) told = NULL;
	g_autofree gchar *said = NULL;
	ClawtMailbox *full;
	const gchar *chat;
	const gchar *room;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	full = clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture.daemon->agents, "helper"));
	chat = room_of(&fixture, "worker", "user");
	turn(&fixture, &worker, chat, TRUE);
	task = chief_queues(&fixture, "Build the parser.");
	said = tool_ok(&fixture, "chief", NULL, "clawtilla_message_agent",
		g_strdup("{\"agent_id\":\"worker\","
		         "\"body\":\"Mind the tabs.\"}"));
	clawt_mailbox_set_policy(full, 1, CLAWT_OVERFLOW_REJECT, 5, 60, 1, 0);
	chief_moves(&fixture, &chief, task);

	g_assert_cmpuint(clawt_task_manager_cancel(fixture.daemon->tasks,
		clawt_task_get_id(task), "Not needed.", "user"), >, 0);
	clawt_mailbox_router_sweep(fixture.daemon->router);

	settled = link_expect_message(&fixture, &chief, "was cancelled");
	g_assert_nonnull(settled);
	room = json_object_get_string_member(settled, "room_id");
	turn(&fixture, &chief, room, TRUE);
	turn(&fixture, &chief, room, FALSE);
	told = link_expect_message(&fixture, &chief, "not read");
	g_assert_nonnull(told);
	g_assert_nonnull(strstr(json_object_get_string_member(told, "body"),
		"Mind the tabs."));
	g_assert_nonnull(strstr(json_object_get_string_member(told, "body"),
		"send it to 'helper'"));
	assert_nothing_handed(&fixture, "helper", "Mind the tabs.");

	link_close(&chief);
	link_close(&worker);
	fixture_teardown(&fixture);
}

/* ── What the one turn is ─────────────────────────────────────────── */

static void
chief_writes(BusyHelper *busy, const gchar *text, gint depth,
             gboolean one_way)
{
	g_autoptr(ClawtMessage) message = clawt_message_new("helper", "chief",
		text);
	g_autoptr(GError) error = NULL;

	clawt_message_set_task_id(message, clawt_task_get_id(busy->waiting));
	clawt_message_set_depth(message, depth);
	clawt_message_set_one_way(message, one_way);
	clawt_message_set_invites_reply(message, !one_way);
	g_assert_cmpint(clawt_mailbox_router_send(busy->fixture.daemon->router,
		message, &error), >, 0);
	g_assert_no_error(error);
}

/* @data: whether a question is among the one-way notices. */
static void
test_waiting_makes_one_turn(gconstpointer data)
{
	gboolean asks = GPOINTER_TO_INT(data);
	BusyHelper busy = { 0 };
	g_autoptr(JsonObject) delivery = NULL;
	ClawtMailboxItem *input;
	ClawtAgent *agent;

	busy_helper_setup(&busy, &DEFAULTS);
	agent = helper_agent(&busy);
	chief_writes(&busy, "First.", 1, TRUE);
	chief_writes(&busy, "Second.", 3, !asks);
	chief_writes(&busy, "Third.", 2, TRUE);
	turn(&busy.fixture, &busy.helper, busy.running_room, FALSE);
	delivery = handed_once(&busy, busy.waiting);
	turn(&busy.fixture, &busy.helper, busy.waiting_room, TRUE);

	input = clawt_agent_get_turn_input_in(agent, busy.waiting_room);
	g_assert_nonnull(input);
	g_assert_cmpint(clawt_agent_get_hop_depth_in(agent, busy.waiting_room),
		==, 3);
	g_assert_cmpint(clawt_agent_get_turn_replies_in(agent,
		busy.waiting_room), ==, asks);
	g_assert_cmpint(clawt_mailbox_item_get_invites_reply(input), ==, asks);
	g_assert_cmpint(clawt_mailbox_item_get_one_way(input), ==, !asks);
	g_assert_cmpstr(clawt_agent_get_turn_task_id_in(agent,
		busy.waiting_room), ==, clawt_task_get_id(busy.waiting));
	g_assert_cmpstr(clawt_agent_get_turn_origin_in(agent,
		busy.waiting_room), ==, "chief");

	busy_helper_teardown(&busy);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/task-room/goes-with-the-task",
		test_the_room_goes_with_the_task);
	g_test_add_func("/task-room/a-running-turn-still-ends",
		test_a_turn_running_when_it_moved_still_ends);
	g_test_add_func("/task-room/cannot-go-out",
		test_a_notice_that_cannot_go_out_moves_nothing);
	g_test_add_func("/task-room/held", test_a_held_task_takes_its_room_along);
	g_test_add_func("/task-room/back-with-its-delegator",
		test_back_with_its_delegator_it_has_no_room);
	g_test_add_func("/task-room/held-too-deep",
		test_a_held_task_too_deep_stays_put);
	g_test_add_func("/task-room/not-to-the-reviewer",
		test_a_result_is_not_handed_to_its_reviewer);
	g_test_add_func("/task-room/queued-brief",
		test_a_brief_still_queued_is_withdrawn);
	g_test_add_func("/task-room/delivered-brief",
		test_a_brief_already_delivered_still_ends);
	g_test_add_func("/task-room/lost-brief",
		test_a_brief_the_link_lost_is_not_sent_again);
	g_test_add_data_func("/task-room/routine-brief", GINT_TO_POINTER(FALSE),
	                     test_a_routines_brief_is_withdrawn);
	g_test_add_data_func("/task-room/routine-brief-own-room",
	                     GINT_TO_POINTER(TRUE),
	                     test_a_routines_brief_is_withdrawn);
	g_test_add_data_func("/task-room/there-and-back/queued",
	                     GINT_TO_POINTER(FALSE),
	                     test_there_and_back_is_one_brief);
	g_test_add_data_func("/task-room/there-and-back/delivered",
	                     GINT_TO_POINTER(TRUE),
	                     test_there_and_back_is_one_brief);
	g_test_add_func("/task-room/there-and-back/briefed",
	                test_back_to_one_that_was_briefed);
	g_test_add_func("/task-room/handed-on-twice",
	                test_handed_on_twice_for_one_reason);
	g_test_add_func("/task-room/cannot-be-passed-on",
	                test_what_cannot_be_passed_on_waits);
	g_test_add_func("/task-room/cannot-be-passed-on-any-more",
	                test_what_was_not_passed_on_is_said_to_be_lost);
	g_test_add_data_func("/task-room/passed-on-after-a-restart/drain",
	                     GINT_TO_POINTER(FALSE),
	                     test_what_waits_to_be_passed_on_is_stored);
	g_test_add_data_func("/task-room/passed-on-after-a-restart/sweep",
	                     GINT_TO_POINTER(TRUE),
	                     test_what_waits_to_be_passed_on_is_stored);
	g_test_add_func("/task-room/passed-on-twice",
	                test_passed_on_twice_is_wrapped_once);
	g_test_add_data_func("/task-room/notice-for-nothing/elsewhere",
	                     GINT_TO_POINTER(TRUE),
	                     test_a_notice_for_nothing_is_taken_back);
	g_test_add_data_func("/task-room/notice-for-nothing/over",
	                     GINT_TO_POINTER(FALSE),
	                     test_a_notice_for_nothing_is_taken_back);
	g_test_add_data_func("/task-room/handed-over-again/stopped",
		GINT_TO_POINTER(AGAIN_STOPPED),
		test_taken_back_and_handed_over_again);
	g_test_add_data_func("/task-room/handed-over-again/retried",
		GINT_TO_POINTER(AGAIN_RETRIED),
		test_taken_back_and_handed_over_again);
	g_test_add_data_func("/task-room/handed-over-again/asked",
		GINT_TO_POINTER(AGAIN_ASKED),
		test_taken_back_and_handed_over_again);
	g_test_add_func("/task-room/told-otherwise",
		test_one_that_read_it_is_told_otherwise);
	g_test_add_func("/task-room/told-and-busy",
	                test_one_that_was_told_is_not_waited_for);
	g_test_add_func("/task-room/stop-inside-a-handoff",
	                test_a_stop_inside_a_handoff);
	g_test_add_data_func("/task-room/restart/before",
	                     GINT_TO_POINTER(CUT_BEFORE),
	                     test_a_restart_inside_a_handoff);
	g_test_add_data_func("/task-room/restart/told",
	                     GINT_TO_POINTER(CUT_TOLD),
	                     test_a_restart_inside_a_handoff);
	g_test_add_data_func("/task-room/restart/moved",
	                     GINT_TO_POINTER(CUT_MOVED),
	                     test_a_restart_inside_a_handoff);
	g_test_add_data_func("/task-room/restart/withdrawn",
	                     GINT_TO_POINTER(CUT_WITHDRAWN),
	                     test_a_restart_inside_a_handoff);
	g_test_add_func("/task-room/renamed", test_back_to_a_renamed_agent);
	g_test_add_func("/task-room/new-owner-removed",
	                test_the_new_owner_is_removed);
	g_test_add_func("/task-room/into-a-running-turn",
	                test_what_was_said_meets_a_running_turn);
	g_test_add_func("/task-room/burst", test_a_burst_of_releases_waits_its_turn);
	g_test_add_func("/task-room/answer", test_an_answer_to_the_assignee);
	g_test_add_func("/task-room/answer-in-thread",
		test_an_answer_into_the_task_room);
	g_test_add_data_func("/task-room/waiting-comments/default",
		&(const Setting){ NULL },
		test_comments_wait_together_or_are_announced);
	g_test_add_data_func("/task-room/waiting-comments/agent-mode",
		&(const Setting){ .routing_mode = "agent" },
		test_comments_wait_together_or_are_announced);
	g_test_add_data_func("/task-room/waiting-comments/steer-never",
		&(const Setting){ .steer = "never" },
		test_comments_wait_together_or_are_announced);
	g_test_add_func("/task-room/waiting-comments/with-review-notes",
		test_review_notes_wait_together_with_comments);
	g_test_add_func("/task-room/waiting-comments/"
		"control-on-the-running-task-are-steered",
		test_comments_on_the_running_task_are_steered);
	g_test_add_func("/task-room/waiting-comments/"
		"control-in-the-tasks-own-room-do-not-wait",
		test_comments_in_the_tasks_own_room_do_not_wait);
	g_test_add_func("/task-room/waiting-comments/in-the-order-written",
		test_waiting_in_the_order_written);
	g_test_add_func("/task-room/waiting-comments/a-task-and-its-comments",
		test_waiting_task_and_its_comments);
	g_test_add_func("/task-room/waiting-comments/steer-never-same-task",
		test_waiting_on_the_running_task);
	g_test_add_func("/task-room/waiting-comments/over-the-size-limit",
		test_waiting_over_the_size_limit);
	g_test_add_func("/task-room/waiting-comments/over-the-part-limit",
		test_waiting_over_the_part_limit);
	g_test_add_func("/task-room/waiting-comments/a-turn-is-due",
		test_waiting_for_a_turn_that_is_due);
	g_test_add_func("/task-room/waiting-comments/a-due-turn-is-given-up",
		test_a_due_turn_is_given_up);
	g_test_add_func("/task-room/waiting-comments/others-do-not-wait",
		test_other_messages_do_not_wait);
	g_test_add_data_func("/task-room/waiting-comments/ends/by-error",
		GINT_TO_POINTER(ENDS_BY_ERROR), test_waiting_outlives_the_turn);
	g_test_add_data_func("/task-room/waiting-comments/ends/by-interrupt",
		GINT_TO_POINTER(ENDS_BY_INTERRUPT), test_waiting_outlives_the_turn);
	g_test_add_data_func("/task-room/waiting-comments/ends/with-its-task",
		GINT_TO_POINTER(ENDS_WITH_ITS_TASK), test_waiting_outlives_the_turn);
	g_test_add_data_func("/task-room/waiting-comments/ends/unseen",
		GINT_TO_POINTER(ENDS_UNSEEN), test_waiting_outlives_the_turn);
	g_test_add_data_func("/task-room/waiting-comments/ends/with-the-link",
		GINT_TO_POINTER(ENDS_WITH_THE_LINK), test_waiting_outlives_the_turn);
	g_test_add_data_func("/task-room/waiting-comments/ends/with-the-daemon",
		GINT_TO_POINTER(ENDS_WITH_THE_DAEMON),
		test_waiting_outlives_the_turn);
	g_test_add_func("/task-room/waiting-comments/handed-over-again",
		test_waiting_is_handed_over_again);
	g_test_add_func("/task-room/waiting-comments/its-task-ended",
		test_waiting_ends_with_its_task);
	g_test_add_func("/task-room/waiting-comments/said-to-be-lost",
		test_waiting_is_said_to_be_lost);
	g_test_add_func("/task-room/waiting-comments/said-once-over-a-restart",
		test_told_once_over_a_restart);
	g_test_add_data_func("/task-room/waiting-comments/one-turn/asks",
		GINT_TO_POINTER(TRUE), test_waiting_makes_one_turn);
	g_test_add_data_func("/task-room/waiting-comments/one-turn/one-way",
		GINT_TO_POINTER(FALSE), test_waiting_makes_one_turn);

	return g_test_run();
}
