/*
 * test-session-age.c - A session's age, kept across restarts, and the
 *                      reset done off the daemon's loop (VENTURE #225)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The router's half -- when an old session is dropped, never under a
 * turn, once for both reasons -- is in tests/test-context-bound.c.  This
 * is the daemon's: the start time on the disk (sessions/started-at),
 * read back at start so a restart does not make an old session young,
 * and the clear that drops a session running on the session worker
 * while the loop goes on and the agent's next delivery waits for it.
 */

#include <clawtilla.h>
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"

/* fresh_clear_delay_ms and session_io: the daemon's test seams. */
#include "core/clawt-daemon-private.h"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	GMainContext *context;
	ClawtDaemon  *daemon;
	GSocket      *far_end;     /* the agent's end of its link */
	gint64        offset;      /* the router's clock, ahead of real */
} Fixture;

#define LEAD_FLEET(minutes) \
	"agents:\n" \
	"  - id: lead\n    session:\n      routing_mode: agent\n" \
	"      max_age_minutes: " minutes "\n"

static gint64
fixture_clock(gpointer user_data)
{
	Fixture *fixture = user_data;

	return g_get_real_time() / G_USEC_PER_SEC + fixture->offset;
}

/*
 * A config pinned inside the temporary directory, as test-daemon.c's
 * fixture is: no tailnet, and nothing of the developer's own fleet.
 */
static void
fixture_setup(Fixture *fixture, const gchar *agents_yaml)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-age-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"%s"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		agents_yaml, fixture->dir);
	g_file_set_contents(fixture->config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
}

/* A daemon on the fixture's config, started, its router on our clock. */
static void
fixture_start_daemon(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;

	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
	clawt_mailbox_router_set_clock(
		clawt_daemon_get_router(fixture->daemon), fixture_clock, fixture);
}

/*
 * Stops and drops the daemon.  The stop itself waits for session work:
 * what is on the disk when it returns is what the next daemon reads.
 */
static void
fixture_stop_daemon(Fixture *fixture)
{
	if (fixture->daemon == NULL)
		return;

	clawt_daemon_stop(fixture->daemon);
	g_assert_cmpuint(fixture->daemon->session_jobs, ==, 0);
	clawt_test_daemon_stopped();
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_object(&fixture->far_end);
}

static void
fixture_teardown(Fixture *fixture)
{
	fixture_stop_daemon(fixture);
	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);

	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);

	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

/* A socketpair the router's drain really writes into. */
static void
give_lead_a_link(Fixture *fixture)
{
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), "lead");
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	g_autoptr(GError) error = NULL;
	int fds[2];

	g_assert_nonnull(agent);
	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);

	near_end = g_socket_new_from_fd(fds[0], &error);
	g_assert_no_error(error);
	g_clear_object(&fixture->far_end);
	fixture->far_end = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);
	g_socket_set_blocking(fixture->far_end, FALSE);

	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);
}

