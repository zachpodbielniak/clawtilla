/*
 * test-capped-turn.c - A turn whose Stop hook refused every draft
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #975.  With `model.refused_drafts: drop`, a Stop hook that
 * never accepts ends the turn with nothing to send, and whoever was
 * waiting never heard.  libreclaw says so on the chat.typing frame that
 * ends the turn (`ended: "stop_hook_capped"`), and the daemon tells:
 *
 *   - the person in the operator's chat, with one notice of its own;
 *   - the agent that asked, once, where an answer would have gone;
 *   - a task's delegator, by failing the task -- never by completing it
 *     on an empty result.
 *
 * Every agent is a real link on the daemon's agent socket, writing the
 * frames libreclaw writes, so the member is read off the wire here.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

/* The notice, for the agent every test here caps. */
#define SAID "'worker' finished without an answer because its Stop hook " \
	"refused every draft."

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
	GPtrArray    *notified;    /* gchar*: what a person was pushed */
} Fixture;

static void
on_notified(ClawtDaemon *daemon, ClawtNotification *notification,
            gpointer user_data)
{
	Fixture *fixture = user_data;

	(void)daemon;
	g_ptr_array_add(fixture->notified, g_strdup(notification->body));
}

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

	fixture->dir = g_dir_make_tmp("clawt-capped-XXXXXX", NULL);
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

	fixture->notified = g_ptr_array_new_with_free_func(g_free);
	fixture->daemon->notify_sink = on_notified;
	fixture->daemon->notify_sink_data = fixture;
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
	g_clear_pointer(&fixture->notified, g_ptr_array_unref);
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

/* The operator writes to worker, whose link receives it. */
static const gchar *
operator_asks(Fixture *fixture, Link *worker, const gchar *what)
{
	const gchar *chat = room_of(fixture, "worker", "user");
	g_autoptr(ClawtMessage) message = clawt_message_new(chat, "user", what);
	g_autoptr(JsonObject) in = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(clawt_mailbox_router_send(fixture->daemon->router,
		message, &error), ==, 1);
	g_assert_no_error(error);
	in = link_expect_message(fixture, worker, what);
	g_assert_nonnull(in);

	return chat;
}

/*
 * chief, in a turn of its operator's chat, asks worker something, and
 * worker's turn on it begins.  Returns the pair's room.
 */
static const gchar *
chief_asks(Fixture *fixture, Link *chief, Link *worker)
{
	const gchar *chat = room_of(fixture, "chief", "user");
	const gchar *pair = room_of(fixture, "chief", "worker");
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents,
		"chief");
	g_autoptr(JsonObject) in = NULL;
	g_autofree gchar *said = NULL;
	gboolean is_error = TRUE;

	clawt_agent_deliver_turn(agent, chat, 0, TRUE, "user", NULL);
	link_typing(chief, chat, TRUE);
	link_flush(fixture, worker);
	while (!clawt_agent_is_typing_in(agent, chat))
		g_main_context_iteration(fixture->context, TRUE);
	said = call_tool(fixture, "chief", chat, "clawtilla_message_agent",
		"{\"agent_id\":\"worker\",\"body\":\"Is the build green?\"}",
		&is_error);
	g_assert_false(is_error);
	link_end(chief, chat, NULL);
	link_says(chief, chat, "I have asked the worker.");
	wait_for_said(fixture, chat, "chief", "I have asked the worker.");

	in = link_expect_message(fixture, worker, "Is the build green?");
	g_assert_nonnull(in);
	link_typing(worker, pair, TRUE);

	return pair;
}

/* ── The tests ───────────────────────────────────────────────────── */

/*
 * A person asked: one notice in the chat, clawtilla's own, that wakes
 * nobody -- and one push, as the answer would have been.  The frame
 * repeated for a turn already over says nothing more.
 */
