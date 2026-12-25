/*
 * clawt-gtk-fake.h - A fake daemon on a unix socket, for the GTK window tests
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The GTK integration tests that open a real ClawtWindow need something
 * to answer it.  This one answers the hello, answers the kinds a test
 * names with the payload it gave (after a delay, if asked), holds one
 * kind unanswered until the test answers it, refuses everything else
 * with NOT_FOUND -- which the window handles like any refusal -- and
 * records every kind it was sent.  One connection, read on its own
 * thread; replies are written under a lock, so the test thread may
 * answer a held request itself.
 */

#pragma once

#include <clawtilla.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>

#include "clawt-test-util.h"

typedef struct {
	const gchar *kind;
	const gchar *payload;   /* JSON object text */
	guint        delay_ms;
} FakeAnswer;

typedef struct {
	gchar             *dir;
	gchar             *path;
	GSocket           *listener;
	GThread           *thread;
	GMutex             lock;
	GSocketConnection *connection;
	GOutputStream     *out;
	const FakeAnswer  *answers;     /* terminated by a NULL kind */
	const gchar       *hold_kind;   /* answered by the test, or never */
	const gchar       *refuse_kind; /* refused with refuse_code */
	gint               refuse_code;
	JsonNode          *held;
	gint64             history_most;    /* a longer room.history is refused
	                                     * as over the frame limit; 0: any */
	const gchar       *history_older;   /* the answer to one with `before` */
	GPtrArray         *seen;        /* each request's frame, in order */
	gboolean           stop;
} FakeDaemon;

static inline void
fake_send(FakeDaemon *fake, JsonNode *frame)
{
	g_autofree gchar *line = clawt_ipc_frame_to_line(frame);

	g_mutex_lock(&fake->lock);
	if (fake->out != NULL)
		g_output_stream_write_all(fake->out, line, strlen(line), NULL, NULL,
		                          NULL);
	g_mutex_unlock(&fake->lock);
}

static inline JsonNode *
fake_parse(const gchar *json)
{
	g_autoptr(JsonParser) parser = json_parser_new();

	g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));

	return json_node_copy(json_parser_get_root(parser));
}

static inline void
fake_answer(FakeDaemon *fake, JsonNode *request)
{
	const gchar *kind = json_object_get_string_member_with_default(
		json_node_get_object(request), "kind", "");
	g_autoptr(JsonNode) reply = NULL;
	guint i;

	g_mutex_lock(&fake->lock);
	g_ptr_array_add(fake->seen, json_node_ref(request));
	g_mutex_unlock(&fake->lock);

	if (g_strcmp0(kind, "control.hello") == 0) {
		reply = clawt_ipc_response_new(request,
		                               clawt_ipc_payload_new(NULL, NULL));
		fake_send(fake, reply);
		return;
	}

	if (fake->hold_kind != NULL && g_strcmp0(kind, fake->hold_kind) == 0) {
		g_mutex_lock(&fake->lock);
		g_clear_pointer(&fake->held, json_node_unref);
		fake->held = json_node_ref(request);
		g_mutex_unlock(&fake->lock);
		return;
	}

	if (fake->refuse_kind != NULL &&
	    g_strcmp0(kind, fake->refuse_kind) == 0) {
		reply = clawt_ipc_error_new(request, fake->refuse_code,
		                            "the fake daemon refuses that");
		fake_send(fake, reply);
		return;
	}

	if (fake->history_most > 0 && g_strcmp0(kind, "room.history") == 0) {
		JsonObject *asked = json_object_get_object_member(
			json_node_get_object(request), "payload");

		if (g_ascii_strtoll(json_object_get_string_member_with_default(
		                        asked, "limit", "0"), NULL, 10) >
		    fake->history_most) {
			reply = clawt_ipc_error_new(request, CLAWT_ERROR_PROTOCOL,
			                            "over the limit on one frame");
			fake_send(fake, reply);
			return;
		}
	}

	if (fake->history_older != NULL && g_strcmp0(kind, "room.history") == 0 &&
	    json_object_has_member(json_object_get_object_member(
	                               json_node_get_object(request), "payload"),
	                           "before")) {
		reply = clawt_ipc_response_new(request,
		                               fake_parse(fake->history_older));
		fake_send(fake, reply);
		return;
	}

	for (i = 0; fake->answers != NULL && fake->answers[i].kind != NULL; i++) {
		if (g_strcmp0(kind, fake->answers[i].kind) != 0)
			continue;

		if (fake->answers[i].delay_ms > 0)
			g_usleep((gulong)fake->answers[i].delay_ms * 1000);

		reply = clawt_ipc_response_new(request,
		                               fake_parse(fake->answers[i].payload));
		fake_send(fake, reply);
		return;
	}

	reply = clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
	                            "the fake daemon does not do that");
	fake_send(fake, reply);
}

