/*
 * test-call-video.c - What a caller shows, on its way to the agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-test-call-daemon.h"

static void
show(TestDaemon *test, ClawtCallPicture from, const gchar *bytes, gsize length)
{
	g_autoptr(GBytes) jpeg = g_bytes_new(bytes, length);

	clawt_call_line_send(test->helper, clawt_call_media_picture(from, jpeg));
}

static const gchar camera[] = "\xff\xd8\xff\xe0 a face";
static const gchar screen[] = "\xff\xd8\xff\xe0 a page";
static const gchar script[] = "#!/bin/sh\necho no\n";

/*
 * Two pictures go with the words they came with, as files the agent finds,
 * named by what they are; something that is no picture does not; and when
 * the call is over they are gone.
 */
static void
test_pictures(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	g_autoptr(JsonObject) next = NULL;
	g_autoptr(JsonObject) reply = NULL;
	g_autofree gchar *one = NULL;
	g_autofree gchar *two = NULL;
	g_autofree gchar *kept = NULL;
	JsonArray *images;
	JsonObject *image;
	GStatBuf info;

	test.by_hand = TRUE;
	test_daemon_start(&test, "calls:\n  summary: false\n" TEST_CALLS_SPEECH
	                         TEST_CALLS_AGENTS);
	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);
	test_call(&test, "chief");
	test_helper_says(&test, "{\"kind\":\"ready\"}");
	test_join(&test);
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "live"));

	show(&test, CLAWT_CALL_PICTURE_CAMERA, camera, sizeof(camera) - 1);
	show(&test, CLAWT_CALL_PICTURE_SCREEN, screen, sizeof(screen) - 1);
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":1,\"text\":\"what is this\"}");
	/* Said while the pictures are still being written: it stays second. */
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":2,\"text\":\"and this\"}");
	asked = test_agent_asked(&test.chief);
	g_assert_nonnull(strstr(json_object_get_string_member(asked, "body"),
	                        "what is this"));
	g_assert_nonnull(strstr(json_object_get_string_member(asked, "body"),
	                        "attached"));
	images = json_object_get_array_member(asked, "images");
	g_assert_cmpuint(json_array_get_length(images), ==, 2);
	image = json_array_get_object_element(images, 0);
	g_assert_cmpstr(json_object_get_string_member(image, "mime"), ==,
	                "image/jpeg");
	one = g_strdup(json_object_get_string_member(image, "path"));
	g_assert_true(g_path_is_absolute(one));
	g_assert_true(g_str_has_suffix(one, "camera.jpg"));
	g_assert_true(g_file_get_contents(one, &kept, NULL, NULL));
	g_assert_cmpstr(kept, ==, camera);
	g_assert_cmpint(g_stat(one, &info), ==, 0);
	g_assert_cmpuint(info.st_mode & 077, ==, 0);
	two = g_strdup(json_object_get_string_member(
		json_array_get_object_element(images, 1), "path"));
	g_assert_true(g_str_has_suffix(two, "screen.jpg"));
	test_agent_answers(&test.chief, asked, "A face.", TRUE);
	next = test_agent_asked(&test.chief);
	g_assert_nonnull(strstr(json_object_get_string_member(next, "body"),
	                        "and this"));
	g_assert_false(json_object_has_member(next, "images"));
	test_agent_answers(&test.chief, next, "A page.", TRUE);
	g_clear_pointer(&next, json_object_unref);

	show(&test, CLAWT_CALL_PICTURE_CAMERA, script, sizeof(script) - 1);
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":3,\"text\":\"run it\"}");
	next = test_agent_asked(&test.chief);
	g_assert_false(json_object_has_member(next, "images"));

	reply = test_request(test.client, "call.hangup", "{}", NULL);
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "ended"));
	clawt_store_writer_flush();
	g_assert_false(g_file_test(one, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(two, G_FILE_TEST_EXISTS));
	test_daemon_stop(&test);
}

/* Hung up on while they are being written: they do not stay either. */
static void
test_hung_up_on(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) reply = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	test.by_hand = TRUE;
	test_daemon_start(&test, "calls:\n  summary: false\n" TEST_CALLS_SPEECH
	                         TEST_CALLS_AGENTS);
	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);
	test_call(&test, "chief");
	test_helper_says(&test, "{\"kind\":\"ready\"}");
	test_join(&test);
	show(&test, CLAWT_CALL_PICTURE_CAMERA, camera, sizeof(camera) - 1);
	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":1,\"text\":\"what is this\"}");
	test_helper_says(&test, "{\"kind\":\"failed\",\"text\":\"gone\"}");
	clawt_call_line_close(test.helper, "gone");
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "ended"));
	clawt_test_call_settle(200);
	clawt_store_writer_flush();
	path = clawt_exchange_resolve(test.daemon->exchange, "chief", "chief",
	                              TRUE, NULL);
	dir = path != NULL ? g_dir_open(path, 0, NULL) : NULL;
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		g_assert_false(g_str_has_suffix(name, ".jpg"));
	test_daemon_stop(&test);
}

