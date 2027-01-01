/*
 * test-restart-drain.c - A restart that does not cut the turns in flight
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #230.  Three halves:
 *
 *   - the stop drain: a stop request holds the fleet and quits only once
 *     no agent is busy, or at orchestration.restart_drain_seconds with a
 *     notice; a second request quits at once; the loop keeps iterating;
 *   - resume: a turn whose agent named its CLI session is carried on in
 *     that session with a short note, not handed over again, and not a
 *     second time;
 *   - the session id itself: written to the turn record from a worker;
 *   - one resume per room and session (VENTURE #456), however many open
 *     records a busy agent left behind in that room.
 *
 * Retrying a task a restart left with nothing carrying it is in
 * test-task-store.c, beside the reconciliation it changes.  The daemon
 * half includes core/clawt-daemon-private.h, as test-replay does.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "clawt-store-writer.h"
#include "core/clawt-daemon-private.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
	GSocket      *far_end;
} DaemonFixture;

/* Two agents, the drain cap at @drain seconds. */
static void
daemon_setup(
	DaemonFixture *fixture,
	gint           drain
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-drain-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf("daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"orchestration:\n  restart_drain_seconds: %d\n"
		"agents:\n"
		"  - id: beta\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n"
		"  - id: alpha\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir, drain);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));
	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));
}

static void
daemon_teardown(
	DaemonFixture *fixture
){
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_pointer(&fixture->context, g_main_context_unref);
	g_clear_object(&fixture->far_end);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

/* Whether clawt_daemon_run() would return now. */
static gboolean
quit_asked(
	DaemonFixture *fixture
){
	return g_atomic_int_get(&fixture->daemon->quit_requested) != 0;
}

/* A turn starts or ends, as the typing handler records it. */
static void
set_busy(
	DaemonFixture *fixture,
	const gchar   *agent_id,
	gboolean       busy
){
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents,
		agent_id);

	clawt_agent_set_activity(agent, busy, NULL);
	clawt_daemon_activity_refresh(fixture->daemon, agent_id);
}

/* A test timer on the daemon's own context, counting its ticks. */
static gboolean
on_tick(
	gpointer user_data
){
	guint *ticks = user_data;

	(*ticks)++;

	return G_SOURCE_CONTINUE;
}

static GSource *
start_ticker(
	DaemonFixture *fixture,
	guint         *ticks
){
	GSource *source = g_timeout_source_new(20);

	g_source_set_callback(source, on_tick, ticks, NULL);
	g_source_attach(source, fixture->context);

	return source;
}

/*
 * Iterates the daemon's context, blocking, until @done says so or
 * @seconds pass; a timeout source wakes the wait so it can never hang.
 */
static gboolean
on_wake(
	gpointer user_data
){
	gboolean *fired = user_data;

	*fired = TRUE;

	return G_SOURCE_REMOVE;
}

static void
iterate_for(
	DaemonFixture *fixture,
	guint          ms
){
	gboolean fired = FALSE;
	GSource *wake = g_timeout_source_new(ms);

	g_source_set_callback(wake, on_wake, &fired, NULL);
	g_source_attach(wake, fixture->context);

	while (!fired)
		g_main_context_iteration(fixture->context, TRUE);

	g_source_destroy(wake);
	g_source_unref(wake);
}

static gboolean
iterate_until_quit(
	DaemonFixture *fixture,
	guint          ms
){
	gboolean fired = FALSE;
	GSource *wake = g_timeout_source_new(ms);

	g_source_set_callback(wake, on_wake, &fired, NULL);
	g_source_attach(wake, fixture->context);

	while (!fired && !quit_asked(fixture))
		g_main_context_iteration(fixture->context, TRUE);

	g_source_destroy(wake);
	g_source_unref(wake);

	return quit_asked(fixture);
}

/* ── The stop drain ──────────────────────────────────────────────── */

/*
 * With a turn in flight a stop waits for it: the fleet is held, the loop
 * keeps going, and the stop lands only when the turn ends.
 */
