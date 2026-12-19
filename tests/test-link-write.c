/*
 * test-link-write.c - An agent that stops reading cannot hold the daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * ClawtLink wrote every frame with a blocking write on the daemon's main
 * context, so an agent whose socket buffer had filled stopped every
 * client, agent and timer at the next frame (VENTURE #607).  These drive
 * a real socketpair whose far end is not read:
 *
 *  - sends return at once while the agent reads nothing, and the loop's
 *    own timer keeps firing;
 *  - past the queue's bound the link is dropped, not grown;
 *  - held output that nobody takes for the stall time drops the link;
 *  - frames arrive whole and in order when the agent reads slowly.
 *
 * Each test has a watchdog thread that shuts the far end down after ten
 * seconds, so a write that does block -- the defect -- fails the test
 * instead of hanging it.  The first two bound wall-clock time (sends
 * well under the watchdog, a timer's ticks while the stall runs out),
 * so they run alone after the parallel suite.
 *
 * clawt-test: serial /link-write/full-socket-queues-then-drops
 * clawt-test: serial /link-write/stalled-agent-is-dropped
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "clawt-test-util.h"

typedef struct {
	ClawtLink *link;
	GSocket   *far_end;
	GThread   *watchdog;
	GMutex     lock;
	GCond      cond;
	gboolean   finished;
	gboolean   closed;
	guint      ticks;
} Fixture;

/* Ends a blocked write after ten seconds: a failure, never a hang. */
static gpointer
watchdog_thread(gpointer data)
{
	Fixture *fixture = data;
	gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;

	g_mutex_lock(&fixture->lock);
	while (!fixture->finished)
		if (!g_cond_wait_until(&fixture->cond, &fixture->lock, deadline))
			break;
	if (!fixture->finished)
		shutdown(g_socket_get_fd(fixture->far_end), SHUT_RDWR);
	g_mutex_unlock(&fixture->lock);

	return NULL;
}

/*
 * The drop is logged as a warning, which a test makes fatal; here it is
 * the expected outcome, so warnings are let through (criticals still
 * abort) and the drop is asserted on the link itself.
 */
static void
on_closed(ClawtLink *link, gpointer data)
{
	Fixture *fixture = data;

	(void)link;
	fixture->closed = TRUE;
}

static gboolean
on_tick(gpointer data)
{
	Fixture *fixture = data;

	fixture->ticks++;
	return G_SOURCE_CONTINUE;
}

/*
 * A link on a socketpair with small buffers, so a few frames fill it.
 * The far end is never read unless a test reads it.
 */
static void
fixture_setup(Fixture *fixture)
{
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GError) error = NULL;
	int fds[2];
	int small = 4096;

	memset(fixture, 0, sizeof(*fixture));
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	g_mutex_init(&fixture->lock);
	g_cond_init(&fixture->cond);

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	g_assert_cmpint(setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &small,
	                           sizeof(small)), ==, 0);
	g_assert_cmpint(setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &small,
	                           sizeof(small)), ==, 0);

	near_end = g_socket_new_from_fd(fds[0], &error);
	g_assert_no_error(error);
	fixture->far_end = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);

	connection = g_socket_connection_factory_create_connection(near_end);
	fixture->link = clawt_link_new(connection);
	g_signal_connect(fixture->link, "closed", G_CALLBACK(on_closed),
	                 fixture);

	fixture->watchdog = g_thread_new("watchdog", watchdog_thread, fixture);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_mutex_lock(&fixture->lock);
	fixture->finished = TRUE;
	g_cond_signal(&fixture->cond);
	g_mutex_unlock(&fixture->lock);
	g_thread_join(fixture->watchdog);

	g_clear_object(&fixture->link);
	g_clear_object(&fixture->far_end);

	/* the link's sources go with it; let the context settle */
	while (g_main_context_iteration(NULL, FALSE))
		;

	g_mutex_clear(&fixture->lock);
	g_cond_clear(&fixture->cond);
}

/* One error frame of about @size bytes, as any frame to the agent. */
static void
send_sized(Fixture *fixture, gsize size, guint n)
{
	g_autofree gchar *text = g_strnfill(size, 'x');
	g_autofree gchar *message = g_strdup_printf("n=%u %s", n, text);

	clawt_link_send_error(fixture->link, 500, message);
}

/*
 * Frames go on being accepted at once while the agent reads nothing,
 * a timer on the loop keeps firing, and output past the bound drops the
 * link rather than growing without end.
 */
