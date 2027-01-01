/*
 * test-point-session.c - Point and Chat's conversation, against a daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * ClawtPointSession (src/point/clawt-point-session.c) driven against a
 * real daemon over a real client connection, with a fleet whose chief is
 * stopped -- so the mailbox holds what was sent and the room's history
 * says exactly what the agent will read:
 *
 *  - the default recipient is the first chief, and the picker sends to
 *    anybody else;
 *  - a work item is the instruction verbatim, the person's words, the
 *    pointed context and the picture -- uploaded with attachment.put and
 *    named in the message -- and nothing creates a task;
 *  - a follow-up is the text alone, and a new recipient gets the context
 *    again;
 *  - with pictures off nothing is uploaded and nothing claims a picture;
 *  - the answer is the agent's message in its room, once, and its steps
 *    are the status line; nothing else moves the bubble.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-gst.h"
#include "clawt-test-util.h"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	GMainContext *context;
	ClawtDaemon  *daemon;
	ClawtClient  *client;
} Fixture;

static void
fixture_setup(Fixture *f)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *socket_path = NULL;
	g_autoptr(GError) error = NULL;

	memset(f, 0, sizeof *f);
	f->dir = g_dir_make_tmp("clawt-point-session-XXXXXX", NULL);
	f->config_path = g_build_filename(f->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"agents:\n"
		"  - id: scout\n"
		"    name: Scout\n"
		"  - id: chief\n"
		"    name: Chief\n"
		"    chief_of_staff: true\n",
		f->dir, f->dir, f->dir, f->dir, f->dir);
	g_assert_true(g_file_set_contents(f->config_path, yaml, -1, &error));

	f->context = g_main_context_new();
	g_main_context_push_thread_default(f->context);
	f->daemon = clawt_daemon_new(f->config_path, f->context);
	g_assert_true(clawt_daemon_start(f->daemon, &error));
	g_assert_no_error(error);

	socket_path = g_build_filename(f->dir, "daemon.sock", NULL);
	f->client = clawt_client_new(socket_path);
	g_assert_true(clawt_client_connect(f->client, &error));
	g_assert_no_error(error);
}

static void
fixture_teardown(Fixture *f)
{
	g_clear_object(&f->client);
	clawt_daemon_stop(f->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&f->daemon);
	while (g_main_context_iteration(f->context, FALSE))
		;
	g_main_context_pop_thread_default(f->context);
	g_main_context_unref(f->context);
	clawt_test_remove_tree(f->dir);
	g_free(f->dir);
	g_free(f->config_path);
}

/* agent.list handed to the session, as a client does. */
static ClawtPointSession *
session_for(Fixture *f, ClawtPointSettings *settings)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) reply = clawt_client_request(f->client, "agent.list",
	                                                 NULL, &error);
	JsonObject *o;
	ClawtPointSession *s;
	JsonNode *chief;

	g_assert_no_error(error);
	o = json_node_get_object(reply);
	chief = json_object_get_member(o, "chief_of_staff");
	s = clawt_point_session_new(f->client, settings);
	clawt_point_session_set_agents(s,
		json_object_get_array_member(o, "agents"),
		JSON_NODE_HOLDS_NULL(chief) ? NULL : json_node_get_string(chief));
	return s;
}

typedef struct {
	gboolean done;
	gboolean ok;
	GError  *error;
} Sent;

static void
on_sent(GObject *source, GAsyncResult *res, gpointer user_data)
{
	Sent *s = user_data;

	s->ok = clawt_point_session_send_finish(CLAWT_POINT_SESSION(source), res,
	                                        &s->error);
	s->done = TRUE;
}