static void
test_drain_waits_for_the_turn(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	GSource *ticker;
	guint ticks = 0;
	gint64 began;

	daemon_setup(&fixture, 30);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	set_busy(&fixture, "beta", TRUE);
	ticker = start_ticker(&fixture, &ticks);

	clawt_daemon_request_stop(fixture.daemon, FALSE);
	g_assert_true(clawt_daemon_is_draining(fixture.daemon));
	g_assert_false(quit_asked(&fixture));

	/*
	 * No new turn starts while it drains: the gate is closed on every
	 * runtime, and one built now is built closed.  (beta never started,
	 * so it has none yet; hold_reapply() is what a pause already uses.)
	 */
	g_assert_true(fixture.daemon->stop_draining);
	g_assert_true(clawt_agent_get_runtime(beta) == NULL ||
	              clawt_daemon_agent_held(beta));

	/* Half a second of loop: still draining, and the timer kept firing. */
	iterate_for(&fixture, 500);
	g_assert_false(quit_asked(&fixture));
	g_assert_cmpuint(ticks, >=, 5);

	/* The turn ends; the stop follows straight after. */
	began = g_get_monotonic_time();
	set_busy(&fixture, "beta", FALSE);
	g_assert_true(iterate_until_quit(&fixture, 5000));
	g_assert_cmpint(g_get_monotonic_time() - began, <, 5 * G_USEC_PER_SEC);

	/* In memory only: the next daemon is not started held. */
	{
		g_autofree gchar *record = g_build_filename(fixture.dir, "state",
			"hold.yaml", NULL);
		g_autofree gchar *text = NULL;

		if (g_file_get_contents(record, &text, NULL, NULL))
			g_assert_null(strstr(text, "fleet: true"));
	}

	g_source_destroy(ticker);
	g_source_unref(ticker);
	daemon_teardown(&fixture);
}

/* Counts the drain's notice as the bus carries it. */
static void
on_bus_event(
	ClawtEventBus *bus,
	ClawtEvent    *event,
	gpointer       user_data
){
	GPtrArray *seen = user_data;

	(void)bus;

	if (g_strcmp0(clawt_event_get_kind(event), "daemon.drain_timeout") == 0)
		g_ptr_array_add(seen, g_strdup(clawt_event_get_detail(event,
			"message")));
}

/*
 * A turn that does not end in time is cut at the cap, after a notice
 * that names the agent, and the notice reaches the operator's list.
 */
static void
test_drain_cap_posts_a_notice(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	GSource *ticker;
	guint ticks = 0;
	gint64 began;
	gulong handler;

	daemon_setup(&fixture, 1);
	handler = g_signal_connect(fixture.daemon->bus, "event",
		G_CALLBACK(on_bus_event), seen);
	set_busy(&fixture, "alpha", TRUE);
	ticker = start_ticker(&fixture, &ticks);

	began = g_get_monotonic_time();
	clawt_daemon_request_stop(fixture.daemon, FALSE);

	/* Not before the cap -- tolerant above, for a loaded machine. */
	iterate_for(&fixture, 500);
	g_assert_false(quit_asked(&fixture));
	g_assert_true(iterate_until_quit(&fixture, 10000));
	g_assert_cmpint(g_get_monotonic_time() - began, >=, 900 * 1000);
	g_assert_cmpuint(ticks, >=, 10);

	g_assert_cmpuint(seen->len, ==, 1);
	g_assert_nonnull(strstr(g_ptr_array_index(seen, 0), "alpha"));
	g_assert_nonnull(strstr(g_ptr_array_index(seen, 0),
		"restart_drain_seconds"));

	/* the notice is written on the store writer (VENTURE #369) */
	clawt_store_writer_flush();

	if (fixture.daemon->notices != NULL) {
		g_autoptr(GPtrArray) notices = clawt_notice_store_list(
			fixture.daemon->notices, NULL, FALSE, 0);
		guint i;
		gboolean found = FALSE;

		for (i = 0; i < notices->len; i++) {
			ClawtNotice *notice = g_ptr_array_index(notices, i);

			if (g_strcmp0(notice->event_kind, "daemon.drain_timeout") == 0)
				found = TRUE;
		}
		g_assert_true(found);
	}

	g_signal_handler_disconnect(fixture.daemon->bus, handler);
	g_source_destroy(ticker);
	g_source_unref(ticker);
	daemon_teardown(&fixture);
}

