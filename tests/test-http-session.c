/*
 * test-http-session.c - A pooled connection is never disconnected under a request
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #396: clawtillad aborted in libsoup 3.8.1,
 * soup_message_io_get_response_istream: assertion failed (io_data != NULL),
 * on the VENTURE confirmations poll.  The core showed the message's
 * connection finalized while its response was being handed back, and a
 * second confirmations poll from five minutes earlier still queued with
 * no status and no connection: hung, not failed.
 *
 * The cause is libsoup's connection idle timer.  idle_timeout() calls
 * soup_connection_disconnect() without asking whether the connection is
 * still idle; taking it from the pool re-arms the timer with
 * g_source_set_ready_time(-1), but g_main_dispatch() runs every source it
 * collected as ready in that iteration whatever its ready time says now.
 * So a request that takes a connection in the iteration its timer falls
 * due loses the connection under it.  The poll interval (60 s) and the
 * idle timeout (60 s) are the same number, which is what made it routine.
 *
 * clawt_http_session_new() and _with_options() switch the timer off.
 * The first test is that claim as data; the second reproduces the race against a server on
 * a unix socket, with libsoup's own session as the control -- so a pass
 * means the scenario really did lose a connection there and did not here.
 * It sleeps across a timer on purpose, so it runs under
 * CLAWT_TEST_INTEGRATION only.
 */

#include <clawtilla.h>
#include "clawt-http.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"

/* Whatever the caller asks for, the session comes back with no timer. */
static void
test_idle_timer_is_off(void)
{
	g_autoptr(SoupSession) plain = NULL;
	g_autoptr(SoupSession) asked = NULL;

	plain = clawt_http_session_new();
	asked = clawt_http_session_new_with_options("timeout", 20,
	                               "idle-timeout", 60,
	                               "user-agent", "clawtilla-test",
	                               NULL);

	g_assert_cmpuint(soup_session_get_idle_timeout(plain), ==, 0);
	g_assert_cmpuint(soup_session_get_idle_timeout(asked), ==, 0);

	/* The other properties still arrive. */
	g_assert_cmpuint(soup_session_get_timeout(asked), ==, 20);
	g_assert_cmpstr(soup_session_get_user_agent(asked), ==,
	                "clawtilla-test");
}

/* ── The race, live ──────────────────────────────────────────────── */

typedef struct {
	GPtrArray *held;        /* /hold requests, paused until teardown */
} RaceServer;

static void
race_handler(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	RaceServer *state = user_data;

	/*
	 * A request that never answers keeps an item in the session's queue,
	 * and with it the queue's GSource -- attached before the pooled
	 * connection's timer, so dispatched before it in a shared iteration.
	 * That is how the daemon had it: the poll lost five minutes earlier
	 * was still queued.
	 */
	if (g_strcmp0(path, "/hold") == 0) {
		g_ptr_array_add(state->held, g_object_ref(message));
		soup_server_message_pause(message);
		return;
	}

	soup_server_message_set_status(message, 200, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_STATIC, "[]", 2);
}

typedef struct {
	gboolean done;
	guint    status;
} Reply;

static void
on_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Reply *reply = user_data;
	g_autoptr(GBytes) body = NULL;
	SoupMessage *message;

	message = soup_session_get_async_result_message(SOUP_SESSION(source),
	                                                result);
	body = soup_session_send_and_read_finish(SOUP_SESSION(source), result,
	                                         NULL);
	reply->status = message != NULL ? soup_message_get_status(message) : 0;
	reply->done = TRUE;
}