static void
send_and_wait(Fixture *f, ClawtPointSession *s, ClawtPointMode mode,
              const gchar *text, gboolean expect_ok)
{
	Sent sent = { FALSE, FALSE, NULL };
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	clawt_point_session_send_async(s, mode, text, NULL, on_sent, &sent);
	while (!sent.done) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(f->context, TRUE);
	}
	if (expect_ok) {
		g_assert_no_error(sent.error);
		g_assert_true(sent.ok);
	} else {
		g_assert_false(sent.ok);
		g_assert_nonnull(sent.error);
		g_clear_error(&sent.error);
	}
}

/* The newest message the room holds, as the agent will read it. */
static gchar *
last_message(Fixture *f, const gchar *room)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) reply = NULL;
	JsonArray *messages;
	JsonObject *last;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "room");
	json_builder_add_string_value(b, room);
	json_builder_end_object(b);
	reply = clawt_client_request(f->client, "room.history",
	                             json_builder_get_root(b), &error);
	g_assert_no_error(error);
	messages = json_object_get_array_member(json_node_get_object(reply),
	                                        "messages");
	g_assert_cmpuint(json_array_get_length(messages), >, 0);
	last = json_array_get_object_element(messages,
	                                     json_array_get_length(messages) - 1);
	return g_strdup(json_object_get_string_member(last, "body"));
}

static ClawtPointContext *
pointed(void)
{
	ClawtPointContext *ctx = clawt_point_context_new(CLAWT_POINT_BACKEND_GOWL);
	g_autoptr(GBytes) rgba = g_bytes_new_take(g_malloc0(8 * 8 * 4), 8 * 8 * 4);
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GError) error = NULL;

	png = clawt_point_image_encode_png(rgba, 8, 8, &error);
	g_assert_no_error(error);
	clawt_point_context_set_app_id(ctx, "org.example.Editor");
	clawt_point_context_set_window_title(ctx, "README.org");
	clawt_point_context_set_target(ctx, CLAWT_POINT_TARGET_SELECTION);
	clawt_point_context_set_selected_text(ctx, "the dead link");
	clawt_point_context_set_image(ctx, png);
	return ctx;
}

/* The default recipient is the first chief; the picker sends anywhere. */
static void
test_recipient(
	void
){
	Fixture f;
	g_autoptr(ClawtPointSession) s = NULL;

	fixture_setup(&f);
	s = session_for(&f, NULL);
	g_assert_cmpstr(clawt_point_session_get_agent(s), ==, "chief");
	g_assert_cmpstr(clawt_point_session_get_agent_name(s), ==, "Chief");
	g_assert_nonnull(clawt_point_session_get_room(s));

	clawt_point_session_set_agent(s, "scout");
	g_assert_cmpstr(clawt_point_session_get_agent(s), ==, "scout");
	g_assert_cmpstr(clawt_point_session_get_agent_name(s), ==, "Scout");
	/* a stale pick falls back to the chief */
	clawt_point_session_set_agent(s, "gone");
	g_assert_cmpstr(clawt_point_session_get_agent(s), ==, "chief");
	g_clear_object(&s);
	fixture_teardown(&f);
}

/* A work item: the instruction verbatim, the words, the context, the
   picture uploaded and named -- and no task made by anybody but the
   agent. */