/* A second request while draining, or "now", quits at once. */
static void
test_drain_second_request_stops_now(void)
{
	DaemonFixture fixture = { 0 };

	daemon_setup(&fixture, 30);
	set_busy(&fixture, "beta", TRUE);

	clawt_daemon_request_stop(fixture.daemon, FALSE);
	iterate_for(&fixture, 100);
	g_assert_false(quit_asked(&fixture));

	clawt_daemon_request_stop(fixture.daemon, FALSE);
	g_assert_true(quit_asked(&fixture));
	daemon_teardown(&fixture);

	daemon_setup(&fixture, 30);
	set_busy(&fixture, "beta", TRUE);
	clawt_daemon_request_stop(fixture.daemon, TRUE);
	g_assert_true(quit_asked(&fixture));
	daemon_teardown(&fixture);
}

/* With nothing running, or the key at 0, a stop does not wait. */
static void
test_drain_nothing_busy_stops_at_once(void)
{
	DaemonFixture fixture = { 0 };

	daemon_setup(&fixture, 30);
	clawt_daemon_request_stop(fixture.daemon, FALSE);
	g_assert_true(iterate_until_quit(&fixture, 2000));
	daemon_teardown(&fixture);

	daemon_setup(&fixture, 0);
	set_busy(&fixture, "beta", TRUE);
	clawt_daemon_request_stop(fixture.daemon, FALSE);
	g_assert_true(quit_asked(&fixture));
	g_assert_false(clawt_daemon_is_draining(fixture.daemon));
	daemon_teardown(&fixture);
}

/*
 * control.shutdown drains like SIGTERM; `now: true` is the old stop.
 */
static void
test_drain_control_shutdown(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(JsonNode) frame = NULL;
	g_autoptr(JsonNode) reply = NULL;

	daemon_setup(&fixture, 30);
	set_busy(&fixture, "beta", TRUE);

	frame = clawt_ipc_request_new("control.shutdown", "s1");
	clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(NULL, NULL));
	reply = clawt_daemon_handle_request(fixture.daemon, frame);
	g_assert_nonnull(reply);
	iterate_for(&fixture, 200);
	g_assert_true(clawt_daemon_is_draining(fixture.daemon));
	g_assert_false(quit_asked(&fixture));

	g_clear_pointer(&frame, json_node_unref);
	g_clear_pointer(&reply, json_node_unref);
	frame = clawt_ipc_request_new("control.shutdown", "s2");
	{
		JsonNode *payload = json_from_string("{\"now\":true}", NULL);

		clawt_ipc_frame_set_payload(frame, payload);
	}
	reply = clawt_daemon_handle_request(fixture.daemon, frame);
	g_assert_true(iterate_until_quit(&fixture, 2000));

	daemon_teardown(&fixture);
}

/* ── Resuming a cut turn's CLI session ───────────────────────────── */

/* A socketpair standing in for the agent's process; the drain writes it. */
static void
give_link(
	DaemonFixture *fixture,
	const gchar   *agent_id
){
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents,
		agent_id);
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	g_autoptr(GError) error = NULL;
	int fds[2];

	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	near_end = g_socket_new_from_fd(fds[0], &error);
	g_assert_no_error(error);
	g_clear_object(&fixture->far_end);
	fixture->far_end = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);

	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);
}