/* Whatever the agent has been handed since the last call. */
static gchar *
read_all(Fixture *fixture)
{
	g_autoptr(GString) out = g_string_new(NULL);
	gchar buffer[16384];

	for (;;) {
		gssize got = g_socket_receive(fixture->far_end, buffer,
		                              sizeof(buffer), NULL, NULL);

		if (got <= 0)
			break;
		g_string_append_len(out, buffer, got);
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

/* The person says @body to lead, in their direct room. */
static void
say_to_lead(Fixture *fixture, const gchar *body)
{
	ClawtRoom *room = clawt_room_manager_get_direct(
		clawt_daemon_get_rooms(fixture->daemon), "lead", "user");
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(clawt_mailbox_router_send_to(
		clawt_daemon_get_router(fixture->daemon), "user",
		clawt_room_get_id(room), body, NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
}

/*
 * The person says @body to lead, and the loop runs until it reaches the
 * agent's end of the link, or 5 s.  The first delivery into a room is
 * held until the room's session directory has been made on a worker
 * (VENTURE #213), so it does not arrive during clawt_mailbox_router_send_to().
 */
static void
say_to_lead_and_wait(Fixture *fixture, const gchar *body)
{
	gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

	say_to_lead(fixture, body);
	while (g_get_monotonic_time() < deadline &&
	       g_socket_condition_check(fixture->far_end, G_IO_IN) == 0) {
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(2000);
	}
	g_assert_cmpuint(g_socket_condition_check(fixture->far_end, G_IO_IN),
	                 !=, 0);
}

/*
 * Ends lead's turn as its real end would: the busy flag falls, and the
 * mailbox's record of the delivery is closed -- left open, the next
 * daemon would hand the turn back as one a restart cut short.
 */
static void
end_turn(Fixture *fixture)
{
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), "lead");
	ClawtMailbox *mailbox = clawt_agent_get_mailbox(agent);
	g_autoptr(GPtrArray) open = clawt_mailbox_turn_list_open(mailbox);
	guint i;

	for (i = 0; open != NULL && i < open->len; i++) {
		ClawtTurnRecord *record = g_ptr_array_index(open, i);
		g_autoptr(GError) error = NULL;

		g_assert_true(clawt_mailbox_turn_close(mailbox, record->id, &error));
		g_assert_no_error(error);
	}

	clawt_agent_set_activity(agent, FALSE, NULL);
}

/* What sessions/started-at holds for lead; 0 when there is none. */
static gint64
kept_start(Fixture *fixture)
{
	g_autofree gchar *state_dir = clawt_config_agent_state_dir(
		clawt_daemon_get_config(fixture->daemon), "lead");

	return clawt_session_started_read(state_dir);
}

/* Iterates the loop until @want is on the disk, or gives up after 5 s. */
static gboolean
wait_for_kept(Fixture *fixture, gint64 want)
{
	gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

	while (g_get_monotonic_time() < deadline) {
		if (kept_start(fixture) == want)
			return TRUE;
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(5000);
	}

	return FALSE;
}

/* Iterates until the router's start time for lead is @want, or 5 s. */
static gboolean
wait_for_started(Fixture *fixture, gint64 want)
{
	gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	ClawtMailboxRouter *router = clawt_daemon_get_router(fixture->daemon);

	while (g_get_monotonic_time() < deadline) {
		if (clawt_mailbox_router_get_session_started(router, "lead") == want)
			return TRUE;
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(5000);
	}

	return FALSE;
}

/* ── Kept across a restart ───────────────────────────────────────── */

/*
 * The first turn's time is kept on the disk and read back by the next
 * daemon, so the session -- which libreclaw resumes after a restart --
 * keeps its age: past the limit after the restart, it is dropped.  And
 * a first turn noted by the new daemon before its read lands does not
 * make the session young either.
 */
static void
test_the_start_survives_a_restart(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *delivered = NULL;
	gint64 first;

	fixture_setup(&fixture, LEAD_FLEET("1"));

	/*
	 * The first daemon: lead's first turn, kept on the disk -- in lead's
	 * state directory, which the start's render makes on a worker.  An
	 * agent is only running once it has; without one the start is not kept.
	 */
	fixture_start_daemon(&fixture);
	clawt_daemon_render_flush(fixture.daemon);
	give_lead_a_link(&fixture);
	say_to_lead_and_wait(&fixture, "good morning");
	first = clawt_mailbox_router_get_session_started(
		clawt_daemon_get_router(fixture.daemon), "lead");
	g_assert_cmpint(first, >, 0);
	g_assert_cmpint(first, <=, fixture_clock(&fixture));
	g_assert_true(wait_for_kept(&fixture, first));
	/* Between turns: a turn cut short by the stop would be handed back. */
	end_turn(&fixture);
	fixture_stop_daemon(&fixture);

	/* The second, 30 s on: it reads the age back, it does not start one. */
	fixture.offset = 30;
	fixture_start_daemon(&fixture);
	g_assert_true(wait_for_started(&fixture, first));
	give_lead_a_link(&fixture);
	say_to_lead_and_wait(&fixture, "still here");
	delivered = read_all(&fixture);
	g_assert_nonnull(strstr(delivered, "still here"));
	g_assert_null(strstr(delivered, "This is a fresh session"));
	g_assert_cmpint(clawt_mailbox_router_get_session_started(
		clawt_daemon_get_router(fixture.daemon), "lead"), ==, first);
	end_turn(&fixture);
	fixture_stop_daemon(&fixture);

	/*
	 * The third, 61 s after the first turn: its first delivery waits for
	 * the room's directory (VENTURE #213), so the read of the kept time
	 * may land before or after it.  Either way the older time wins --
	 * a first turn the router noted itself is replaced by the one the
	 * disk kept, and the disk keeps the older of the two.
	 */
	fixture.offset = 61;
	fixture_start_daemon(&fixture);
	give_lead_a_link(&fixture);
	say_to_lead_and_wait(&fixture, "right away");
	g_assert_true(wait_for_started(&fixture, first));
	g_assert_true(wait_for_kept(&fixture, first));
	end_turn(&fixture);

	/* Old by the first daemon's clock: the next delivery drops it. */
	say_to_lead(&fixture, "and now");
	g_assert_cmpuint(clawt_mailbox_router_get_session_generation(
		clawt_daemon_get_router(fixture.daemon), "lead"), ==, 1);

	fixture_teardown(&fixture);
}

/* ── The clear runs off the loop ─────────────────────────────────── */

typedef struct {
	guint  ticks;
	gint64 last;
	gint64 widest;   /* the longest gap between two ticks, in us */
} Ticks;

static gboolean
on_tick(gpointer user_data)
{
	Ticks *ticks = user_data;
	gint64 now = g_get_monotonic_time();

	if (ticks->last > 0)
		ticks->widest = MAX(ticks->widest, now - ticks->last);
	ticks->last = now;
	ticks->ticks++;

	return G_SOURCE_CONTINUE;
}

/*
 * An old session's clear takes 600 ms (a slow disk under the database):
 * meanwhile a 50 ms timer fires on time, every drain hands the agent
 * nothing -- not the old session, not a half-cleared one -- and the
 * delivery that was waiting arrives only once the clear is over,
 * opening with the brief.  The clear takes the kept start time with it,
 * and the new session's first turn is kept in its place.
 *
 * clawt-test: serial /session-age/daemon/clear-does-not-hold-the-loop
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_the_clear_does_not_hold_the_loop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GString) delivered = g_string_new(NULL);
	ClawtMailboxRouter *router;
	Ticks ticks = { 0 };
	GSource *timer;
	gint64 first;
	gint64 asked;
	gint64 arrived = 0;
	gint64 deadline;

	fixture_setup(&fixture, LEAD_FLEET("1"));
	fixture_start_daemon(&fixture);
	fixture.daemon->fresh_clear_delay_ms = 600;
	router = clawt_daemon_get_router(fixture.daemon);
	give_lead_a_link(&fixture);

	say_to_lead_and_wait(&fixture, "good morning");
	first = clawt_mailbox_router_get_session_started(router, "lead");
	g_assert_cmpint(first, >, 0);
	g_assert_true(wait_for_kept(&fixture, first));
	g_free(read_all(&fixture));
	end_turn(&fixture);

	timer = g_timeout_source_new(50);
	g_source_set_callback(timer, on_tick, &ticks, NULL);
	g_source_attach(timer, fixture.context);

	/* A minute on: this delivery finds the session too old. */
	fixture.offset = 61;
	asked = g_get_monotonic_time();
	say_to_lead(&fixture, "after a minute");
	g_assert_cmpuint(clawt_mailbox_router_get_session_generation(router,
		"lead"), ==, 1);

	deadline = asked + 5 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline &&
	       strstr(delivered->str, "after a minute") == NULL) {
		g_autofree gchar *got = NULL;

		g_main_context_iteration(fixture.context, TRUE);

		/* Asked over and over while the clear runs: nothing goes. */
		clawt_mailbox_router_drain(router, "lead");
		got = read_all(&fixture);
		if (*got != '\0' && arrived == 0)
			arrived = g_get_monotonic_time();
		g_string_append(delivered, got);
	}

	g_source_destroy(timer);
	g_source_unref(timer);

	g_test_message("delivered after %" G_GINT64_FORMAT " ms; %u ticks, "
	               "widest gap %" G_GINT64_FORMAT " ms",
	               (arrived - asked) / 1000, ticks.ticks,
	               ticks.widest / 1000);

	/* Nothing reached the agent until the clear was over... */
	g_assert_cmpint(arrived, >, 0);
	g_assert_cmpint(arrived - asked, >=, 600 * G_TIME_SPAN_MILLISECOND);
	g_assert_nonnull(strstr(delivered->str, "This is a fresh session"));
	g_assert_nonnull(strstr(delivered->str, "after a minute"));

	/* ...and the loop went on meanwhile, on time. */
	g_assert_cmpuint(ticks.ticks, >=, 8);
	g_assert_cmpint(ticks.widest, <, 250 * G_TIME_SPAN_MILLISECOND);

	/* The new session's first turn is the one kept now. */
	{
		gint64 second = clawt_mailbox_router_get_session_started(router,
		                                                         "lead");

		g_assert_cmpint(second, >=, first + 61);
		g_assert_true(wait_for_kept(&fixture, second));
	}

	fixture_teardown(&fixture);
}

