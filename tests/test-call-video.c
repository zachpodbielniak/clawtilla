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

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/call-video/pictures", test_pictures);
	g_test_add_func("/call-video/hung-up-on", test_hung_up_on);
	return g_test_run();
}