static gchar *
read_all(
	DaemonFixture *fixture
){
	g_autoptr(GString) out = g_string_new(NULL);
	gchar buffer[16384];

	g_socket_set_blocking(fixture->far_end, FALSE);
	for (;;) {
		gssize got = g_socket_receive(fixture->far_end, buffer,
			sizeof(buffer), NULL, NULL);

		if (got <= 0)
			break;
		g_string_append_len(out, buffer, got);
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

static void
kill_process(
	DaemonFixture *fixture,
	const gchar   *agent_id
){
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents,
		agent_id);

	clawt_agent_set_link(agent, NULL);
	clawt_agent_clear_typing(agent);
}

/* The open record's session, read back through the main connection. */
static gchar *
open_session(
	ClawtMailbox *mailbox
){
	g_autoptr(GPtrArray) open = clawt_mailbox_turn_list_open(mailbox);

	if (open->len == 0)
		return NULL;

	return g_strdup(((ClawtTurnRecord *)g_ptr_array_index(open, 0))
		->cli_session);
}

/*
 * The agent names its session; the turn is cut; the restart carries it
 * on in that session with the short note -- not the message again, not
 * the rerun warning -- and a second cut ends as interrupted.
 */
static void
test_resume_carries_the_turn_on(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *room = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *handed = NULL;
	g_autofree gchar *session = NULL;
	g_autoptr(GError) error = NULL;
	guint depth;

	daemon_setup(&fixture, 30);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "beta", "rebuild the docs index", NULL, 0, &error), >=, 0);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);
	clawt_agent_note_typing(beta, room, TRUE);

	/* The agent says which session; the write lands from a worker. */
	g_main_context_push_thread_default(fixture.context);
	clawt_agent_note_cli_session(beta, room,
		"0b6c1f3e-0000-4000-8000-000000000230");
	g_main_context_pop_thread_default(fixture.context);
	{
		gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

		while ((session = open_session(mailbox)) == NULL &&
			g_get_monotonic_time() < deadline) {
			g_main_context_iteration(fixture.context, FALSE);
			g_usleep(10000);
		}
	}
	g_assert_cmpstr(session, ==, "0b6c1f3e-0000-4000-8000-000000000230");

	/* The process dies; the daemon settles what it was running. */
	g_free(read_all(&fixture));
	kill_process(&fixture, "beta");
	depth = clawt_mailbox_depth(mailbox);
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 1);

	/* One new item -- the note -- and nothing handed back. */
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, depth + 1);

	give_link(&fixture, "beta");
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");
	handed = read_all(&fixture);
	g_assert_nonnull(strstr(handed, "your session has been resumed"));
	g_assert_null(strstr(handed, "rebuild the docs index"));
	g_assert_null(strstr(handed, "handed to you a second time"));
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);

	/* Cut again, even with a session named: interrupted, not resumed. */
	clawt_agent_note_typing(beta, room, TRUE);
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room,
		"0b6c1f3e-0000-4000-8000-000000000230", NULL));
	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * Without a session named, the cut turn is handed back as before -- the
 * fallback for an agent that does not say, and for an older libreclaw.
 */
static void
test_resume_needs_a_session(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *room = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *handed = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture, 30);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "beta", "rebuild the docs index", NULL, 0, &error), >=, 0);
	clawt_agent_note_typing(beta, room, TRUE);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);

	g_free(read_all(&fixture));
	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 1);

	give_link(&fixture, "beta");
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");
	handed = read_all(&fixture);
	g_assert_nonnull(strstr(handed, "rebuild the docs index"));
	g_assert_nonnull(strstr(handed, "handed to you a second time"));
	g_assert_null(strstr(handed, "your session has been resumed"));

	daemon_teardown(&fixture);
}

/*
 * A turn that acted outward is not resumed either: resuming can repeat
 * what it was in the middle of, the same reason it is not rerun.
 */
static void
test_resume_not_after_outward(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *room = clawt_room_manager_direct_id("user", "beta");
	g_autoptr(GPtrArray) open = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture, 30);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	{
		g_autoptr(ClawtMessage) message = clawt_message_new("beta", "user",
			"post the release notes");

		clawt_message_set_task_id(message, "task-outward-230");
		g_assert_cmpint(clawt_mailbox_router_send(fixture.daemon->router,
			message, &error), >=, 0);
		g_assert_no_error(error);
	}
	clawt_agent_note_typing(beta, room, TRUE);
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room,
		"0b6c1f3e-0000-4000-8000-000000000231", NULL));

	open = clawt_mailbox_turn_list_open(mailbox);
	g_assert_cmpuint(open->len, ==, 1);
	g_assert_true(clawt_mailbox_turn_mark_outward(mailbox,
		((ClawtTurnRecord *)g_ptr_array_index(open, 0))->id,
		"posted to a forge", NULL));

	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);

	/*
	 * And its task is left for the reconciliation that follows to fail
	 * rather than retry: the settle step files it.
	 */
	g_assert_nonnull(fixture.daemon->restart_outward_tasks);
	g_assert_true(g_hash_table_contains(fixture.daemon->restart_outward_tasks,
		"task-outward-230"));

	daemon_teardown(&fixture);
}