/* ── An agent that looks for itself ──────────────────────────────── */

static void
on_looked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	JsonNode **answer = user_data;

	*answer = clawt_client_request_finish(CLAWT_CLIENT(source), result, NULL);
	if (*answer == NULL)
		*answer = json_node_new(JSON_NODE_NULL);
}

/* chief's tool call, from its turn in @room; answered into @answer. */
static void
look(TestDaemon *test, ClawtClient *agent, const gchar *room,
     const gchar *source, JsonNode **answer)
{
	g_autofree gchar *state = clawt_config_agent_state_dir(
		clawt_daemon_get_config(test->daemon), "chief");
	g_autofree gchar *path = g_build_filename(state, "token", NULL);
	g_autofree gchar *token = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(JsonNode) payload = NULL;

	g_assert_true(g_file_get_contents(path, &token, NULL, NULL));
	text = g_strdup_printf("{\"agent\":\"chief\",\"token\":\"%s\","
		"\"room\":\"%s\",\"request\":{\"jsonrpc\":\"2.0\",\"id\":1,"
		"\"method\":\"tools/call\",\"params\":{\"name\":"
		"\"clawtilla_call_look\",\"arguments\":{%s%s%s}}}}",
		g_strstrip(token), room,
		source != NULL ? "\"source\":\"" : "", source != NULL ? source : "",
		source != NULL ? "\"" : "");
	payload = json_from_string(text, NULL);
	g_assert_nonnull(payload);
	*answer = NULL;
	clawt_client_request_async(agent, "tool.rpc",
	                           g_steal_pointer(&payload), NULL, on_looked,
	                           answer);
}

/* What the tool said, as the text the agent reads; takes @answer. */
static gchar *
looked(JsonNode **answer)
{
	gchar *text;

	clawt_test_call_wait(*answer != NULL);
	text = json_to_string(*answer, FALSE);
	g_test_message("%s", text);
	g_clear_pointer(answer, json_node_unref);
	return text;
}

/* The helper answers the look it was asked for. */
static void
helper_shows(TestDaemon *test, gboolean with_camera, gboolean with_screen)
{
	g_autoptr(JsonObject) asked = NULL;
	g_autofree gchar *done = NULL;

	clawt_test_call_wait((asked = test_told(test, "look")) != NULL);
	if (with_camera)
		show(test, CLAWT_CALL_PICTURE_CAMERA, camera, sizeof(camera) - 1);
	if (with_screen)
		show(test, CLAWT_CALL_PICTURE_SCREEN, screen, sizeof(screen) - 1);
	done = g_strdup_printf("{\"kind\":\"looked\",\"id\":%" G_GINT64_FORMAT
	                       ",\"pictures\":%d}",
	                       json_object_get_int_member(asked, "id"),
	                       (gint)with_camera + (gint)with_screen);
	test_helper_says(test, done);
}

/*
 * The agent is given the picture itself, as what it is; the one it asked
 * for, or the screen before the camera; words when there is none; and
 * nothing at all from a conversation that is not the call.
 */