/*
 * A fresh session's clear runs on the session worker and hands back to
 * the daemon's context.  Nobody is iterating it, so session_jobs is
 * still the clear when the session file has already gone, and the next
 * iteration on this thread is what drops it (VENTURE #1153).
 *
 * The daemon's context is the global default, and this thread does not
 * own it while the worker hands back.  On glib 2.88 a worker with no
 * thread-default acquires that context and g_main_context_invoke() runs
 * the hand-back on the worker.  A private context is never that
 * thread-default, so invoke queues and the test would pass on the code
 * it catches.  Owning the context does the same.
 */
static gboolean
hand_back_wake(gpointer data)
{
	(void)data;

	return G_SOURCE_CONTINUE;
}

static void
test_the_hand_back_waits_for_iteration(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *other = NULL;
	g_autofree gchar *sessions = NULL;
	g_autofree gchar *yaml = NULL;
	ClawtAgent *agent;
	GSource *wake;
	gint64 deadline;

	/*
	 * fixture_setup pushes a private context.  Drop that push and run
	 * the daemon on the global default instead, without pushing it.
	 * The default is not unref'd (transfer none).  daemon_new holds
	 * its own ref, dropped when the daemon goes.
	 */
	fixture_setup(&fixture, LEAD_FLEET("60") "  - id: other\n");
	g_main_context_pop_thread_default(fixture.context);
	g_main_context_unref(fixture.context);
	fixture.context = g_main_context_default();
	fixture_start_daemon(&fixture);

	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (fixture.daemon->session_jobs > 0 &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, TRUE);
	g_assert_cmpuint(fixture.daemon->session_jobs, ==, 0);

	clawt_daemon_render_flush(fixture.daemon);
	other = clawt_config_agent_state_dir(fixture.daemon->config, "other");
	sessions = g_build_filename(other, "sessions", NULL);
	g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);
	yaml = g_build_filename(sessions, "sessions.yaml", NULL);
	g_assert_true(g_file_set_contents(yaml, "sessions: []\n", -1, NULL));

	agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture.daemon), "other");
	g_assert_nonnull(agent);
	g_assert_cmpint(clawt_agent_get_state(agent), ==,
	                CLAWT_AGENT_STATE_STOPPED);

	{
		gboolean acquirable = g_main_context_acquire(fixture.context);

		g_test_message("default context acquirable %d", acquirable);
		if (acquirable)
			g_main_context_release(fixture.context);
		g_assert_true(acquirable);
	}
	fixture.daemon->fresh_clear_delay_ms = 400;
	clawt_daemon_fresh_session(fixture.daemon, "other");

	/*
	 * Dispatches the idle that queues the clear, and releases the
	 * context again.  Shorter than the clear's delay, so the worker
	 * is still in that delay when this returns.
	 */
	wake = g_timeout_source_new(50);
	g_source_set_callback(wake, hand_back_wake, NULL, NULL);
	g_source_attach(wake, fixture.context);
	g_main_context_iteration(fixture.context, TRUE);
	g_source_destroy(wake);
	g_source_unref(wake);
	g_assert_cmpuint(fixture.daemon->session_jobs, ==, 1);

	deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	while (g_file_test(yaml, G_FILE_TEST_EXISTS) &&
	       g_get_monotonic_time() < deadline)
		g_usleep(20 * 1000);
	g_assert_false(g_file_test(yaml, G_FILE_TEST_EXISTS));

	/* The clear returns, then the hand-back.  This covers that call. */
	g_usleep(300 * 1000);
	g_test_message("session_jobs %u after the clear, before another "
	               "iteration", fixture.daemon->session_jobs);
	g_assert_cmpuint(fixture.daemon->session_jobs, ==, 1);

	wake = g_timeout_source_new(1000);
	g_source_set_callback(wake, hand_back_wake, NULL, NULL);
	g_source_attach(wake, fixture.context);
	deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
	while (fixture.daemon->session_jobs > 0 &&
	       g_get_monotonic_time() < deadline)
		g_main_context_iteration(fixture.context, TRUE);
	g_source_destroy(wake);
	g_source_unref(wake);
	g_assert_cmpuint(fixture.daemon->session_jobs, ==, 0);

	/*
	 * Nothing was pushed, so fixture_teardown's pop would pop some
	 * other context.  Stop drains this one; the default stays.
	 */
	fixture_stop_daemon(&fixture);
	fixture.context = NULL;
	if (fixture.dir != NULL)
		clawt_test_remove_tree(fixture.dir);
	g_free(fixture.dir);
	g_free(fixture.config_path);
}

