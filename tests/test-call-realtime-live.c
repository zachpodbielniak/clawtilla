/*
 * test-call-realtime-live.c - A whole call on a voice model, played by a
 * server on this machine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The voice is ai-glib's own here, and dials: loopback TCP, so behind
 * CLAWT_TEST_INTEGRATION.  Nothing leaves the machine.
 */

#include <libsoup/soup.h>

#include "clawt-test-util.h"
#include "clawt-test-call.h"

typedef struct {
	SoupServer              *server;
	gchar                   *url;
	SoupWebsocketConnection *ws;
	GPtrArray               *got;      /* JsonObject; sound apart */
	guint                    sound;

	ClawtCallEngine         *engine;
	ClawtCallLine           *notes;
	GPtrArray               *took;     /* JsonObject */
	TestCaller              *caller;
	gchar                   *ended;
} Live;

static JsonObject *
from_json(const gchar *text)
{
	g_autoptr(GBytes) bytes = g_bytes_new(text, strlen(text));
	JsonObject *object = clawt_call_media_parse_json(bytes);

	g_assert_nonnull(object);
	return object;
}

static void
on_message(SoupWebsocketConnection *ws, gint type, GBytes *bytes,
           gpointer data)
{
	Live *live = data;
	JsonObject *object = from_json(g_bytes_get_data(bytes, NULL));
	const gchar *name = json_object_get_string_member(object, "type");

	(void)type;
	if (g_str_equal(name, "input_audio_buffer.append")) {
		live->sound++;
		json_object_unref(object);
		return;
	}
	g_ptr_array_add(live->got, object);
	if (g_str_equal(name, "session.update"))
		soup_websocket_connection_send_text(ws,
			"{\"type\":\"session.updated\"}");
}

static void
on_ws(SoupServer *server, SoupServerMessage *message, const gchar *path,
      SoupWebsocketConnection *ws, gpointer data)
{
	Live *live = data;

	(void)server;
	(void)message;
	(void)path;
	g_set_object(&live->ws, ws);
	g_signal_connect(ws, "message", G_CALLBACK(on_message), live);
	soup_websocket_connection_send_text(ws, "{\"type\":\"session.created\"}");
}

static void
on_note(ClawtCallLine *line, guint kind, GBytes *payload, gpointer data)
{
	(void)line;
	if (kind == CLAWT_CALL_MEDIA_NOTE)
		g_ptr_array_add(((Live *)data)->took,
		                clawt_call_media_parse_json(payload));
}

static void
on_ended(ClawtCallEngine *engine, const gchar *reason, gpointer data)
{
	(void)engine;
	((Live *)data)->ended = g_strdup(reason);
}

static JsonObject *
of(GPtrArray *all, const gchar *member, const gchar *value)
{
	guint i;

	for (i = 0; i < all->len; i++) {
		JsonObject *each = g_ptr_array_index(all, i);

		if (g_strcmp0(json_object_get_string_member_with_default(each, member,
		              NULL), value) == 0)
			return each;
	}
	return NULL;
}

static void
tell(Live *live, const gchar *json)
{
	g_autoptr(JsonObject) note = from_json(json);

	clawt_call_line_send(live->notes, clawt_call_media_json(
		CLAWT_CALL_MEDIA_NOTE, note));
}

