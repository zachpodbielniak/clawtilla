/*
 * test-history-pages.c - A whole conversation, one reply at a time
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #1014.  `room.history` gave only the end of a conversation, so
 * an export of a very long one held only its last messages.  The verb's
 * pages, and ClawtHistoryPages, the loop every client reads them with:
 *
 *   - `before` gives the page before a message, `next` names the one
 *     before that, and an id the room does not hold is refused;
 *   - a conversation longer than one page comes back whole and in order,
 *     whether or not it is a multiple of the page;
 *   - a reply over the frame limit is asked for again smaller;
 *   - a daemon that knows no `before` gives its end once, and it is said.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
	guint         asked;       /* requests made */
	guint         most;        /* over this many is too big; 0: never */
	gboolean      old;         /* a daemon that knows no paging */
} Fixture;

static void
fixture_setup(
	Fixture *fixture
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-pages-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "clawtilla.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"agents:\n  - id: chief\n    computer:\n      type: none\n"
		"rooms:\n  - id: ops\n    members: [chief]\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir);
	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
}

static void
fixture_teardown(
	Fixture *fixture
){
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
}

/* "0", "1", ... said in ops by the operator. */
static void
say(
	Fixture *fixture,
	guint    count
){
	ClawtRoom *room = clawt_room_manager_get(
		clawt_daemon_get_rooms(fixture->daemon), "ops");
	guint i;

	g_assert_nonnull(room);
	for (i = 0; i < count; i++) {
		g_autofree gchar *body = g_strdup_printf("%u", i);
		g_autoptr(ClawtMessage) message = clawt_message_new("ops", "user",
		                                                    body);

		clawt_message_set_timestamp(message, 1000 + (gint64)i);
		g_assert_true(clawt_room_append(room, message, NULL));
	}
}

/* The daemon's answer to `room.history`, its payload or its error. */
static JsonNode *
ask(
	Fixture   *fixture,
	JsonNode  *payload,
	GError   **error
){
	g_autoptr(JsonNode) request = clawt_ipc_request_new("room.history", "t1");
	g_autoptr(JsonNode) reply = NULL;
	JsonObject *answer;

	fixture->asked++;

	if (fixture->most > 0 &&
		clawt_ipc_payload_int(json_node_get_object(payload), "limit", 0) >
		fixture->most) {
		json_node_unref(payload);
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
		                    "over the limit on one frame");
		return NULL;
	}

	if (fixture->old)
		json_object_remove_member(json_node_get_object(payload), "before");

	clawt_ipc_frame_set_payload(request, payload);
	reply = clawt_daemon_handle_request(fixture->daemon, request);
	g_assert_nonnull(reply);
	answer = json_node_get_object(reply);

	if (clawt_ipc_frame_is_error(reply)) {
		g_set_error_literal(error, CLAWT_ERROR,
			(gint)json_object_get_int_member(answer, "code"),
			json_object_get_string_member(answer, "error"));
		return NULL;
	}

	answer = json_object_get_object_member(answer, "payload");
	if (fixture->old)
		json_object_remove_member(answer, "next");

	return json_node_copy(json_object_get_member(
		json_node_get_object(reply), "payload"));
}

/* The bodies of a reply, joined with spaces, and its `next`. */
static gchar *
bodies(
	JsonNode     *reply,
	const gchar **next
){
	JsonObject *root = json_node_get_object(reply);
	JsonArray *list = json_object_get_array_member(root, "messages");
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < json_array_get_length(list); i++)
		g_string_append_printf(out, "%s%s", i > 0 ? " " : "",
			json_object_get_string_member(
				json_array_get_object_element(list, i), "body"));

	*next = clawt_ipc_payload_string(root, "next");
	return g_string_free(out, FALSE);
}

static void
test_before_gives_the_page_before(void)
{
	static const gchar *const pages[] = { "3 4", "1 2", "0" };
	Fixture fixture = { 0 };
	g_autofree gchar *before = NULL;
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	fixture_setup(&fixture);
	say(&fixture, 5);

	for (i = 0; i < G_N_ELEMENTS(pages); i++) {
		g_autoptr(JsonNode) reply = ask(&fixture,
			clawt_ipc_payload_new("room", "ops", "limit", "2",
			                      "before", before, NULL), &error);
		g_autofree gchar *said = NULL;
		const gchar *next = NULL;

		g_assert_no_error(error);
		said = bodies(reply, &next);
		g_assert_cmpstr(said, ==, pages[i]);

		/* absent, not empty, at the beginning */
		g_assert_cmpint(json_object_has_member(json_node_get_object(reply),
		                                       "next"),
		                ==, i + 1 < G_N_ELEMENTS(pages));
		g_free(before);
		before = g_strdup(next);
	}

	refused = ask(&fixture, clawt_ipc_payload_new("room", "ops", "before",
	                                              "nothing-like-it", NULL),
	              &error);
	g_assert_null(refused);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);

	fixture_teardown(&fixture);
}