/* ── What runs or waits on a channel the daemon does not carry ───── */

/* As LEAD_FLEET, and a second agent of ours that is on Matrix. */
#define MATRIX_FLEET \
	LEAD_FLEET("1") \
	"  - id: beta\n" \
	"    integrations:\n" \
	"      matrix:\n" \
	"        enabled: true\n" \
	"        homeserver: https://example.org\n" \
	"        user_id: \"@beta:example.org\"\n" \
	"        access_token: {env: CLAWT_TEST_FAKE_TOKEN}\n"

#define TURN(id, rest) \
	"{\"v\":1,\"kind\":\"chat.turn\",\"payload\":{\"turn\":\"" id "\"," \
	rest "}}\n"
#define ON_MATRIX(sender) \
	"\"room_id\":\"!a:example.org\",\"channel\":\"matrix\"," \
	"\"sender\":\"" sender "\""
#define BEGUN   "\"running\":true," ON_MATRIX("@person:example.org")
#define WAITING "\"running\":false,\"waiting\":true," \
	ON_MATRIX("@person:example.org")
#define OVER    "\"running\":false"

/* Writes @lines as lead's libreclaw, on the link link_lead() made. */
static void
lead_sends(Fixture *fixture, const gchar *lines)
{
	g_assert_cmpint(g_socket_send(fixture->far_end, lines, strlen(lines),
	                              NULL, NULL), ==, (gssize)strlen(lines));
}