static void
serve(Live *live)
{
	g_autoptr(GError) error = NULL;
	GSList *uris;

	live->got = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	live->server = soup_server_new(NULL, NULL);
	soup_server_add_websocket_handler(live->server, "/v1/realtime", NULL,
	                                  NULL, on_ws, live, NULL);
	g_assert_true(soup_server_listen_local(live->server, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(live->server);
	live->url = g_strdup_printf("ws://127.0.0.1:%d/v1/realtime",
	                            g_uri_get_port(uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
}

static void
unserve(Live *live)
{
	soup_server_disconnect(live->server);
	g_clear_object(&live->ws);
	g_clear_object(&live->server);
	g_ptr_array_unref(live->got);
	g_free(live->url);
	clawt_test_call_settle(30);
}

/* Heard, asked, answered, hung up. */
static void
test_call_through(void)
{
	Live live = { 0 };
	g_autoptr(GIOStream) notes_in = NULL;
	g_autoptr(GIOStream) notes_out = NULL;
	g_autoptr(GIOStream) media_in = NULL;
	g_autoptr(GIOStream) media_out = NULL;
	g_autofree gchar *begin = NULL;
	g_autofree gchar *sent = NULL;
	g_autoptr(JsonNode) node = NULL;
	JsonObject *found = NULL;
	guint i;

	if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
		g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
		return;
	}
	serve(&live);
	clawt_test_call_pair(&notes_in, &notes_out);
	clawt_test_call_pair(&media_in, &media_out);
	live.took = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_object_unref);
	live.engine = clawt_call_engine_new(notes_in, media_in);
	g_signal_connect(live.engine, "ended", G_CALLBACK(on_ended), &live);
	live.notes = clawt_call_line_new(notes_out);
	g_signal_connect(live.notes, "frame", G_CALLBACK(on_note), &live);
	clawt_call_line_start(live.notes, NULL);
	live.caller = clawt_test_caller_new(media_out);
	begin = g_strdup_printf("{\"kind\":\"begin\",\"greeting\":\"Hello.\","
		"\"realtime\":{\"service\":\"openai\",\"url\":\"%s\","
		"\"key\":\"fake\",\"instructions\":\"You are Chief.\"}}", live.url);
	tell(&live, begin);
	clawt_test_call_wait(of(live.took, "kind", "ready") != NULL);
	node = json_node_init_object(json_node_alloc(),
	                             of(live.got, "type", "session.update"));
	sent = json_to_string(node, FALSE);
	g_assert_nonnull(strstr(sent, "You are Chief."));
	g_assert_cmpuint(clawt_test_count_substrings(sent, "\"function\""), ==, 3);
	clawt_test_call_wait(of(live.got, "type", "response.create") != NULL);

	clawt_test_call_wait(live.caller->rate > 0);
	/* What they show goes with the question, and not to the service. */
	{
		static const guint8 jpeg[] = { 0xff, 0xd8, 0xff, 0xe0, 'd', 'e' };
		g_autoptr(GBytes) still = g_bytes_new_static(jpeg, sizeof(jpeg));

		clawt_call_line_send(live.caller->line, clawt_call_media_picture(
			CLAWT_CALL_PICTURE_SCREEN, still));
	}
	clawt_test_caller_say(live.caller, "is it done");
	clawt_test_call_wait(live.sound > 0);
	soup_websocket_connection_send_text(live.ws,
		"{\"type\":\"response.function_call_arguments.done\","
		"\"call_id\":\"c1\",\"name\":\"ask_agent\","
		"\"arguments\":\"{\\\"request\\\":\\\"Is it done?\\\"}\"}");
	clawt_test_call_wait(of(live.took, "kind", "ask") != NULL);
	g_assert_cmpstr(json_object_get_string_member(
		of(live.took, "kind", "ask"), "text"), ==, "Is it done?");
	g_assert_cmpint(json_object_get_int_member(
		of(live.took, "kind", "ask"), "pictures"), ==, 1);
	tell(&live, "{\"kind\":\"text\",\"turn\":1,\"text\":\"It is.\"}");
	tell(&live, "{\"kind\":\"finished\",\"turn\":1}");
	for (i = 0; found == NULL; i++) {
		guint n;

		g_assert_cmpuint(i, <, 500);
		clawt_test_call_settle(10);
		for (n = 0; n < live.got->len; n++) {
			JsonObject *each = g_ptr_array_index(live.got, n);
			JsonObject *item = json_object_has_member(each, "item")
				? json_object_get_object_member(each, "item") : NULL;

			if (item != NULL && g_strcmp0(
			    json_object_get_string_member_with_default(item, "call_id",
			    	NULL), "c1") == 0)
				found = item;
		}
	}
	g_assert_cmpstr(json_object_get_string_member(found, "output"), ==,
	                "It is.");

	soup_websocket_connection_send_text(live.ws,
		"{\"type\":\"response.function_call_arguments.done\","
		"\"call_id\":\"c2\",\"name\":\"hang_up\",\"arguments\":\"{}\"}");
	soup_websocket_connection_send_text(live.ws,
		"{\"type\":\"response.done\",\"response\":{\"status\":"
		"\"completed\"}}");
	clawt_test_call_wait(live.ended != NULL);
	g_assert_cmpstr(live.ended, ==, "the agent hung up");

	g_signal_handlers_disconnect_by_data(live.engine, &live);
	g_clear_object(&live.engine);
	g_signal_handlers_disconnect_by_data(live.notes, &live);
	clawt_call_line_close(live.notes, "done");
	g_clear_object(&live.notes);
	clawt_test_caller_free(live.caller);
	g_ptr_array_unref(live.took);
	g_free(live.ended);
	unserve(&live);
}

static void
on_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
	(void)source;
	*(JsonObject **)user_data = clawt_call_realtime_check_finish(result);
}

/* `call check` says that it answers, or what it answered. */
static void
test_check(void)
{
	Live live = { 0 };
	g_autoptr(JsonObject) how = json_object_new();
	g_autoptr(JsonObject) good = NULL;
	g_autoptr(JsonObject) bad = NULL;
	g_autofree gchar *wrong = NULL;

	if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
		g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
		return;
	}
	serve(&live);
	json_object_set_string_member(how, "service", "xai");
	json_object_set_string_member(how, "url", live.url);
	json_object_set_string_member(how, "key", "fake-key");
	clawt_call_realtime_check_async(how, 10000, on_checked, &good);
	clawt_test_call_wait(good != NULL);
	g_assert_true(json_object_get_boolean_member(good, "ok"));
	g_assert_cmpuint(live.sound, ==, 0);
	wrong = g_strconcat(live.url, "/nowhere", NULL);
	json_object_set_string_member(how, "url", wrong);
	soup_server_remove_handler(live.server, "/v1/realtime");
	clawt_call_realtime_check_async(how, 10000, on_checked, &bad);
	clawt_test_call_wait(bad != NULL);
	g_assert_false(json_object_get_boolean_member(bad, "ok"));
	g_test_message("%s", json_object_get_string_member(bad, "error"));
	g_assert_null(strstr(json_object_get_string_member(bad, "error"),
	                     "fake-key"));
	unserve(&live);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/call-realtime-live/call", test_call_through);
	g_test_add_func("/call-realtime-live/check", test_check);
	return g_test_run();
}