/* Reads ops with the pager; the messages must be the last @expect. */
static void
read_all(
	Fixture *fixture,
	guint    said,
	guint    expect,
	gboolean caveat
){
	g_autoptr(ClawtHistoryPages) pages = clawt_history_pages_new("ops", NULL);
	g_autofree gchar *missing = NULL;
	GPtrArray *messages;
	JsonNode *payload;
	guint i;

	fixture->asked = 0;

	while ((payload = clawt_history_pages_next(pages)) != NULL) {
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonNode) reply = ask(fixture, payload, &error);

		g_assert_true(clawt_history_pages_take(pages, reply, error));
		g_assert_cmpuint(fixture->asked, <, 100);
	}

	messages = clawt_history_pages_get_messages(pages);
	g_assert_cmpuint(messages->len, ==, expect);

	for (i = 0; i < messages->len; i++) {
		ClawtMessage *message = g_ptr_array_index(messages, i);
		g_autofree gchar *body = g_strdup_printf("%u", said - expect + i);

		g_assert_cmpstr(clawt_message_get_body(message), ==, body);
		g_assert_cmpint(clawt_message_get_timestamp(message), ==,
		                1000 + (gint64)(said - expect + i));
	}

	missing = clawt_history_pages_dup_caveat(pages);
	g_assert_cmpint(missing != NULL, ==, caveat);
	g_assert_cmpstr(clawt_history_pages_get_room(pages), ==, "ops");
}

static void
test_a_long_conversation_comes_back_whole(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture);

	/* nothing said, then exactly a page, then more than two */
	read_all(&fixture, 0, 0, FALSE);
	say(&fixture, CLAWT_HISTORY_PAGE_MESSAGES);
	read_all(&fixture, CLAWT_HISTORY_PAGE_MESSAGES,
	         CLAWT_HISTORY_PAGE_MESSAGES, FALSE);
	fixture_teardown(&fixture);

	fixture_setup(&fixture);
	say(&fixture, 2 * CLAWT_HISTORY_PAGE_MESSAGES + 7);
	read_all(&fixture, 2 * CLAWT_HISTORY_PAGE_MESSAGES + 7,
	         2 * CLAWT_HISTORY_PAGE_MESSAGES + 7, FALSE);
	g_assert_cmpuint(fixture.asked, ==, 3);

	/* and when only a few fit in one frame */
	fixture.most = 100;
	read_all(&fixture, 2 * CLAWT_HISTORY_PAGE_MESSAGES + 7,
	         2 * CLAWT_HISTORY_PAGE_MESSAGES + 7, FALSE);
	fixture_teardown(&fixture);
}

static void
test_an_older_daemon_gives_its_end_and_it_is_said(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture);
	fixture.old = TRUE;
	say(&fixture, 3);
	read_all(&fixture, 3, 3, FALSE);
	fixture_teardown(&fixture);

	fixture_setup(&fixture);
	say(&fixture, CLAWT_HISTORY_PAGE_MESSAGES + 5);
	read_all(&fixture, CLAWT_HISTORY_PAGE_MESSAGES + 5,
	         CLAWT_HISTORY_PAGE_MESSAGES, TRUE);
	fixture_teardown(&fixture);
}

/* A failure that is not about size ends it. */
static void
test_a_refusal_ends_it(void)
{
	g_autoptr(ClawtHistoryPages) pages = clawt_history_pages_new("ops", NULL);
	g_autoptr(GError) error = g_error_new_literal(CLAWT_ERROR,
		CLAWT_ERROR_NOT_FOUND, "no such room or agent");
	JsonNode *payload = clawt_history_pages_next(pages);

	json_node_unref(payload);
	g_assert_false(clawt_history_pages_take(pages, NULL, error));
	g_assert_null(clawt_history_pages_next(pages));
}

int
main(
	int    argc,
	char **argv
){
	clawt_test_init(&argc, &argv);

	g_test_add_func("/history-pages/before-gives-the-page-before",
	                test_before_gives_the_page_before);
	g_test_add_func("/history-pages/a-long-conversation-comes-back-whole",
	                test_a_long_conversation_comes_back_whole);
	g_test_add_func("/history-pages/an-older-daemon",
	                test_an_older_daemon_gives_its_end_and_it_is_said);
	g_test_add_func("/history-pages/a-refusal-ends-it",
	                test_a_refusal_ends_it);

	return g_test_run();
}