/* Runs the loop until lead has been sent @text, or 5 s; what it was sent. */
static gchar *
wait_for_text(Fixture *fixture, const gchar *text)
{
	gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	g_autoptr(GString) heard = g_string_new(NULL);

	while (strstr(heard->str, text) == NULL) {
		g_autofree gchar *got = NULL;

		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		while (g_main_context_iteration(fixture->context, FALSE))
			;
		got = read_all(fixture);
		g_string_append(heard, got);
		g_usleep(2000);
	}

	return g_string_free(g_steal_pointer(&heard), FALSE);
}

/* Until the daemon has read all that lead sent: a ping's answer. */
static gchar *
settle(Fixture *fixture)
{
	lead_sends(fixture, "{\"v\":1,\"kind\":\"control.ping\"}\n");
	return wait_for_text(fixture, "control.pong");
}

/* lead's libreclaw connects, its hello with @more members. */
static void
link_lead(Fixture *fixture, const gchar *more)
{
	g_autoptr(GSocketAddress) address =
		g_unix_socket_address_new(fixture->daemon->link_socket);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *hello = NULL;

	clawt_daemon_render_flush(fixture->daemon);
	path = g_build_filename(fixture->dir, "state", "agents", "lead", "token",
	                        NULL);
	g_assert_true(g_file_get_contents(path, &token, NULL, NULL));
	g_strstrip(token);

	g_clear_object(&fixture->far_end);
	fixture->far_end = g_socket_new(G_SOCKET_FAMILY_UNIX,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, &error);
	g_assert_no_error(error);
	g_socket_connect(fixture->far_end, address, NULL, &error);
	g_assert_no_error(error);
	g_socket_set_blocking(fixture->far_end, FALSE);

	hello = g_strdup_printf("{\"v\":1,\"kind\":\"control.hello\",\"payload\":"
	                        "{\"agent_id\":\"lead\",\"token\":\"%s\"%s}}\n",
	                        token, more);
	lead_sends(fixture, hello);
}

/* lead's libreclaw goes without a word, as one that was killed does. */
static void
unlink_lead(Fixture *fixture)
{
	ClawtAgent *agent = clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture->daemon), "lead");
	gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

	g_clear_object(&fixture->far_end);
	while (clawt_agent_get_link(agent) != NULL) {
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(1000);
	}
}

/* How often lead's session was dropped since the daemon started. */
static guint
drops(Fixture *fixture)
{
	return clawt_mailbox_router_get_session_generation(
		clawt_daemon_get_router(fixture->daemon), "lead");
}