static void
test_a_person_is_told_once(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	const gchar *chat;
	g_autoptr(GPtrArray) handed = NULL;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &worker, "worker");
	chat = operator_asks(&fixture, &worker, "What does it cost?");

	link_typing(&worker, chat, TRUE);
	link_end(&worker, chat, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	wait_for_said(&fixture, chat, CLAWT_SYSTEM_SENDER, SAID);
	g_assert_cmpuint(fixture.notified->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(fixture.notified, 0), ==, SAID);

	link_end(&worker, chat, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	link_flush(&fixture, &worker);
	g_assert_cmpuint(count_said(&fixture, chat, CLAWT_SYSTEM_SENDER, ""),
		==, 1);

	handed = handed_to(&fixture, "worker", "finished without");
	g_assert_cmpuint(handed->len, ==, 0);

	link_close(&worker);
	fixture_teardown(&fixture);
}

/*
 * What the agent said before a tool call was already shown, as a step.
 * It was not the answer, so the notice still comes -- after it, and
 * without its words.
 */
static void
test_after_an_earlier_part(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	const gchar *chat;
	JsonObject *step;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &worker, "worker");
	chat = operator_asks(&fixture, &worker, "What does it cost?");

	link_typing(&worker, chat, TRUE);
	step = json_object_new();
	json_object_set_string_member(step, "room_id", chat);
	json_object_set_string_member(step, "kind", "text");
	json_object_set_string_member(step, "text", "Looking at the prices.");
	send_frame(&worker, "chat.step", step);
	link_end(&worker, chat, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	link_flush(&fixture, &worker);

	g_assert_cmpuint(count_said(&fixture, chat, CLAWT_SYSTEM_SENDER, ""),
		==, 1);
	g_assert_cmpuint(count_said(&fixture, chat, CLAWT_SYSTEM_SENDER, SAID),
		==, 1);
	g_assert_cmpuint(count_said(&fixture, chat, CLAWT_SYSTEM_SENDER,
		"Looking"), ==, 0);

	link_close(&worker);
	fixture_teardown(&fixture);
}

/*
 * Every other end is as it was: no member (`keep`, a turn that answered,
 * an older libreclaw), a word this daemon does not know, a member that
 * is not a string, and one on a frame that does not end a turn.
 */
static void
test_other_ends_say_nothing(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	const gchar *chat;
	JsonObject *payload;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &worker, "worker");
	chat = operator_asks(&fixture, &worker, "What does it cost?");

	link_typing(&worker, chat, TRUE);
	link_end(&worker, chat, NULL);

	link_typing(&worker, chat, TRUE);
	link_end(&worker, chat, "something_newer");

	link_typing(&worker, chat, TRUE);
	payload = json_object_new();
	json_object_set_string_member(payload, "room_id", chat);
	json_object_set_boolean_member(payload, "typing", FALSE);
	json_object_set_boolean_member(payload, "ended", TRUE);
	send_frame(&worker, "chat.typing", payload);

	payload = json_object_new();
	json_object_set_string_member(payload, "room_id", chat);
	json_object_set_boolean_member(payload, "typing", TRUE);
	json_object_set_string_member(payload, "ended",
		CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	send_frame(&worker, "chat.typing", payload);
	link_end(&worker, chat, NULL);

	link_flush(&fixture, &worker);
	g_assert_cmpuint(count_said(&fixture, chat, CLAWT_SYSTEM_SENDER, ""),
		==, 0);

	link_close(&worker);
	fixture_teardown(&fixture);
}

/*
 * An agent asked: it is told once, in the conversation it asked from, in
 * clawtilla's words and not as "worker answered", with nothing invited
 * back, at the depth the answer would have had.
 */
static void
test_an_asking_agent_is_told_once(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	const gchar *chat;
	const gchar *pair;
	g_autoptr(GPtrArray) handed = NULL;
	ClawtMailboxItem *item;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	chat = room_of(&fixture, "chief", "user");
	pair = chief_asks(&fixture, &chief, &worker);

	link_end(&worker, pair, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	link_end(&worker, pair, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	link_flush(&fixture, &worker);

	handed = handed_to(&fixture, "chief", "");
	g_assert_cmpuint(handed->len, ==, 1);
	item = g_ptr_array_index(handed, 0);
	g_assert_cmpstr(clawt_mailbox_item_get_room(item), ==, chat);
	g_assert_cmpstr(clawt_mailbox_item_get_from(item), ==,
		CLAWT_SYSTEM_SENDER);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(item), SAID));
	g_assert_null(strstr(clawt_mailbox_item_get_body(item),
		"has answered"));
	g_assert_false(clawt_mailbox_item_get_invites_reply(item));
	g_assert_cmpint(clawt_mailbox_item_get_depth(item), ==, 2);

	/* On the record where they talk, and where it was asked from. */
	g_assert_cmpuint(count_said(&fixture, pair, CLAWT_SYSTEM_SENDER, SAID),
		==, 1);
	g_assert_cmpuint(count_said(&fixture, chat, CLAWT_SYSTEM_SENDER, SAID),
		==, 1);
	g_assert_cmpuint(count_said(&fixture, chat, CLAWT_SYSTEM_SENDER,
		"answered:"), ==, 0);

	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/* With no conversation to hand it to, it is told in the pair's room. */
static void
test_an_asking_agent_in_the_pair_room(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	const gchar *pair;
	g_autoptr(GPtrArray) handed = NULL;
	ClawtMailboxItem *item;

	fixture_setup(&fixture, "  answer_in_request_room: false\n");
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	pair = chief_asks(&fixture, &chief, &worker);

	link_end(&worker, pair, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	link_flush(&fixture, &worker);

	handed = handed_to(&fixture, "chief", "");
	g_assert_cmpuint(handed->len, ==, 1);
	item = g_ptr_array_index(handed, 0);
	g_assert_cmpstr(clawt_mailbox_item_get_room(item), ==, pair);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(item), SAID));
	g_assert_false(clawt_mailbox_item_get_invites_reply(item));
	g_assert_cmpuint(count_said(&fixture, pair, CLAWT_SYSTEM_SENDER, SAID),
		==, 1);

	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * The agent had already answered, with clawtilla_message_agent: what the
 * hook then refused was a sign-off nobody was waiting for.
 */
static void
test_an_answer_already_given(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	const gchar *pair;
	g_autoptr(GPtrArray) handed = NULL;
	g_autofree gchar *said = NULL;
	gboolean is_error = TRUE;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	pair = chief_asks(&fixture, &chief, &worker);
	link_flush(&fixture, &worker);

	said = call_tool(&fixture, "worker", pair, "clawtilla_message_agent",
		"{\"agent_id\":\"chief\",\"body\":\"Green.\"}", &is_error);
	g_assert_false(is_error);
	link_end(&worker, pair, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	link_flush(&fixture, &worker);

	handed = handed_to(&fixture, "chief", "");
	g_assert_cmpuint(handed->len, ==, 1);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(handed, 0)), "Green."));
	g_assert_cmpuint(count_said(&fixture, pair, CLAWT_SYSTEM_SENDER, SAID),
		==, 0);

	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * Two rooms at once: the turn that was refused is the one in the room
 * the frame names.  The other goes on, and its answer arrives.
 */
static void
test_only_the_room_it_names(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	const gchar *chat;
	const gchar *pair;
	g_autoptr(GPtrArray) handed = NULL;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	pair = chief_asks(&fixture, &chief, &worker);

	/*
	 * And a turn for the operator beside it.  Put on the agent directly:
	 * the daemon would hold the message until the first turn ends, and a
	 * libreclaw that took both at once is what is being tested.
	 */
	chat = room_of(&fixture, "worker", "user");
	clawt_agent_deliver_turn(clawt_agent_manager_get(
		fixture.daemon->agents, "worker"), chat, 0, TRUE, "user", NULL);

	link_typing(&worker, chat, TRUE);
	link_end(&worker, chat, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	wait_for_said(&fixture, chat, CLAWT_SYSTEM_SENDER, SAID);
	g_assert_cmpuint(count_said(&fixture, pair, CLAWT_SYSTEM_SENDER, ""),
		==, 0);

	link_end(&worker, pair, NULL);
	link_says(&worker, pair, "Green.");
	wait_for_said(&fixture, pair, "worker", "Green.");

	handed = handed_to(&fixture, "chief", "");
	g_assert_cmpuint(handed->len, ==, 1);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(handed, 0)), "Green."));

	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/*
 * A delegated task: it fails, with the reason and no result, and the
 * settle notice is the one thing its delegator is told.
 */
