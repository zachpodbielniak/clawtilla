/*
 * clawt-test-call-daemon.h - A daemon, a caller and agents that are read
 * from a script
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Everything runs on the default context: the daemon, its client, the
 * agents' links, and either a real engine that hears letters
 * (clawt-test-call.h) or the test itself in the helper's place.
 */

#pragma once

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>

#include "clawt-test-util.h"
#include "clawt-test-call.h"
#include "clawt-store-writer.h"
#include "core/clawt-daemon-private.h"

#define TEST_ALL_FEATURES \
	"\"session_key\",\"steer\",\"reply_deltas\",\"turn_cancel\"," \
	"\"effort\",\"images\",\"keep_process\""

/* An agent's end of its link. */
typedef struct {
	const gchar       *id;
	GSocketConnection *connection;
	GSource           *source;
	GString           *pending;
	GPtrArray         *frames;   /* JsonObject, not looked at yet */
	guint              said;
} TestAgent;

typedef struct {
	gchar           *dir;
	gchar           *config_path;
	ClawtDaemon     *daemon;
	ClawtClient     *client;
	TestAgent        chief;
	TestAgent        kudu;
	GPtrArray       *events;     /* ClawtEvent: call.* and session.* */

	gboolean         by_hand;    /* the test is the helper */
	gboolean         warns;      /* its config is one that is warned about */
	ClawtCallEngine *engine;
	ClawtCallLine   *helper;
	GIOStream       *helper_media;
	GPtrArray       *notes;      /* JsonObject, what the helper was told */

	gchar           *call;
	gchar           *token;
	gchar           *room;
	TestCaller      *caller;
} TestDaemon;

G_GNUC_UNUSED static JsonObject *
test_json(const gchar *text)
{
	g_autoptr(GBytes) bytes = g_bytes_new(text, strlen(text));
	JsonObject *object = clawt_call_media_parse_json(bytes);

	g_assert_nonnull(object);
	return object;
}

/* ── The helper, by hand or not ──────────────────────────────────── */

static void
test_on_helper_frame(ClawtCallLine *line, guint kind, GBytes *payload,
                     gpointer user_data)
{
	TestDaemon *test = user_data;

	(void)line;
	if (kind == CLAWT_CALL_MEDIA_NOTE)
		g_ptr_array_add(test->notes, clawt_call_media_parse_json(payload));
}

static gboolean
test_start_helper(ClawtDaemon *daemon, GSocketConnection **notes,
                  GSocketConnection **media, GSubprocess **process,
                  gpointer user_data, GError **error)
{
	TestDaemon *test = user_data;
	g_autoptr(GIOStream) notes_helper = NULL;
	g_autoptr(GIOStream) media_helper = NULL;

	(void)daemon;
	(void)process;
	(void)error;

	clawt_test_call_pair((GIOStream **)notes, &notes_helper);
	clawt_test_call_pair((GIOStream **)media, &media_helper);
	if (!test->by_hand) {
		g_clear_object(&test->engine);
		test->engine = clawt_test_call_engine(notes_helper, media_helper);
		return TRUE;
	}
	if (test->helper != NULL) {
		g_signal_handlers_disconnect_by_data(test->helper, test);
		g_clear_object(&test->helper);
	}
	g_clear_object(&test->helper_media);
	test->helper_media = g_object_ref(media_helper);
	test->helper = clawt_call_line_new(notes_helper);
	g_signal_connect(test->helper, "frame",
	                 G_CALLBACK(test_on_helper_frame), test);
	clawt_call_line_start(test->helper, NULL);
	return TRUE;
}

/* The helper says @text, a note. */
G_GNUC_UNUSED static void
test_helper_says(TestDaemon *test, const gchar *text)
{
	g_autoptr(JsonObject) note = test_json(text);

	clawt_call_line_send(test->helper,
		clawt_call_media_json(CLAWT_CALL_MEDIA_NOTE, note));
}