/* A started daemon and a linked lead whose session is a minute old. */
static void
start_with_an_old_session(Fixture *fixture)
{
	g_autofree gchar *first = NULL;
	g_autofree gchar *rest = NULL;

	g_setenv("CLAWT_TEST_FAKE_TOKEN", "FAKE", TRUE);
	fixture_setup(fixture, MATRIX_FLEET);
	fixture_start_daemon(fixture);
	link_lead(fixture, "");
	say_to_lead(fixture, "good morning");
	first = wait_for_text(fixture, "good morning");
	end_turn(fixture);
	rest = settle(fixture);
	fixture->offset = 61;
}

/* Everything lead has sent is read, and its session is still the old one. */
static void
assert_not_dropped(Fixture *fixture)
{
	g_autofree gchar *heard = settle(fixture);

	g_assert_cmpuint(drops(fixture), ==, 0);
	g_assert_null(strstr(heard, "the next thing"));
}

/* And now the delivery that waited goes, with nothing else asking. */
static void
assert_dropped_and_delivered(Fixture *fixture)
{
	g_autofree gchar *heard = wait_for_text(fixture, "the next thing");

	g_assert_nonnull(strstr(heard, "This is a fresh session"));
	g_assert_cmpuint(drops(fixture), ==, 1);
}

/*
 * The end of a turn on Matrix hands over what waited for it.  Nothing
 * else drains the mailbox then, and the delivery sat there.
 */
static void
test_the_end_of_a_channel_turn_hands_over(void)
{
	Fixture fixture = { 0 };

	start_with_an_old_session(&fixture);
	lead_sends(&fixture, TURN("t-1", BEGUN) TURN("t-2", BEGUN));
	g_free(settle(&fixture));
	say_to_lead(&fixture, "the next thing");
	assert_not_dropped(&fixture);

	/* Two at once, and the last of them to end is the one that counts. */
	lead_sends(&fixture, TURN("t-1", OVER));
	assert_not_dropped(&fixture);
	lead_sends(&fixture, TURN("t-2", OVER));
	assert_dropped_and_delivered(&fixture);

	fixture_teardown(&fixture);
}

/*
 * A message behind the running turn holds the drop over the gap between
 * the two turns, and one that never gets a turn lets go of it.
 */
static void
test_a_waiting_message_holds_the_drop(void)
{
	Fixture fixture = { 0 };

	start_with_an_old_session(&fixture);
	lead_sends(&fixture, TURN("t-1", BEGUN) TURN("t-2", WAITING)
	                     TURN("t-3", WAITING));
	g_free(settle(&fixture));
	say_to_lead(&fixture, "the next thing");
	lead_sends(&fixture, TURN("t-1", OVER));
	assert_not_dropped(&fixture);
	lead_sends(&fixture, TURN("t-2", BEGUN));
	assert_not_dropped(&fixture);
	lead_sends(&fixture, TURN("t-2", OVER));
	assert_not_dropped(&fixture);
	lead_sends(&fixture, TURN("t-3", OVER));
	assert_dropped_and_delivered(&fixture);

	fixture_teardown(&fixture);
}

/* One of our own agents writing on Matrix: no person's turn, but a turn. */
static void
test_a_fleet_agents_channel_turn_holds_the_drop(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *lead;

	start_with_an_old_session(&fixture);
	lead = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
	                               "lead");
	lead_sends(&fixture, TURN("t-1", "\"running\":true,"
	                          ON_MATRIX("@beta:example.org")));
	g_free(settle(&fixture));
	g_assert_true(clawt_agent_is_channel_busy(lead));
	g_assert_false(clawt_agent_has_channel_turn(lead, NULL));
	g_assert_false(clawt_agent_has_channel_turn(lead, "!a:example.org"));

	say_to_lead(&fixture, "the next thing");
	assert_not_dropped(&fixture);
	lead_sends(&fixture, TURN("t-1", OVER));
	assert_dropped_and_delivered(&fixture);

	fixture_teardown(&fixture);
}

/*
 * A libreclaw that dies with a message in it says nothing of it again.
 * What it told of goes with its link, or no session of the agent's would
 * be dropped any more.
 */
static void
test_a_lost_link_releases_the_drop(void)
{
	Fixture fixture = { 0 };

	start_with_an_old_session(&fixture);
	lead_sends(&fixture, TURN("t-1", BEGUN) TURN("t-2", WAITING));
	g_free(settle(&fixture));
	say_to_lead(&fixture, "the next thing");
	assert_not_dropped(&fixture);

	unlink_lead(&fixture);
	g_assert_false(clawt_agent_is_channel_busy(clawt_agent_manager_get(
		clawt_daemon_get_agents(fixture.daemon), "lead")));
	link_lead(&fixture, "");
	assert_dropped_and_delivered(&fixture);

	fixture_teardown(&fixture);
}