static void
test_work_item(
	void
){
	Fixture f;
	g_autoptr(ClawtPointSession) s = NULL;
	g_autoptr(ClawtPointContext) ctx = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *follow = NULL;
	g_autoptr(JsonNode) tasks = NULL;
	g_autoptr(GError) error = NULL;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;
	ctx = pointed();

	fixture_setup(&f);
	s = session_for(&f, NULL);
	clawt_point_session_set_context(s, ctx);
	send_and_wait(&f, s, CLAWT_POINT_MODE_WORK, "  fix this link  ", TRUE);

	g_assert_cmpint(clawt_point_session_get_state(s), ==,
	                CLAWT_POINT_SESSION_WAITING);
	/* the chief is stopped, and the status says the message waits */
	g_assert_nonnull(strstr(clawt_point_session_get_status(s), "held"));

	body = last_message(&f, clawt_point_session_get_room(s));
	g_assert_true(g_str_has_prefix(body,
	                               clawt_point_work_preamble_default()));
	g_assert_nonnull(strstr(body, "\n\nfix this link\n\n[Pointing: "));
	g_assert_nonnull(strstr(body, "the dead link"));
	g_assert_nonnull(strstr(body, "picture: attached as \"point-"));
	/* the attachment block names the uploaded file, by id */
	g_assert_nonnull(strstr(body, "clawt:"));
	g_assert_nonnull(strstr(body, ".png"));

	/* the bubble made no task: that is the agent's to do */
	tasks = clawt_client_request(f.client, "task.list", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
		json_node_get_object(tasks), "tasks")), ==, 0);

	/* a follow-up is the text alone */
	send_and_wait(&f, s, CLAWT_POINT_MODE_ASK, "and the other one?", TRUE);
	follow = last_message(&f, clawt_point_session_get_room(s));
	g_assert_cmpstr(follow, ==, "and the other one?");

	/* an empty follow-up is nothing to send */
	send_and_wait(&f, s, CLAWT_POINT_MODE_ASK, "   ", FALSE);
	g_assert_cmpuint(clawt_point_session_get_turn_count(s), ==, 2);

	g_clear_object(&s);
	fixture_teardown(&f);
}

/* Pictures off: nothing uploaded, nothing claims a picture. */
static void
test_image_off(
	void
){
	Fixture f;
	g_autoptr(ClawtPointSettings) settings = clawt_point_settings_new();
	g_autoptr(ClawtPointSession) s = NULL;
	g_autoptr(ClawtPointContext) ctx = NULL;
	g_autofree gchar *body = NULL;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;
	ctx = pointed();

	fixture_setup(&f);
	g_assert_true(clawt_point_settings_set_text(settings, "send_image",
	                                            "false", NULL));
	s = session_for(&f, settings);
	clawt_point_session_set_context(s, ctx);
	send_and_wait(&f, s, CLAWT_POINT_MODE_ASK, "what is this?", TRUE);
	body = last_message(&f, clawt_point_session_get_room(s));
	g_assert_true(g_str_has_prefix(body, "what is this?\n\n[Pointing: "));
	g_assert_null(strstr(body, "attached as"));
	g_assert_null(strstr(body, "clawt:"));
	g_assert_nonnull(strstr(body, "picture: taken but not sent"));
	g_clear_object(&s);
	fixture_teardown(&f);
}

/* A new recipient is a new conversation: the context goes again. */
static void
test_new_recipient_gets_the_context(
	void
){
	Fixture f;
	g_autoptr(ClawtPointSession) s = NULL;
	g_autoptr(ClawtPointContext) ctx = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;
	ctx = pointed();

	fixture_setup(&f);
	s = session_for(&f, NULL);
	clawt_point_session_set_context(s, ctx);
	send_and_wait(&f, s, CLAWT_POINT_MODE_ASK, "one", TRUE);
	first = last_message(&f, clawt_point_session_get_room(s));
	g_assert_nonnull(strstr(first, "[Pointing: "));

	clawt_point_session_set_agent(s, "scout");
	send_and_wait(&f, s, CLAWT_POINT_MODE_ASK, "two", TRUE);
	second = last_message(&f, clawt_point_session_get_room(s));
	g_assert_true(g_str_has_prefix(second, "two\n\n[Pointing: "));
	g_clear_object(&s);
	fixture_teardown(&f);
}

/* A turn.step event as daemon-step.c publishes one: the agent is the
   subject, the room a member. */
static ClawtEvent *
step_event(const gchar *agent, const gchar *room)
{
	ClawtEvent *e = clawt_event_new("turn.step", agent);

	clawt_event_set_detail(e, CLAWT_STEP_MEMBER_KIND, "tool");
	clawt_event_set_detail(e, CLAWT_STEP_MEMBER_ROOM, room);
	clawt_event_set_detail(e, CLAWT_STEP_MEMBER_TOOL, "Bash");
	clawt_event_set_detail(e, CLAWT_STEP_MEMBER_DETAIL, "ls -la");
	return e;
}