static inline gpointer
fake_thread(gpointer data)
{
	FakeDaemon *fake = data;
	g_autoptr(GSocket) socket = NULL;
	g_autoptr(GDataInputStream) in = NULL;

	while (socket == NULL) {
		gboolean stop;

		g_mutex_lock(&fake->lock);
		stop = fake->stop;
		g_mutex_unlock(&fake->lock);
		if (stop)
			return NULL;

		if (g_socket_condition_timed_wait(fake->listener, G_IO_IN,
		                                  100 * G_TIME_SPAN_MILLISECOND,
		                                  NULL, NULL))
			socket = g_socket_accept(fake->listener, NULL, NULL);
	}

	g_socket_set_blocking(socket, TRUE);
	g_mutex_lock(&fake->lock);
	fake->connection = g_socket_connection_factory_create_connection(socket);
	fake->out = g_io_stream_get_output_stream(G_IO_STREAM(fake->connection));
	g_mutex_unlock(&fake->lock);
	in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(fake->connection)));

	for (;;) {
		g_autofree gchar *line = g_data_input_stream_read_line(in, NULL, NULL,
		                                                       NULL);
		g_autoptr(JsonNode) request = NULL;

		if (line == NULL)
			break;

		request = clawt_ipc_frame_from_line(line, NULL);

		if (request != NULL)
			fake_answer(fake, request);
	}

	return NULL;
}

static inline FakeDaemon *
fake_start(const FakeAnswer *answers, const gchar *hold_kind)
{
	FakeDaemon *fake = g_new0(FakeDaemon, 1);
	g_autoptr(GError) error = NULL;
	g_autoptr(GSocketAddress) address = NULL;

	fake->answers = answers;
	fake->hold_kind = hold_kind;
	fake->seen = g_ptr_array_new_with_free_func(
		(GDestroyNotify)json_node_unref);
	fake->dir = g_dir_make_tmp("clawt-gtkfake-XXXXXX", &error);
	g_assert_no_error(error);
	fake->path = g_build_filename(fake->dir, "daemon.sock", NULL);
	g_mutex_init(&fake->lock);
	fake->listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
	                              G_SOCKET_PROTOCOL_DEFAULT, &error);
	g_assert_no_error(error);
	address = g_unix_socket_address_new(fake->path);
	g_assert_true(g_socket_bind(fake->listener, address, TRUE, &error));
	g_assert_true(g_socket_listen(fake->listener, &error));
	g_socket_set_blocking(fake->listener, FALSE);
	fake->thread = g_thread_new("fake-daemon", fake_thread, fake);

	return fake;
}

/* Called once the client has gone, so the reader sees its hang-up. */
static inline void
fake_stop(FakeDaemon *fake)
{
	g_mutex_lock(&fake->lock);
	fake->stop = TRUE;
	g_mutex_unlock(&fake->lock);
	g_thread_join(fake->thread);
	g_clear_object(&fake->connection);
	g_clear_pointer(&fake->held, json_node_unref);
	g_ptr_array_unref(fake->seen);
	g_socket_close(fake->listener, NULL);
	g_object_unref(fake->listener);
	g_mutex_clear(&fake->lock);
	clawt_test_remove_tree(fake->dir);
	g_free(fake->path);
	g_free(fake->dir);
	g_free(fake);
}

static inline gboolean
fake_holds(FakeDaemon *fake)
{
	gboolean held;

	g_mutex_lock(&fake->lock);
	held = fake->held != NULL;
	g_mutex_unlock(&fake->lock);

	return held;
}

/* Answers the held request with @payload_json, and lets it go. */
static inline void
fake_answer_held(FakeDaemon *fake, const gchar *payload_json)
{
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(JsonNode) held = NULL;

	g_mutex_lock(&fake->lock);
	held = g_steal_pointer(&fake->held);
	g_mutex_unlock(&fake->lock);
	g_assert_nonnull(held);

	reply = clawt_ipc_response_new(held, fake_parse(payload_json));
	fake_send(fake, reply);
}

/* The last request of @kind the fake was sent (a new ref), or NULL. */
static inline JsonNode *
fake_last(FakeDaemon *fake, const gchar *kind)
{
	JsonNode *found = NULL;
	guint i;

	g_mutex_lock(&fake->lock);
	for (i = fake->seen->len; i > 0 && found == NULL; i--) {
		JsonNode *frame = g_ptr_array_index(fake->seen, i - 1);

		if (g_strcmp0(json_object_get_string_member_with_default(
		                  json_node_get_object(frame), "kind", ""),
		              kind) == 0)
			found = json_node_ref(frame);
	}
	g_mutex_unlock(&fake->lock);

	return found;
}