static void
test_looking(void)
{
	TestDaemon test = { 0 };
	g_autoptr(JsonObject) asked = NULL;
	g_autoptr(ClawtClient) agent = NULL;
	g_autofree gchar *face = g_base64_encode((const guchar *)camera,
	                                         sizeof(camera) - 1);
	g_autofree gchar *page = g_base64_encode((const guchar *)screen,
	                                         sizeof(screen) - 1);
	JsonNode *answer = NULL;
	JsonNode *second = NULL;
	gchar *text;

	test.by_hand = TRUE;
	test_daemon_start(&test, "calls:\n  summary: false\n" TEST_CALLS_SPEECH
	                         TEST_CALLS_AGENTS);
	test_agent_open(&test, &test.chief, "chief", TEST_ALL_FEATURES);
	test_call(&test, "chief");
	test_helper_says(&test, "{\"kind\":\"ready\"}");
	test_join(&test);
	clawt_test_call_wait(test_event(&test, "call.changed", "state", "live"));
	agent = test_connect(&test);

	/* Before the caller has said a word, no turn is theirs to look from. */
	look(&test, agent, test.room, NULL, &answer);
	text = looked(&answer);
	g_assert_nonnull(strstr(text, "is not a call"));
	g_free(text);

	test_helper_says(&test,
		"{\"kind\":\"ask\",\"turn\":1,\"text\":\"and now?\"}");
	asked = test_agent_asked(&test.chief);
	test_agent_typing(&test.chief, test.room, TRUE);
	clawt_test_call_wait(clawt_agent_is_typing_in(clawt_agent_manager_get(
		test.daemon->agents, "chief"), test.room));

	look(&test, agent, test.room, NULL, &answer);
	helper_shows(&test, TRUE, TRUE);
	text = looked(&answer);
	g_assert_nonnull(strstr(text, page));
	g_assert_null(strstr(text, face));
	g_assert_nonnull(strstr(text, "image/jpeg"));
	g_assert_nonnull(strstr(text, "camera is on too"));
	g_free(text);

	look(&test, agent, test.room, "camera", &answer);
	helper_shows(&test, TRUE, TRUE);
	text = looked(&answer);
	g_assert_nonnull(strstr(text, face));
	g_assert_null(strstr(text, page));
	g_free(text);

	/* What is off is not made up for by what is on. */
	look(&test, agent, test.room, "screen", &answer);
	helper_shows(&test, TRUE, FALSE);
	text = looked(&answer);
	g_assert_nonnull(strstr(text, "not sharing their screen"));
	g_assert_null(strstr(text, face));
	g_free(text);

	look(&test, agent, test.room, NULL, &answer);
	helper_shows(&test, FALSE, FALSE);
	text = looked(&answer);
	g_assert_nonnull(strstr(text, "showing you nothing"));
	g_free(text);

	look(&test, agent, test.room, "keyhole", &answer);
	text = looked(&answer);
	g_assert_nonnull(strstr(text, "camera or screen"));
	g_free(text);

	/* The same agent, busy with somebody else, is shown nothing. */
	test_agent_typing(&test.chief, "dm:chief:kudu", TRUE);
	clawt_test_call_wait(clawt_agent_is_typing_in(clawt_agent_manager_get(
		test.daemon->agents, "chief"), "dm:chief:kudu"));
	look(&test, agent, "dm:chief:kudu", NULL, &answer);
	text = looked(&answer);
	g_assert_nonnull(strstr(text, "is not a call"));
	g_free(text);

	/* Two at once, and the call ends under both: each is told, once. */
	look(&test, agent, test.room, NULL, &answer);
	look(&test, agent, test.room, "camera", &second);
	{
		g_autoptr(JsonObject) told = NULL;

		clawt_test_call_wait((told = test_told(&test, "look")) != NULL);
	}
	clawt_call_line_close(test.helper, "gone");
	text = looked(&answer);
	g_assert_nonnull(strstr(text, "call is over"));
	g_free(text);
	text = looked(&second);
	g_assert_nonnull(strstr(text, "call is over"));
	g_free(text);
	test_daemon_stop(&test);
}

/* Who is offered the tool: who can be called, on a call or not. */
static void
test_who_looks(void)
{
	TestDaemon test = { 0 };
	ClawtMcpTools *tools;

	test.by_hand = TRUE;
	test_daemon_start(&test, "calls:\n" TEST_CALLS_SPEECH "agents:\n"
	                         "  - id: chief\n    name: Chief\n"
	                         "  - id: kudu\n    name: Kudu\n"
	                         "    calls:\n      enabled: false\n");
	tools = clawt_daemon_get_mcp_tools(test.daemon);
	g_assert_true(clawt_mcp_tools_is_permitted(tools, "chief",
	                                           "clawtilla_call_look"));
	g_assert_false(clawt_mcp_tools_is_permitted(tools, "kudu",
	                                            "clawtilla_call_look"));
	test_daemon_stop(&test);

	memset(&test, 0, sizeof(test));
	test.by_hand = TRUE;
	test_daemon_start(&test, TEST_CALLS_AGENTS);
	tools = clawt_daemon_get_mcp_tools(test.daemon);
	g_assert_false(clawt_mcp_tools_is_permitted(tools, "chief",
	                                            "clawtilla_call_look"));
	test_daemon_stop(&test);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/call-video/pictures", test_pictures);
	g_test_add_func("/call-video/hung-up-on", test_hung_up_on);
	g_test_add_func("/call-video/looking", test_looking);
	g_test_add_func("/call-video/who-looks", test_who_looks);
	return g_test_run();
}