/* The first note of @kind the helper was told, taken; %NULL for none. */
G_GNUC_UNUSED static JsonObject *
test_told(TestDaemon *test, const gchar *kind)
{
	guint i;

	for (i = 0; i < test->notes->len; i++) {
		JsonObject *note = g_ptr_array_index(test->notes, i);

		if (g_str_equal(json_object_get_string_member(note, "kind"), kind)) {
			json_object_ref(note);
			g_ptr_array_remove_index(test->notes, i);
			return note;
		}
	}
	return NULL;
}

/* ── An agent ────────────────────────────────────────────────────── */

static gboolean
test_agent_readable(GSocket *socket, GIOCondition condition, gpointer data)
{
	TestAgent *agent = data;
	gchar chunk[4096];
	gssize got;
	gchar *newline;

	(void)condition;
	got = g_socket_receive(socket, chunk, sizeof(chunk), NULL, NULL);
	if (got <= 0)
		return G_SOURCE_REMOVE;
	g_string_append_len(agent->pending, chunk, got);
	while ((newline = strchr(agent->pending->str, '\n')) != NULL) {
		*newline = '\0';
		g_ptr_array_add(agent->frames, test_json(agent->pending->str));
		g_string_erase(agent->pending, 0,
		               newline - agent->pending->str + 1);
	}
	return G_SOURCE_CONTINUE;
}

static void
test_agent_write(TestAgent *agent, const gchar *line)
{
	g_autofree gchar *whole = g_strconcat(line, "\n", NULL);
	g_autoptr(GError) error = NULL;

	g_assert_true(g_output_stream_write_all(g_io_stream_get_output_stream(
		G_IO_STREAM(agent->connection)), whole, strlen(whole), NULL, NULL,
		&error));
	g_assert_no_error(error);
}

/* The first frame of @kind, taken, its payload; %NULL for none. */
G_GNUC_UNUSED static JsonObject *
test_agent_got(TestAgent *agent, const gchar *kind)
{
	guint i;

	for (i = 0; i < agent->frames->len; i++) {
		JsonObject *frame = g_ptr_array_index(agent->frames, i);

		if (g_strcmp0(json_object_get_string_member_with_default(frame,
		              "kind", NULL), kind) == 0) {
			JsonObject *payload = json_object_has_member(frame, "payload")
				? json_object_ref(json_object_get_object_member(frame,
					"payload"))
				: json_object_new();

			g_ptr_array_remove_index(agent->frames, i);
			return payload;
		}
	}
	return NULL;
}

G_GNUC_UNUSED static void
test_agent_open(TestDaemon *test, TestAgent *agent, const gchar *id,
                const gchar *features)
{
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(JsonObject) welcome = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *socket = NULL;
	g_autofree gchar *hello = NULL;

	clawt_daemon_render_flush(test->daemon);
	state = clawt_config_agent_state_dir(
		clawt_daemon_get_config(test->daemon), id);
	path = g_build_filename(state, "token", NULL);
	g_assert_true(g_file_get_contents(path, &token, NULL, NULL));
	g_strstrip(token);
	socket = g_build_filename(test->dir, "state", "agents.sock", NULL);
	address = g_unix_socket_address_new(socket);
	agent->id = id;
	agent->frames = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	agent->pending = g_string_new(NULL);
	agent->connection = g_socket_client_connect(client,
		G_SOCKET_CONNECTABLE(address), NULL, &error);
	g_assert_no_error(error);
	agent->source = g_socket_create_source(
		g_socket_connection_get_socket(agent->connection), G_IO_IN, NULL);
	g_source_set_callback(agent->source,
		G_SOURCE_FUNC(test_agent_readable), agent, NULL);
	g_source_attach(agent->source, NULL);
	hello = g_strdup_printf("{\"v\":1,\"kind\":\"control.hello\","
		"\"payload\":{\"agent_id\":\"%s\",\"token\":\"%s\","
		"\"features\":[%s]}}", id, token, features);
	test_agent_write(agent, hello);
	clawt_test_call_wait((welcome = test_agent_got(agent,
	                      "control.welcome")) != NULL);
}