static void
test_a_task_fails(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	g_autoptr(GPtrArray) handed = NULL;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");

	task = chief_delegates(&fixture, &worker, "Survey the mounts", NULL,
		&room);
	link_typing(&worker, room, TRUE);
	link_end(&worker, room, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	wait_for_state(&fixture, task, CLAWT_TASK_FAILED);
	link_flush(&fixture, &worker);

	g_assert_null(clawt_task_get_result(task));
	g_assert_false(clawt_task_get_result_inferred(task));
	g_assert_cmpstr(clawt_task_get_reason(task), ==, SAID);

	handed = handed_to(&fixture, "chief", "Stop hook");
	g_assert_cmpuint(handed->len, ==, 1);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(handed, 0)), "failed"));
	g_assert_false(clawt_mailbox_item_get_invites_reply(
		g_ptr_array_index(handed, 0)));

	/* Said once in the room of the turn, whoever's notice says it. */
	g_assert_cmpuint(count_said(&fixture, room, CLAWT_SYSTEM_SENDER,
		"Stop hook"), ==, 1);

	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

/* The operator's task: nobody gets a settle notice, so the room says it. */
static void
test_an_operators_task_fails(void)
{
	Fixture fixture = { 0 };
	Link worker = { 0 };
	g_autofree gchar *room = NULL;
	ClawtTask *task;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &worker, "worker");

	task = operator_delegates(&fixture, &worker, "Tidy the backups", &room);
	link_typing(&worker, room, TRUE);
	link_end(&worker, room, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	wait_for_state(&fixture, task, CLAWT_TASK_FAILED);
	link_flush(&fixture, &worker);

	g_assert_null(clawt_task_get_result(task));
	g_assert_cmpuint(count_said(&fixture, room, CLAWT_SYSTEM_SENDER, SAID),
		==, 1);

	link_close(&worker);
	fixture_teardown(&fixture);
}