/* A new link in place of one the daemon never saw close, likewise. */
static void
test_a_replaced_link_releases_the_drop(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GSocket) old = NULL;

	start_with_an_old_session(&fixture);
	lead_sends(&fixture, TURN("t-1", WAITING));
	g_free(settle(&fixture));
	say_to_lead(&fixture, "the next thing");
	assert_not_dropped(&fixture);

	old = g_steal_pointer(&fixture.far_end);
	link_lead(&fixture, "");
	assert_dropped_and_delivered(&fixture);

	fixture_teardown(&fixture);
}

/*
 * The backlog goes out as the hello is read, and with it an old session:
 * a libreclaw that only lost its link names what it has in the hello, for
 * the frames that say so again come behind it.
 */
static void
test_a_hello_that_names_turns_holds_the_drop(void)
{
	Fixture fixture = { 0 };

	start_with_an_old_session(&fixture);
	unlink_lead(&fixture);
	say_to_lead(&fixture, "the next thing");

	link_lead(&fixture, ",\"turns\":[3,{\"turn\":\"t-1\"," BEGUN "},"
	                    "{\"turn\":\"t-2\"," WAITING "}]");
	assert_not_dropped(&fixture);
	lead_sends(&fixture, TURN("t-1", BEGUN) TURN("t-2", WAITING)
	                     TURN("t-2", OVER));
	assert_not_dropped(&fixture);
	lead_sends(&fixture, TURN("t-1", OVER));
	assert_dropped_and_delivered(&fixture);

	fixture_teardown(&fixture);
}

/* ── A stop right after ──────────────────────────────────────────── */

/*
 * VENTURE #1032.  The daemon stops with a slow clear on the session worker
 * and a session's start queued behind it.  Its process exits when the stop
 * returns, so both are on the disk by then: a clear lost there had the
 * agent go on with the conversation it was being taken out of, and a lost
 * start made its session young again.
 */