/*
 * The mailbox half alone: a session id recorded from another thread
 * reaches the record, and an in-memory mailbox records nothing without
 * failing.
 */
static gpointer
write_from_thread(
	gpointer data
){
	ClawtMailbox *mailbox = data;

	return GINT_TO_POINTER(clawt_mailbox_turn_set_cli_session(mailbox,
		"room-a", "session-from-a-thread", NULL));
}

static void
test_session_written_off_the_main_thread(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-drain-mb-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *session = NULL;
	const gchar *ids[2] = { NULL, NULL };
	GThread *thread;

	mailbox = clawt_mailbox_new("beta", path, &error);
	g_assert_no_error(error);

	item = clawt_mailbox_item_new("user", "beta", "hello");
	id = clawt_mailbox_post(mailbox, item, &error);
	g_assert_no_error(error);
	ids[0] = id;
	g_assert_cmpint(clawt_mailbox_turn_open(mailbox, "room-a", ids, 0,
		&error), >, 0);

	thread = g_thread_new("cli-session", write_from_thread, mailbox);
	g_assert_true(GPOINTER_TO_INT(g_thread_join(thread)));

	session = open_session(mailbox);
	g_assert_cmpstr(session, ==, "session-from-a-thread");

	g_clear_object(&mailbox);
	clawt_test_remove_tree(dir);
}

static void
test_resume_once_per_session(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *room = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *handed = NULL;
	g_autoptr(GError) error = NULL;
	guint open_before;
	guint depth;
	guint resumed;
	const gchar *at;
	guint notes = 0;

	daemon_setup(&fixture, 30);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "beta", "first", NULL, 0, &error), >=, 0);
	clawt_agent_note_typing(beta, room, TRUE);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "beta", "second", NULL, 0, &error), >=, 0);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "beta", "third", NULL, 0, &error), >=, 0);
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room,
		"0b6c1f3e-0000-4000-8000-000000000999", NULL));
	open_before = clawt_mailbox_turn_count_open(mailbox);
	g_test_message("open records before the cut: %u", open_before);

	g_free(read_all(&fixture));
	kill_process(&fixture, "beta");
	depth = clawt_mailbox_depth(mailbox);
	resumed = clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_test_message("resumed: %u, new items: %u", resumed,
		clawt_mailbox_depth(mailbox) - depth);

	/*
	 * VENTURE #456 acceptance: every record settled, one note queued
	 * and nothing handed back as a fresh item.
	 */
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);
	g_assert_cmpuint(resumed, ==, 1);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, depth + 1);

	give_link(&fixture, "beta");
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");
	handed = read_all(&fixture);
	for (at = handed; (at = strstr(at, "your session has been resumed")) != NULL; at++)
		notes++;
	g_test_message("resume notes handed: %u", notes);
	g_assert_cmpuint(open_before, >, 1);
	g_assert_cmpuint(notes, ==, 1);

	/*
	 * The one note quotes the two messages that waited behind the
	 * running turn, as sections, and is not the rerun warning; the only
	 * open record is the resumed turn's own.
	 */
	g_assert_nonnull(strstr(handed, "may have lost them"));
	g_assert_nonnull(strstr(handed, "third"));
	g_assert_nonnull(strstr(handed, "2 of 2"));
	g_assert_null(strstr(handed, "handed to you a second time"));
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);

	daemon_teardown(&fixture);
}

/*
 * One delivered, acknowledged item from @from in @room, and the turn
 * record a delivery of it opens -- the state a busy agent leaves, built
 * on the mailbox directly so the rooms and the order are exact.
 */