G_GNUC_UNUSED static void
test_agent_close(TestAgent *agent)
{
	if (agent->connection == NULL)
		return;
	g_source_destroy(agent->source);
	g_clear_pointer(&agent->source, g_source_unref);
	g_io_stream_close(G_IO_STREAM(agent->connection), NULL, NULL);
	g_clear_object(&agent->connection);
	g_string_free(agent->pending, TRUE);
	g_ptr_array_unref(agent->frames);
}

/* The next message the agent is given. */
#define test_agent_asked(agent) test_agent_asked_at(agent, __LINE__)
G_GNUC_UNUSED static JsonObject *
test_agent_asked_at(TestAgent *agent, guint line)
{
	JsonObject *message = NULL;

	g_test_message("line %u waits for %s to be asked", line, agent->id);
	clawt_test_call_wait((message = test_agent_got(agent,
	                      "chat.message_in")) != NULL);
	return message;
}

G_GNUC_UNUSED static void
test_agent_typing(TestAgent *agent, const gchar *room, gboolean typing)
{
	g_autofree gchar *line = g_strdup_printf("{\"v\":1,\"kind\":"
		"\"chat.typing\",\"payload\":{\"room_id\":\"%s\",\"typing\":%s}}",
		room, typing ? "true" : "false");

	test_agent_write(agent, line);
}

G_GNUC_UNUSED static void
test_agent_delta(TestAgent *agent, JsonObject *asked, const gchar *kind,
                 gint block, const gchar *text)
{
	g_autofree gchar *line = g_strdup_printf("{\"v\":1,\"kind\":"
		"\"chat.delta\",\"payload\":{\"room_id\":\"%s\","
		"\"message_id\":\"%s\",\"sender\":\"%s\",\"seq\":%u,"
		"\"kind\":\"%s\",\"block\":%d,\"text\":\"%s\"}}",
		json_object_get_string_member(asked, "room_id"),
		json_object_get_string_member(asked, "message_id"),
		agent->id, ++agent->said, kind, block, text);

	test_agent_write(agent, line);
}

G_GNUC_UNUSED static void
test_agent_reply(TestAgent *agent, const gchar *room, const gchar *body)
{
	g_autofree gchar *line = g_strdup_printf("{\"v\":1,\"kind\":"
		"\"chat.message_out\",\"payload\":{\"room_id\":\"%s\","
		"\"body\":\"%s\"}}", room, body);

	test_agent_write(agent, line);
}

/* A whole turn: @body, spoken as it is written when @live. */
G_GNUC_UNUSED static void
test_agent_answers(TestAgent *agent, JsonObject *asked, const gchar *body,
                   gboolean live)
{
	const gchar *room = json_object_get_string_member(asked, "room_id");

	test_agent_typing(agent, room, TRUE);
	if (live)
		test_agent_delta(agent, asked, "text", 0, body);
	test_agent_typing(agent, room, FALSE);
	test_agent_reply(agent, room, body);
}

/* ── The daemon and its client ───────────────────────────────────── */

static void
test_on_event(ClawtClient *client, ClawtEvent *event, gpointer user_data)
{
	(void)client;
	if (g_str_has_prefix(clawt_event_get_kind(event), "call.") ||
	    g_str_has_prefix(clawt_event_get_kind(event), "session."))
		g_ptr_array_add(((TestDaemon *)user_data)->events,
		                clawt_event_copy(event));
}

/* The last event of @kind whose @key is @value. */
G_GNUC_UNUSED static ClawtEvent *
test_event(TestDaemon *test, const gchar *kind, const gchar *key,
           const gchar *value)
{
	guint i;

	for (i = test->events->len; i > 0; i--) {
		ClawtEvent *event = g_ptr_array_index(test->events, i - 1);

		if (g_str_equal(clawt_event_get_kind(event), kind) &&
		    (key == NULL ||
		     g_strcmp0(clawt_event_get_detail(event, key), value) == 0))
			return event;
	}
	return NULL;
}