static void
test_a_full_socket_queues_and_then_drops(void)
{
	Fixture fixture;
	GSource *tick;
	gint64 started;
	guint n;

	fixture_setup(&fixture);
	clawt_link_set_write_limits(fixture.link, 256 * 1024, 60000);

	tick = g_timeout_source_new(10);
	g_source_set_callback(tick, on_tick, &fixture, NULL);
	g_source_attach(tick, NULL);

	started = g_get_monotonic_time();

	for (n = 0; n < 64 && clawt_link_is_open(fixture.link); n++) {
		send_sized(&fixture, 16 * 1024, n);
		g_main_context_iteration(NULL, FALSE);
	}

	/* nothing waited on the agent; a blocked write waits for the watchdog */
	g_assert_cmpint(g_get_monotonic_time() - started, <,
	                5 * G_TIME_SPAN_SECOND);

	/* 64 frames of 16 KiB do not fit 256 KiB: dropped on the way */
	g_assert_false(clawt_link_is_open(fixture.link));
	g_assert_true(fixture.closed);
	g_assert_cmpuint(clawt_link_get_queued_bytes(fixture.link), ==, 0);

	g_source_destroy(tick);
	g_source_unref(tick);
	fixture_teardown(&fixture);
}

/*
 * Output that sits with nothing taken for the stall time drops the link,
 * while the loop's own timer goes on firing.
 */
static void
test_a_stalled_agent_is_dropped(void)
{
	Fixture fixture;
	GSource *tick;
	gint64 deadline;
	guint n;

	fixture_setup(&fixture);
	clawt_link_set_write_limits(fixture.link, 0, 300);

	for (n = 0; n < 16 && clawt_link_get_queued_bytes(fixture.link) == 0;
	     n++)
		send_sized(&fixture, 8 * 1024, n);

	g_assert_true(clawt_link_is_open(fixture.link));
	g_assert_cmpuint(clawt_link_get_queued_bytes(fixture.link), >, 0);

	tick = g_timeout_source_new(10);
	g_source_set_callback(tick, on_tick, &fixture, NULL);
	g_source_attach(tick, NULL);

	deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
	while (!fixture.closed && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);

	g_assert_true(fixture.closed);
	g_assert_false(clawt_link_is_open(fixture.link));
	g_assert_cmpuint(fixture.ticks, >, 5);

	g_source_destroy(tick);
	g_source_unref(tick);
	fixture_teardown(&fixture);
}

/* Reads whatever the far end has, without waiting. */
static void
read_available(Fixture *fixture, GString *into)
{
	gchar buffer[65536];

	g_socket_set_blocking(fixture->far_end, FALSE);

	for (;;) {
		gssize got = g_socket_receive(fixture->far_end, buffer,
		                              sizeof(buffer), NULL, NULL);

		if (got <= 0)
			break;
		g_string_append_len(into, buffer, got);
	}
}

/*
 * Two hundred frames into a socket far smaller than them, read slowly:
 * every one arrives whole, once, in the order it was sent, and the link
 * stays up.
 */
static void
test_frames_arrive_in_order(void)
{
	Fixture fixture;
	g_autoptr(GString) got = g_string_new(NULL);
	g_auto(GStrv) lines = NULL;
	gint64 deadline;
	guint n;
	guint seen = 0;

	fixture_setup(&fixture);

	for (n = 0; n < 200; n++)
		send_sized(&fixture, 2048, n);

	g_assert_true(clawt_link_is_open(fixture.link));
	g_assert_cmpuint(clawt_link_get_queued_bytes(fixture.link), >, 0);

	deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
	while ((clawt_link_get_queued_bytes(fixture.link) > 0 ||
	        got->len == 0) && g_get_monotonic_time() < deadline) {
		read_available(&fixture, got);
		g_main_context_iteration(NULL, FALSE);
	}
	read_available(&fixture, got);

	g_assert_cmpuint(clawt_link_get_queued_bytes(fixture.link), ==, 0);
	g_assert_true(clawt_link_is_open(fixture.link));

	lines = g_strsplit(got->str, "\n", -1);
	for (n = 0; lines[n] != NULL; n++) {
		g_autofree gchar *want = NULL;

		if (*lines[n] == '\0')
			continue;

		want = g_strdup_printf("n=%u ", seen);
		g_assert_nonnull(strstr(lines[n], want));
		seen++;
	}
	g_assert_cmpuint(seen, ==, 200);

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/link-write/full-socket-queues-then-drops",
	                test_a_full_socket_queues_and_then_drops);
	g_test_add_func("/link-write/stalled-agent-is-dropped",
	                test_a_stalled_agent_is_dropped);
	g_test_add_func("/link-write/frames-arrive-in-order",
	                test_frames_arrive_in_order);

	return g_test_run();
}