static gchar *
open_record(
	ClawtMailbox *mailbox,
	const gchar  *from,
	const gchar  *room,
	const gchar  *body
){
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new(from, "beta",
		body);
	g_autoptr(ClawtMailboxItem) leased = NULL;
	g_autoptr(GError) error = NULL;
	gchar *id;
	const gchar *ids[2] = { NULL, NULL };

	clawt_mailbox_item_set_room(item, room);
	id = clawt_mailbox_post(mailbox, item, &error);
	g_assert_no_error(error);
	leased = clawt_mailbox_lease_id(mailbox, id, 0);
	g_assert_nonnull(leased);
	g_assert_true(clawt_mailbox_ack(mailbox, id, &error));
	g_assert_no_error(error);
	ids[0] = id;
	g_assert_cmpint(clawt_mailbox_turn_open(mailbox, room, ids, 0, &error),
		>, 0);
	g_assert_no_error(error);

	return id;
}

/*
 * As open_record(), with a task id and the one-way flag stored on the
 * item.  A restart has to read both back off the item: the turns table
 * has no column for them.
 */
static gchar *
open_flagged_record(
	ClawtMailbox *mailbox,
	const gchar  *from,
	const gchar  *room,
	const gchar  *body,
	const gchar  *task_id,
	gboolean      one_way
){
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new(from, "beta",
		body);
	g_autoptr(ClawtMailboxItem) leased = NULL;
	g_autoptr(GError) error = NULL;
	gchar *id;
	const gchar *ids[2] = { NULL, NULL };

	clawt_mailbox_item_set_room(item, room);
	clawt_mailbox_item_set_task_id(item, task_id);
	clawt_mailbox_item_set_one_way(item, one_way);
	id = clawt_mailbox_post(mailbox, item, &error);
	g_assert_no_error(error);
	leased = clawt_mailbox_lease_id(mailbox, id, 0);
	g_assert_nonnull(leased);
	g_assert_true(clawt_mailbox_ack(mailbox, id, &error));
	g_assert_no_error(error);
	ids[0] = id;
	g_assert_cmpint(clawt_mailbox_turn_open(mailbox, room, ids, 0, &error),
		>, 0);
	g_assert_no_error(error);

	return id;
}

/* The queued item whose body contains @needle, or %NULL. */
static ClawtMailboxItem *
queued_with(
	GPtrArray   *queued,
	const gchar *needle
){
	guint i;

	for (i = 0; i < queued->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(queued, i);

		if (strstr(clawt_mailbox_item_get_body(item), needle) != NULL)
			return item;
	}

	return NULL;
}

/* How many queued items carry @needle. */
static guint
count_queued_with(
	GPtrArray   *queued,
	const gchar *needle
){
	guint i;
	guint count = 0;

	for (i = 0; i < queued->len; i++)
		if (strstr(clawt_mailbox_item_get_body(
				g_ptr_array_index(queued, i)), needle) != NULL)
			count++;

	return count;
}

/*
 * Two rooms, each with two records in the same session id: one note per
 * room, each quoting its own room's second message and not the other's.
 * The id is the same string in both rooms on purpose -- the group is
 * (room, session), so a session id met in two rooms is still two
 * resumes.  A record opened after the session was named has none, and
 * is handed back once as before.
 *
 * Two different sessions in one room cannot be left open: the record
 * table writes a room's session on every open record of the room
 * (clawt_mailbox_turn_set_cli_session()), so a second id replaces the
 * first everywhere.
 */