G_GNUC_UNUSED static guint
test_count_ended(TestDaemon *test)
{
	guint count = 0;
	guint i;

	for (i = 0; i < test->events->len; i++) {
		ClawtEvent *event = g_ptr_array_index(test->events, i);

		if (g_str_equal(clawt_event_get_kind(event), "call.changed") &&
		    g_strcmp0(clawt_event_get_detail(event, "state"), "ended") == 0)
			count++;
	}
	return count;
}

G_GNUC_UNUSED static ClawtClient *
test_connect(TestDaemon *test)
{
	g_autofree gchar *socket = g_build_filename(test->dir, "d.sock", NULL);
	ClawtClient *client = clawt_client_new(socket);
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_client_connect(client, &error));
	g_assert_no_error(error);
	return client;
}

/* @extra goes in as the calls section and what follows it. */
G_GNUC_UNUSED static void
test_daemon_start(TestDaemon *test, const gchar *extra)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;
	GLogLevelFlags fatal = 0;

	test->dir = g_dir_make_tmp("clawt-callsd-XXXXXX", NULL);
	test->config_path = g_build_filename(test->dir, "config.yaml", NULL);
	test->events = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_event_free);
	test->notes = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"  exchange_dir: \"%s/exchange\"\n"
		"  autostart: false\n"
		"%s",
		test->dir, test->dir, test->dir, test->dir, test->dir, test->dir,
		extra);
	g_assert_true(g_file_set_contents(test->config_path, yaml, -1, NULL));
	test->daemon = clawt_daemon_new(test->config_path,
	                                g_main_context_default());
	/* A daemon that starts says what is wrong with its file, aloud. */
	if (test->warns)
		fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	clawt_daemon_start(test->daemon, &error);
	if (test->warns) {
		g_log_set_always_fatal(fatal);
		g_assert_cmpuint(clawt_config_get_warnings(
			clawt_daemon_get_config(test->daemon))->len, >, 0);
	}
	g_assert_no_error(error);
	clawt_daemon_calls_set_start_func(test->daemon, test_start_helper, test);
	test->client = test_connect(test);
	g_signal_connect(test->client, "event", G_CALLBACK(test_on_event), test);
	g_assert_true(clawt_client_subscribe(test->client, 0, NULL, &error));
	g_assert_no_error(error);
}

/* A fleet of two whose speech is set up, at an address nothing dials. */
#define TEST_CALLS_SPEECH \
	"  hear:\n    service: openai\n    url: \"http://127.0.0.1:9/v1\"\n" \
	"  speak:\n    service: openai\n    url: \"http://127.0.0.1:9/v1\"\n"
#define TEST_CALLS_AGENTS \
	"agents:\n" \
	"  - id: chief\n    name: Chief\n    calls:\n      model: fast-one\n" \
	"      effort: low\n" \
	"  - id: kudu\n    name: Kudu\n"

G_GNUC_UNUSED static void
test_daemon_stop(TestDaemon *test)
{
	if (test->caller != NULL)
		g_clear_pointer(&test->caller, clawt_test_caller_free);
	test_agent_close(&test->chief);
	test_agent_close(&test->kudu);
	if (test->client != NULL)
		g_signal_handlers_disconnect_by_data(test->client, test);
	g_clear_object(&test->client);
	if (test->daemon != NULL) {
		clawt_daemon_stop(test->daemon);
		clawt_test_daemon_stopped();
	}
	g_clear_object(&test->daemon);
	g_clear_object(&test->engine);
	if (test->helper != NULL) {
		g_signal_handlers_disconnect_by_data(test->helper, test);
		clawt_call_line_close(test->helper, "done");
	}
	g_clear_object(&test->helper);
	g_clear_object(&test->helper_media);
	clawt_test_call_settle(30);
	g_ptr_array_unref(test->events);
	g_ptr_array_unref(test->notes);
	clawt_test_remove_tree(test->dir);
	g_free(test->dir);
	g_free(test->config_path);
	g_free(test->call);
	g_free(test->token);
	g_free(test->room);
	memset(test, 0, sizeof(*test));
}