static gboolean
set_flag(
	gpointer user_data
){
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/* Iterates until @reply lands or @seconds pass; TRUE when it landed. */
static gboolean
wait_for(
	Reply *reply,
	guint  seconds
){
	gboolean expired = FALSE;
	guint watchdog;

	watchdog = g_timeout_add_seconds(seconds, set_flag, &expired);
	while (!reply->done && !expired)
		g_main_context_iteration(NULL, TRUE);
	if (!expired)
		g_source_remove(watchdog);

	return reply->done;
}

typedef struct {
	SoupSession *session;
	SoupMessage *message;
	Reply       *reply;
} LateSend;

/*
 * Queue the second request, then hold the loop until the connection's
 * idle deadline has passed: the next iteration finds the session's queue
 * source and the timer ready together, and dispatches both.
 */
static gboolean
send_across_the_deadline(
	gpointer user_data
){
	LateSend *late = user_data;

	soup_session_send_and_read_async(late->session, late->message,
	                                 G_PRIORITY_DEFAULT, NULL, on_sent,
	                                 late->reply);
	g_usleep(400 * G_TIME_SPAN_MILLISECOND);

	return G_SOURCE_REMOVE;
}

/*
 * One run of the scenario on @session (which must reach the server through
 * its remote-connectable).  Returns whether the request sent across the
 * timer's deadline was answered within five seconds.
 */
static gboolean
run_race(
	SoupSession *session
){
	g_autoptr(SoupMessage) hold = NULL;
	g_autoptr(SoupMessage) first = NULL;
	g_autoptr(SoupMessage) second = NULL;
	/*
	 * On the heap: a request libsoup lost may still be completed by the
	 * abort below, from a later iteration, after this frame is gone.
	 * Whatever has not landed by the end is leaked on purpose.
	 */
	Reply *held = g_new0(Reply, 1);
	Reply *one = g_new0(Reply, 1);
	Reply *two = g_new0(Reply, 1);
	LateSend late;
	gboolean answered;

	hold = clawt_http_message_new("GET", "http://venture.test/hold",
	                              CLAWT_HTTP_NO_CREDENTIALS);
	soup_session_send_and_read_async(session, hold, G_PRIORITY_DEFAULT,
	                                 NULL, on_sent, held);

	/* The connection that will be pooled, idle from when this lands. */
	first = clawt_http_message_new("GET", "http://venture.test/api",
	                               CLAWT_HTTP_NO_CREDENTIALS);
	soup_session_send_and_read_async(session, first, G_PRIORITY_DEFAULT,
	                                 NULL, on_sent, one);
	g_assert_true(wait_for(one, 10));
	g_assert_cmpuint(one->status, ==, 200);

	/* Due a second after it went idle; send just before, block past. */
	second = clawt_http_message_new("GET", "http://venture.test/api",
	                                CLAWT_HTTP_NO_CREDENTIALS);
	late.session = session;
	late.message = second;
	late.reply = two;
	g_timeout_add(800, send_across_the_deadline, &late);

	answered = wait_for(two, 6);
	if (answered)
		g_assert_cmpuint(two->status, ==, 200);

	soup_session_abort(session);
	while (g_main_context_iteration(NULL, FALSE))
		;

	g_free(one);
	if (held->done)
		g_free(held);
	if (two->done)
		g_free(two);

	return answered;
}

static void
test_pooled_connection_survives_its_timer(void)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(SoupServer) server = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(SoupSession) control = NULL;
	g_autoptr(SoupSession) ours = NULL;
	g_autoptr(GError) error = NULL;
	RaceServer state;
	gboolean control_answered;
	guint i;

	if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
		g_test_skip("needs CLAWT_TEST_INTEGRATION; sleeps across a "
		            "libsoup timer to reproduce VENTURE #396");
		return;
	}

	dir = g_dir_make_tmp("clawt-http-XXXXXX", NULL);
	path = g_build_filename(dir, "server.sock", NULL);
	server = soup_server_new(NULL, NULL);
	address = g_unix_socket_address_new(path);
	state.held = g_ptr_array_new_with_free_func(g_object_unref);

	soup_server_add_handler(server, NULL, race_handler, &state, NULL);
	g_assert_true(soup_server_listen(server, address, 0, &error));
	g_assert_no_error(error);

	/*
	 * The control is libsoup's own session with a one-second timer.  If
	 * it answers, this libsoup (or this GLib) no longer loses the
	 * connection, and the arm below would prove nothing: say so.
	 */
	control = soup_session_new_with_options("remote-connectable", address,
	                                        "idle-timeout", 1,
	                                        NULL);
	control_answered = run_race(control);

	ours = clawt_http_session_new_with_options("remote-connectable",
	                                           address, NULL);
	g_assert_true(run_race(ours));

	for (i = 0; i < state.held->len; i++)
		soup_server_message_unpause(g_ptr_array_index(state.held, i));
	soup_server_disconnect(server);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_ptr_array_unref(state.held);
	clawt_test_remove_tree(dir);

	if (control_answered)
		g_test_skip("libsoup's own session did not lose the connection "
		            "here; the race is not reproduced on this libsoup");
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/http-session/idle-timer-off", test_idle_timer_is_off);
	g_test_add_func("/http-session/pooled-connection-survives-its-timer",
	                test_pooled_connection_survives_its_timer);

	return g_test_run();
}