static void
test_resume_once_per_room(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *room_a = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *room_b = clawt_room_manager_direct_id("alpha", "beta");
	g_autofree gchar *a1 = NULL;
	g_autofree gchar *a2 = NULL;
	g_autofree gchar *b1 = NULL;
	g_autofree gchar *b2 = NULL;
	g_autofree gchar *late = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	ClawtMailboxItem *note_a;
	ClawtMailboxItem *note_b;
	ClawtMailboxItem *again;
	const gchar *session = "0b6c1f3e-0000-4000-8000-000000000456";

	daemon_setup(&fixture, 30);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);

	a1 = open_record(mailbox, "user", room_a, "room-a running turn");
	b1 = open_record(mailbox, "alpha", room_b, "room-b running turn");
	a2 = open_record(mailbox, "user", room_a, "room-a waiting behind");
	b2 = open_record(mailbox, "alpha", room_b, "room-b waiting behind");
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room_a,
		session, NULL));
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room_b,
		session, NULL));
	late = open_record(mailbox, "user", room_a, "room-a after the session");
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 5);

	/* Two notes and one hand-back; every record settled. */
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 3);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);

	queued = clawt_mailbox_list(mailbox, NULL);
	g_assert_cmpuint(queued->len, ==, 3);
	g_assert_cmpuint(count_queued_with(queued,
		"your session has been resumed"), ==, 2);

	note_a = queued_with(queued, "room-a waiting behind");
	note_b = queued_with(queued, "room-b waiting behind");
	g_assert_nonnull(note_a);
	g_assert_nonnull(note_b);
	g_assert_true(note_a != note_b);
	g_test_message("room a's note:\n%s", clawt_mailbox_item_get_body(note_a));
	g_assert_cmpstr(clawt_mailbox_item_get_room(note_a), ==, room_a);
	g_assert_cmpstr(clawt_mailbox_item_get_room(note_b), ==, room_b);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(note_a),
		"your session has been resumed"));
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(note_b),
		"your session has been resumed"));

	/* The running turns are in their sessions: not quoted. */
	g_assert_null(queued_with(queued, "running turn"));
	g_assert_null(strstr(clawt_mailbox_item_get_body(note_a), "room-b"));
	g_assert_null(strstr(clawt_mailbox_item_get_body(note_b), "room-a"));

	/* The record with no session is handed back, not quoted. */
	again = queued_with(queued, "room-a after the session");
	g_assert_nonnull(again);
	g_assert_cmpstr(clawt_mailbox_item_get_id(again), ==, late);
	g_assert_null(strstr(clawt_mailbox_item_get_body(again),
		"your session has been resumed"));
	g_assert_cmpuint(clawt_mailbox_item_get_replays(again), ==, 1);

	daemon_teardown(&fixture);
}

/*
 * A session whose running turn acted outward is resumed for nobody:
 * that turn ends as interrupted, and the message waiting behind it in
 * the same session is handed back once rather than carrying the session
 * -- and with it the outward turn -- on.
 */
static void
test_resume_not_for_an_outward_session(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *room = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *running = NULL;
	g_autofree gchar *waiting = NULL;
	g_autoptr(GPtrArray) open = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	ClawtMailboxItem *again;

	daemon_setup(&fixture, 30);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);

	running = open_record(mailbox, "user", room, "post the release notes");
	waiting = open_record(mailbox, "user", room, "and the changelog");
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room,
		"0b6c1f3e-0000-4000-8000-000000000457", NULL));

	open = clawt_mailbox_turn_list_open(mailbox);
	g_assert_cmpuint(open->len, ==, 2);
	g_assert_true(clawt_mailbox_turn_mark_outward(mailbox,
		((ClawtTurnRecord *)g_ptr_array_index(open, 0))->id,
		"posted to a forge", NULL));

	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 1);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);

	queued = clawt_mailbox_list(mailbox, NULL);
	g_assert_cmpuint(count_queued_with(queued,
		"your session has been resumed"), ==, 0);
	again = queued_with(queued, "and the changelog");
	g_assert_nonnull(again);
	g_assert_cmpstr(clawt_mailbox_item_get_id(again), ==, waiting);
	g_assert_null(queued_with(queued, "post the release notes"));

	daemon_teardown(&fixture);
}

/*
 * No session: the original item is handed back, and it is still one-way.
 * With a session: the resume note copies the fold.  A second record in
 * that session that is not one-way, about the same task, clears it.
 */
static void
test_one_way_survives_redelivery_and_resume(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *room = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *handed_back = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	ClawtMailboxItem *item;

	daemon_setup(&fixture, 30);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);

	handed_back = open_flagged_record(mailbox, "user", room,
		"the window moved", "task-1088", TRUE);
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 1);

	queued = clawt_mailbox_list(mailbox, NULL);
	item = queued_with(queued, "the window moved");
	g_assert_nonnull(item);
	g_assert_cmpstr(clawt_mailbox_item_get_id(item), ==, handed_back);
	g_assert_true(clawt_mailbox_item_get_one_way(item));
	g_assert_cmpuint(clawt_mailbox_item_get_replays(item), ==, 1);

	daemon_teardown(&fixture);
}