/* What @client is answered: its payload, or %NULL with @error. */
G_GNUC_UNUSED static JsonObject *
test_request(ClawtClient *client, const gchar *kind, const gchar *payload,
             GError **error)
{
	g_autoptr(JsonObject) object = test_json(payload);
	JsonNode *node = json_node_init_object(json_node_alloc(), object);
	g_autoptr(JsonNode) reply = clawt_client_request(client, kind, node,
	                                                 error);
	JsonObject *answer;

	if (reply == NULL)
		return NULL;
	if (JSON_NODE_HOLDS_OBJECT(reply) &&
	    clawt_ipc_frame_is_error(reply)) {
		g_propagate_error(error, clawt_ipc_frame_to_error(reply));
		return NULL;
	}
	answer = json_object_has_member(json_node_get_object(reply), "payload")
		? clawt_ipc_frame_get_payload(reply) : json_node_get_object(reply);
	return json_object_ref(answer);
}

/* Calls @agent, and keeps what is needed to join. */
G_GNUC_UNUSED static void
test_call(TestDaemon *test, const gchar *agent)
{
	g_autofree gchar *payload = g_strdup_printf("{\"agent\":\"%s\"}", agent);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) answer = test_request(test->client, "call.start",
	                                            payload, &error);

	g_assert_no_error(error);
	g_free(test->call);
	g_free(test->token);
	g_free(test->room);
	test->call = g_strdup(json_object_get_string_member(answer, "call"));
	test->token = g_strdup(json_object_get_string_member(answer, "token"));
	test->room = g_strdup(json_object_get_string_member(answer, "room"));
}

typedef struct {
	GIOStream *stream;
	GBytes    *first;
	GError    *error;
	gboolean   done;
} TestOpened;

static void
test_on_opened(GObject *source, GAsyncResult *result, gpointer user_data)
{
	TestOpened *opened = user_data;

	opened->stream = clawt_client_open_media_finish(CLAWT_CLIENT(source),
		result, &opened->first, &opened->error);
	opened->done = TRUE;
}

/* The caller's sound connects. */
G_GNUC_UNUSED static void
test_join(TestDaemon *test)
{
	TestOpened opened = { 0 };

	clawt_client_open_media_async(test->client, test->call, test->token,
	                              NULL, test_on_opened, &opened);
	clawt_test_call_wait(opened.done);
	g_assert_no_error(opened.error);
	g_clear_pointer(&test->caller, clawt_test_caller_free);
	test->caller = g_new0(TestCaller, 1);
	test->caller->heard = g_string_new(NULL);
	test->caller->line = clawt_call_line_new(opened.stream);
	g_signal_connect(test->caller->line, "frame",
	                 G_CALLBACK(clawt_test_caller_frame), test->caller);
	g_signal_connect(test->caller->line, "closed",
	                 G_CALLBACK(clawt_test_caller_closed), test->caller);
	clawt_call_line_start(test->caller->line, opened.first);
	g_clear_object(&opened.stream);
	g_clear_pointer(&opened.first, g_bytes_unref);
}

/* The body of the last message in the chat with @agent. */
G_GNUC_UNUSED static gchar *
test_chat_last(TestDaemon *test, const gchar *agent)
{
	ClawtRoom *room = clawt_room_manager_get_direct(test->daemon->rooms,
	                                                "user", agent);
	g_autoptr(GPtrArray) messages = clawt_room_get_history(room, 1);

	return messages->len == 0 ? NULL
		: g_strdup(clawt_message_get_body(g_ptr_array_index(messages, 0)));
}