static void
test_a_stop_keeps_session_work(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *lead = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;
	gint64 first;

	fixture_setup(&fixture, LEAD_FLEET("60") "  - id: other\n");
	fixture_start_daemon(&fixture);
	/* The start's render makes the agents' directories. */
	clawt_daemon_render_flush(fixture.daemon);
	lead = clawt_config_agent_state_dir(fixture.daemon->config, "lead");
	other = clawt_config_agent_state_dir(fixture.daemon->config, "other");
	g_assert_cmpint(clawt_session_started_keep(other, 1000, &error), ==, 1000);
	g_assert_no_error(error);
	yaml = g_build_filename(other, "sessions", "sessions.yaml", NULL);
	g_assert_true(g_file_set_contents(yaml, "sessions: []\n", -1, NULL));
	path = clawt_session_started_path(other);

	fixture.daemon->fresh_clear_delay_ms = 400;
	give_lead_a_link(&fixture);
	clawt_daemon_fresh_session(fixture.daemon, "other");
	say_to_lead_and_wait(&fixture, "just before the restart");
	first = clawt_mailbox_router_get_session_started(
		clawt_daemon_get_router(fixture.daemon), "lead");
	g_assert_cmpint(first, >, 0);

	clawt_daemon_stop(fixture.daemon);
	g_assert_cmpint(clawt_session_started_read(lead), ==, first);
	g_assert_false(g_file_test(yaml, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

	fixture_teardown(&fixture);
}

/* ── On the disk ─────────────────────────────────────────────────── */

/*
 * sessions/started-at keeps the older of two start times, reads back
 * nothing from a file that is not one positive number, and goes with
 * the session when it is cleared.
 */
static void
test_the_kept_start_time(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-age-XXXXXX", NULL);
	g_autofree gchar *path = clawt_session_started_path(dir);
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(clawt_session_started_read(dir), ==, 0);

	g_assert_cmpint(clawt_session_started_keep(dir, 2000, &error), ==, 2000);
	g_assert_no_error(error);
	g_assert_cmpint(clawt_session_started_read(dir), ==, 2000);

	/* A later first turn does not replace an older start; an earlier one does. */
	g_assert_cmpint(clawt_session_started_keep(dir, 3000, &error), ==, 2000);
	g_assert_cmpint(clawt_session_started_keep(dir, 1000, &error), ==, 1000);
	g_assert_cmpint(clawt_session_started_read(dir), ==, 1000);

	/* Not one positive number: none. */
	g_assert_true(g_file_set_contents(path, "12abc\n", -1, NULL));
	g_assert_cmpint(clawt_session_started_read(dir), ==, 0);
	g_assert_true(g_file_set_contents(path, "-4\n", -1, NULL));
	g_assert_cmpint(clawt_session_started_read(dir), ==, 0);

	/* Cleared with the session. */
	g_assert_cmpint(clawt_session_started_keep(dir, 500, &error), ==, 500);
	clawt_session_clear(dir, &error);
	g_assert_no_error(error);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
	g_assert_cmpint(clawt_session_started_read(dir), ==, 0);

	/*
	 * A state directory that is gone -- the agent removed while the
	 * write was queued -- is refused, and not made again.
	 */
	{
		g_autofree gchar *gone = g_build_filename(dir, "gone", NULL);

		g_assert_cmpint(clawt_session_started_keep(gone, 700, &error), ==, 0);
		g_assert_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
		g_clear_error(&error);
		g_assert_false(g_file_test(gone, G_FILE_TEST_EXISTS));
	}

	clawt_test_remove_tree(dir);
}

/*
 * An agent removed while its session's start is being written is not a
 * fault, wherever between the look and the write it goes: the caller warns
 * about every error but "not there".  A warning about a directory a test
 * had removed failed two unrelated suites on a loaded machine.
 */
typedef struct {
	gchar *root;
	gchar *state;
	gint   stop;
} Remover;

static gpointer
remove_and_make(gpointer data)
{
	Remover *remover = data;

	while (!g_atomic_int_get(&remover->stop)) {
		clawt_remove_tree(remover->state, remover->root, NULL);
		g_mkdir(remover->state, 0700);
	}

	return NULL;
}

static void
test_removed_while_keeping(void)
{
	g_autofree gchar *fault = NULL;
	Remover remover = { NULL, NULL, 0 };
	GThread *thread;
	gint i;

	remover.root = g_dir_make_tmp("clawt-age-XXXXXX", NULL);
	remover.state = g_build_filename(remover.root, "beta", NULL);
	g_mkdir(remover.state, 0700);
	thread = g_thread_new("remover", remove_and_make, &remover);

	for (i = 0; i < 20000 && fault == NULL; i++) {
		g_autoptr(GError) error = NULL;

		clawt_session_started_keep(remover.state, 1000 + i, &error);
		if (error != NULL &&
		    !g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
			fault = g_strdup(error->message);
	}

	g_atomic_int_set(&remover.stop, 1);
	g_thread_join(thread);
	clawt_test_remove_tree(remover.root);
	g_free(remover.state);
	g_free(remover.root);

	g_assert_cmpstr(fault, ==, NULL);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/session-age/kept-start-time",
	                test_the_kept_start_time);
	g_test_add_func("/session-age/daemon/start-survives-a-restart",
	                test_the_start_survives_a_restart);
	g_test_add_func("/session-age/daemon/clear-does-not-hold-the-loop",
	                test_the_clear_does_not_hold_the_loop);
	g_test_add_func("/session-age/daemon/hand-back-waits-for-iteration",
	                test_the_hand_back_waits_for_iteration);
	g_test_add_func("/session-age/daemon/a-stop-keeps-session-work",
	                test_a_stop_keeps_session_work);

	g_test_add_func("/session-age/removed-while-keeping",
	                test_removed_while_keeping);

	g_test_add_func("/session-age/channel/end-hands-over",
	                test_the_end_of_a_channel_turn_hands_over);
	g_test_add_func("/session-age/channel/waiting-message",
	                test_a_waiting_message_holds_the_drop);
	g_test_add_func("/session-age/channel/fleet-agents-turn",
	                test_a_fleet_agents_channel_turn_holds_the_drop);
	g_test_add_func("/session-age/channel/lost-link-releases",
	                test_a_lost_link_releases_the_drop);
	g_test_add_func("/session-age/channel/replaced-link-releases",
	                test_a_replaced_link_releases_the_drop);
	g_test_add_func("/session-age/channel/hello-names-turns",
	                test_a_hello_that_names_turns_holds_the_drop);

	return g_test_run();
}