static void
test_resume_note_folds_one_way(void)
{
	DaemonFixture pure = { 0 };
	DaemonFixture mixed = { 0 };
	ClawtMailbox *mailbox;
	g_autofree gchar *room = NULL;
	g_autoptr(GPtrArray) queued = NULL;
	ClawtMailboxItem *note;
	const gchar *session = "0b6c1f3e-0000-4000-8000-000000001088";

	daemon_setup(&pure, 30);
	mailbox = clawt_agent_get_mailbox(
		clawt_agent_manager_get(pure.daemon->agents, "beta"));
	room = clawt_room_manager_direct_id("user", "beta");
	g_free(open_flagged_record(mailbox, "user", room,
		"pure one-way turn", "task-1088", TRUE));
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room,
		session, NULL));
	g_assert_cmpuint(clawt_daemon_turns_recover(pure.daemon, "beta"), ==, 1);
	queued = clawt_mailbox_list(mailbox, NULL);
	note = queued_with(queued, "your session has been resumed");
	g_assert_nonnull(note);
	g_assert_true(clawt_mailbox_item_get_one_way(note));
	daemon_teardown(&pure);

	daemon_setup(&mixed, 30);
	mailbox = clawt_agent_get_mailbox(
		clawt_agent_manager_get(mixed.daemon->agents, "beta"));
	g_free(room);
	room = clawt_room_manager_direct_id("user", "beta");
	g_free(open_flagged_record(mailbox, "user", room,
		"mixed running turn", "task-1088", TRUE));
	g_free(open_flagged_record(mailbox, "chief", room,
		"mixed other work", "task-1088", FALSE));
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room,
		session, NULL));
	g_assert_cmpuint(clawt_daemon_turns_recover(mixed.daemon, "beta"),
		==, 1);
	g_clear_pointer(&queued, g_ptr_array_unref);
	queued = clawt_mailbox_list(mailbox, NULL);
	note = queued_with(queued, "your session has been resumed");
	g_assert_nonnull(note);
	g_assert_false(clawt_mailbox_item_get_one_way(note));
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(note),
		"mixed other work"));

	daemon_teardown(&mixed);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/restart-drain/resume/once-per-session",
		test_resume_once_per_session);
	g_test_add_func("/restart-drain/resume/once-per-room",
		test_resume_once_per_room);
	g_test_add_func("/restart-drain/resume/not-for-an-outward-session",
		test_resume_not_for_an_outward_session);
	g_test_add_func("/restart-drain/drain/waits-for-the-turn",
		test_drain_waits_for_the_turn);
	g_test_add_func("/restart-drain/drain/cap-posts-a-notice",
		test_drain_cap_posts_a_notice);
	g_test_add_func("/restart-drain/drain/second-request-stops-now",
		test_drain_second_request_stops_now);
	g_test_add_func("/restart-drain/drain/nothing-busy-stops-at-once",
		test_drain_nothing_busy_stops_at_once);
	g_test_add_func("/restart-drain/drain/control-shutdown",
		test_drain_control_shutdown);
	g_test_add_func("/restart-drain/resume/carries-the-turn-on",
		test_resume_carries_the_turn_on);
	g_test_add_func("/restart-drain/resume/needs-a-session",
		test_resume_needs_a_session);
	g_test_add_func("/restart-drain/resume/not-after-outward",
		test_resume_not_after_outward);
	g_test_add_func("/restart-drain/resume/session-written-off-the-main-thread",
		test_session_written_off_the_main_thread);
	g_test_add_func("/restart-drain/resume/one-way-survives-redelivery",
		test_one_way_survives_redelivery_and_resume);
	g_test_add_func("/restart-drain/resume/one-way-folds-onto-the-note",
		test_resume_note_folds_one_way);

	return g_test_run();
}