/* The answer and the status, from events, and nothing else. */
static void
test_events(
	void
){
	Fixture f;
	g_autoptr(ClawtPointSession) s = NULL;
	g_autoptr(ClawtPointContext) ctx = NULL;
	const gchar *room;
	gboolean from_user = TRUE;
	ClawtEvent *e;

	if (!CLAWT_TEST_HAS_PNGENC())
		return;
	ctx = pointed();

	fixture_setup(&f);
	s = session_for(&f, NULL);
	room = clawt_point_session_get_room(s);

	/* before any send, the agent's other words are not ours */
	e = clawt_event_new("message", room);
	clawt_event_set_detail(e, "from", "chief");
	clawt_event_set_detail(e, "body", "unrelated");
	g_assert_false(clawt_point_session_handle_event(s, e));
	clawt_event_free(e);

	clawt_point_session_set_context(s, ctx);
	send_and_wait(&f, s, CLAWT_POINT_MODE_WORK, NULL, TRUE);

	/* a step in the room is the status line */
	{
		ClawtEvent *se = step_event("chief", room);

		g_assert_true(clawt_point_session_handle_event(s, se));
		g_assert_nonnull(clawt_point_session_get_status(s));
		clawt_event_free(se);
	}
	/* a step in another room is not */
	{
		ClawtEvent *se = step_event("chief", "dm:chief:scout");

		g_assert_false(clawt_point_session_handle_event(s, se));
		clawt_event_free(se);
	}

	/* our own message coming back is not the answer */
	e = clawt_event_new("message", room);
	clawt_event_set_detail(e, "from", "user");
	clawt_event_set_detail(e, "id", "m0");
	clawt_event_set_detail(e, "body", "the work item");
	g_assert_false(clawt_point_session_handle_event(s, e));
	clawt_event_free(e);

	/* the agent's reply in its room is, once */
	e = clawt_event_new("message", room);
	clawt_event_set_detail(e, "from", "chief");
	clawt_event_set_detail(e, "id", "m1");
	clawt_event_set_detail(e, "body", "Logged as VENTURE #500; not started.");
	g_assert_true(clawt_point_session_handle_event(s, e));
	g_assert_false(clawt_point_session_handle_event(s, e));
	clawt_event_free(e);

	g_assert_cmpint(clawt_point_session_get_state(s), ==,
	                CLAWT_POINT_SESSION_COMPOSING);
	g_assert_null(clawt_point_session_get_status(s));
	g_assert_cmpuint(clawt_point_session_get_turn_count(s), ==, 2);
	g_assert_cmpstr(clawt_point_session_get_turn(s, 1, &from_user), ==,
	                "Logged as VENTURE #500; not started.");
	g_assert_false(from_user);

	/* another room's message from the same agent is not */
	e = clawt_event_new("message", "dm:chief:scout");
	clawt_event_set_detail(e, "from", "chief");
	clawt_event_set_detail(e, "id", "m2");
	clawt_event_set_detail(e, "body", "to scout");
	g_assert_false(clawt_point_session_handle_event(s, e));
	clawt_event_free(e);

	g_clear_object(&s);
	fixture_teardown(&f);
}

/* No fleet, nobody to send to. */
static void
test_no_agent(
	void
){
	Fixture f;
	g_autoptr(ClawtPointSession) s = NULL;

	fixture_setup(&f);
	s = clawt_point_session_new(f.client, NULL);
	clawt_point_session_set_agents(s, NULL, NULL);
	g_assert_null(clawt_point_session_get_agent(s));
	send_and_wait(&f, s, CLAWT_POINT_MODE_ASK, "hello", FALSE);
	g_assert_cmpstr(clawt_point_session_get_status(s), ==,
			"there is no agent to send to");
	g_clear_object(&s);
	fixture_teardown(&f);
}