/*
 * Work handed on is still running: the task is not over, as it would not
 * be had the turn ended with words.
 */
static void
test_a_task_with_work_open_stays_open(void)
{
	Fixture fixture = { 0 };
	Link chief = { 0 };
	Link worker = { 0 };
	Link helper = { 0 };
	g_autofree gchar *room = NULL;
	g_autofree gchar *said = NULL;
	ClawtTask *task;
	gboolean is_error = TRUE;

	fixture_setup(&fixture, NULL);
	link_open(&fixture, &chief, "chief");
	link_open(&fixture, &worker, "worker");
	link_open(&fixture, &helper, "helper");

	task = chief_delegates(&fixture, &worker, "Ship the release", NULL,
		&room);
	link_typing(&worker, room, TRUE);
	wait_for_state(&fixture, task, CLAWT_TASK_RUNNING);
	said = call_tool(&fixture, "worker", room, "clawtilla_delegate",
		"{\"agent_id\":\"helper\",\"task\":\"Write the release notes\"}",
		&is_error);
	g_assert_false(is_error);

	link_end(&worker, room, CLAWT_LINK_ENDED_STOP_HOOK_CAPPED);
	wait_for_said(&fixture, room, CLAWT_SYSTEM_SENDER, SAID);
	g_assert_true(clawt_task_state_is_active(clawt_task_get_state(task)));
	g_assert_null(clawt_task_get_result(task));
	g_assert_cmpstr(clawt_task_get_progress_note(task), ==, SAID);

	link_close(&helper);
	link_close(&worker);
	link_close(&chief);
	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/capped-turn/a-person-is-told-once",
		test_a_person_is_told_once);
	g_test_add_func("/capped-turn/after-an-earlier-part",
		test_after_an_earlier_part);
	g_test_add_func("/capped-turn/other-ends-say-nothing",
		test_other_ends_say_nothing);
	g_test_add_func("/capped-turn/an-asking-agent-is-told-once",
		test_an_asking_agent_is_told_once);
	g_test_add_func("/capped-turn/an-asking-agent-in-the-pair-room",
		test_an_asking_agent_in_the_pair_room);
	g_test_add_func("/capped-turn/an-answer-already-given",
		test_an_answer_already_given);
	g_test_add_func("/capped-turn/only-the-room-it-names",
		test_only_the_room_it_names);
	g_test_add_func("/capped-turn/a-task-fails", test_a_task_fails);
	g_test_add_func("/capped-turn/an-operators-task-fails",
		test_an_operators_task_fails);
	g_test_add_func("/capped-turn/a-task-with-work-open-stays-open",
		test_a_task_with_work_open_stays_open);

	return g_test_run();
}