/* Refused before anything is sent, and said where both clients look: the
   status line.  The first message goes on its way regardless. */
static void
test_a_refusal_is_said(
	void
){
	Fixture f;
	g_autoptr(ClawtPointSession) s = NULL;
	Sent first = { FALSE, FALSE, NULL };
	Sent second = { FALSE, FALSE, NULL };
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	fixture_setup(&f);
	s = session_for(&f, NULL);
	send_and_wait(&f, s, CLAWT_POINT_MODE_ASK, "  ", FALSE);
	g_assert_cmpstr(clawt_point_session_get_status(s), ==,
			"type a question first");

	clawt_point_session_send_async(s, CLAWT_POINT_MODE_ASK, "one", NULL,
				       on_sent, &first);
	clawt_point_session_send_async(s, CLAWT_POINT_MODE_ASK, "two", NULL,
				       on_sent, &second);
	g_assert_cmpint(clawt_point_session_get_state(s), ==,
			CLAWT_POINT_SESSION_SENDING);
	g_assert_cmpstr(clawt_point_session_get_status(s), ==,
			"the last message is still being sent");

	while (!first.done || !second.done) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(f.context, TRUE);
	}
	g_assert_no_error(first.error);
	g_assert_true(first.ok);
	g_assert_false(second.ok);
	g_clear_error(&second.error);
	g_clear_object(&s);
	fixture_teardown(&f);
}

/* The bubble draws its recipient's face from the same agent.list row
   the sidebar reads, member by member with the reader of its own kind:
   a picture flag that is a number is not a picture, a colour that is
   not a string is no colour, and a new recipient brings its own face
   rather than keeping the last one's. */
static void
test_recipient_face(
	void
){
	Fixture f;
	g_autoptr(ClawtPointSession) s = NULL;
	g_autoptr(JsonNode) node = NULL;

	fixture_setup(&f);
	node = json_from_string(
		"[{\"id\": \"chief\", \"name\": \"Chief\", "
		"\"chief_of_staff\": true, \"has_avatar\": true, "
		"\"color\": \"#3584e4\", \"face\": \"robot\"},"
		" {\"id\": \"kudu\", \"name\": \"Kudu\", "
		"\"has_avatar\": 1, \"color\": 7}]", NULL);
	g_assert_nonnull(node);
	s = clawt_point_session_new(f.client, NULL);
	clawt_point_session_set_agents(s, json_node_get_array(node), NULL);
	g_assert_cmpstr(clawt_point_session_get_agent(s), ==, "chief");
	g_assert_true(clawt_point_session_get_agent_has_avatar(s));
	g_assert_cmpstr(clawt_point_session_get_agent_color(s), ==, "#3584e4");
	g_assert_cmpstr(clawt_point_session_get_agent_face(s), ==, "robot");

	clawt_point_session_set_agent(s, "kudu");
	g_assert_cmpstr(clawt_point_session_get_agent_name(s), ==, "Kudu");
	g_assert_false(clawt_point_session_get_agent_has_avatar(s));
	g_assert_null(clawt_point_session_get_agent_color(s));
	g_assert_null(clawt_point_session_get_agent_face(s));
	g_clear_object(&s);
	fixture_teardown(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);
	g_test_add_func("/point-session/recipient", test_recipient);
	g_test_add_func("/point-session/work-item", test_work_item);
	g_test_add_func("/point-session/image-off", test_image_off);
	g_test_add_func("/point-session/new-recipient-gets-the-context",
	                test_new_recipient_gets_the_context);
	g_test_add_func("/point-session/events", test_events);
	g_test_add_func("/point-session/no-agent", test_no_agent);
	g_test_add_func("/point-session/a-refusal-is-said",
			test_a_refusal_is_said);
	g_test_add_func("/point-session/recipient-face", test_recipient_face);
	return g_test_run();
}
