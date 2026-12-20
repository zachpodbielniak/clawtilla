/*
 * test-mailbox-due.c - An item made pending again is delivered when due
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #755.  A nack puts an item back with a backoff; a lease that
 * runs out is reclaimed; a dead letter is requeued.  Each leaves an
 * item pending with nothing to say so, and the drain runs on a
 * delivery, a connect or a turn's end -- so the item was never sent,
 * and later messages overtook it.  The mailbox now arms a timer for
 * when the item falls due and the router drains on it.
 *
 * The agent has a link and a turn running, as AGENTS.md asks of a test
 * of a queue behaviour: a test with no link is testing the stopped-agent
 * path, which is the case that hid this.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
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
	GString      *read;
} DaemonFixture;

/*
 * beta, with a one-second backoff so a nacked item is due almost at
 * once, and @lease seconds to acknowledge a delivery.
 */
static void
daemon_setup_lease(
	DaemonFixture *fixture,
	guint          lease
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-due-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf("daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"orchestration:\n  mailbox:\n    backoff_seconds: 1\n"
		"    lease_seconds: %u\n"
		"agents:\n"
		"  - id: beta\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n"
		"  - id: alpha\n    computer:\n      type: none\n"
		"    runtime:\n      autostart: false\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir, lease);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));
	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));
	fixture->read = g_string_new(NULL);
}

static void
daemon_setup(
	DaemonFixture *fixture
){
	daemon_setup_lease(fixture, 300);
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
	g_string_free(fixture->read, TRUE);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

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
	g_socket_set_blocking(fixture->far_end, FALSE);

	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);
}

/* What the agent's end has been sent so far, kept across reads. */
static const gchar *
read_more(
	DaemonFixture *fixture
){
	gchar buffer[16384];

	for (;;) {
		gssize got = g_socket_receive(fixture->far_end, buffer,
			sizeof(buffer), NULL, NULL);

		if (got <= 0)
			break;
		g_string_append_len(fixture->read, buffer, got);
	}

	return fixture->read->str;
}

static gboolean
on_tick(
	gpointer user_data
){
	(void)user_data;
	return G_SOURCE_CONTINUE;
}

/*
 * Iterates the daemon's context until the agent has been sent @needle,
 * or @seconds pass.  A ticker keeps the blocking iteration waking, so
 * the wait cannot hang.
 */
static gboolean
wait_for_delivery(
	DaemonFixture *fixture,
	const gchar   *needle,
	guint          seconds
){
	GSource *tick = g_timeout_source_new(50);
	gint64 give_up = g_get_monotonic_time() +
	                 (gint64)seconds * G_USEC_PER_SEC;
	gboolean seen = FALSE;

	g_source_set_callback(tick, on_tick, NULL, NULL);
	g_source_attach(tick, fixture->context);

	while (!(seen = (strstr(read_more(fixture), needle) != NULL)) &&
	       g_get_monotonic_time() < give_up)
		g_main_context_iteration(fixture->context, TRUE);

	g_source_destroy(tick);
	g_source_unref(tick);

	return seen;
}

/* An item of @body for beta, leased and in hand, as a drain would. */
static gchar *
leased_item(
	ClawtMailbox *mailbox,
	const gchar  *body
){
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(ClawtMailboxItem) leased = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *id = NULL;

	item = clawt_mailbox_item_new("user", "beta", body);
	clawt_mailbox_item_set_room(item, room);
	id = clawt_mailbox_post(mailbox, item, &error);
	g_assert_no_error(error);
	leased = clawt_mailbox_lease_id(mailbox, id, 0);
	g_assert_nonnull(leased);

	return g_steal_pointer(&id);
}

/*
 * A delivery the link refused is nacked into its backoff, and when the
 * backoff ends it is sent -- with no other delivery, connect or turn end
 * to drain the agent.  Before, it sat pending until something else
 * happened to drain beta.
 */
static void
test_a_nacked_item_is_sent_when_due(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *peer = clawt_room_manager_direct_id("alpha", "beta");
	g_autofree gchar *id = NULL;
	g_autoptr(GError) error = NULL;
	ClawtAgent *beta;
	ClawtMailbox *mailbox;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	/* A turn running in another room, and a drain that met the mailbox. */
	clawt_agent_note_typing(beta, peer, TRUE);
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");

	id = leased_item(mailbox, "the nacked one");
	g_assert_true(clawt_mailbox_nack(mailbox, id, "not connected", &error));
	g_assert_no_error(error);
	g_assert_null(strstr(read_more(&fixture), "the nacked one"));

	g_assert_true(wait_for_delivery(&fixture, "the nacked one", 15));

	daemon_teardown(&fixture);
}

/*
 * A dead letter requeued by the operator goes out without waiting for
 * the next message to beta to drain it.
 */
static void
test_a_requeued_item_is_sent(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *peer = clawt_room_manager_direct_id("alpha", "beta");
	g_autofree gchar *id = NULL;
	g_autoptr(GError) error = NULL;
	ClawtAgent *beta;
	ClawtMailbox *mailbox;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");
	clawt_agent_note_typing(beta, peer, TRUE);
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");

	id = leased_item(mailbox, "the dead letter");
	g_assert_true(clawt_mailbox_drop(mailbox, id, "given up", &error));
	g_assert_no_error(error);
	g_assert_true(clawt_mailbox_requeue(mailbox, id, &error));
	g_assert_no_error(error);
	g_assert_null(strstr(read_more(&fixture), "the dead letter"));

	g_assert_true(wait_for_delivery(&fixture, "the dead letter", 15));

	daemon_teardown(&fixture);
}

/*
 * A lease that ran out is reclaimed by the sweep, and the item goes out
 * then -- not at whatever drains beta next.
 */
static void
test_a_reclaimed_item_is_sent(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *peer = clawt_room_manager_direct_id("alpha", "beta");
	g_autofree gchar *room = clawt_room_manager_direct_id("user", "beta");
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(ClawtMailboxItem) leased = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	ClawtAgent *beta;
	ClawtMailbox *mailbox;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");
	clawt_agent_note_typing(beta, peer, TRUE);
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");

	/* Leased for one second, and let run out. */
	item = clawt_mailbox_item_new("user", "beta", "the lapsed one");
	clawt_mailbox_item_set_room(item, room);
	id = clawt_mailbox_post(mailbox, item, &error);
	g_assert_no_error(error);
	leased = clawt_mailbox_lease_id(mailbox, id, 1);
	g_assert_nonnull(leased);
	g_usleep(2100 * 1000);

	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.daemon->router),
	                 >=, 1);
	g_assert_null(strstr(read_more(&fixture), "the lapsed one"));

	g_assert_true(wait_for_delivery(&fixture, "the lapsed one", 15));

	daemon_teardown(&fixture);
}

/* How many times @needle occurs in @haystack. */
static guint
count_of(
	const gchar *haystack,
	const gchar *needle
){
	guint n = 0;
	const gchar *at = haystack;

	while ((at = strstr(at, needle)) != NULL) {
		n++;
		at += strlen(needle);
	}

	return n;
}

/* A room directory that is still being made the first time it is asked. */
static gchar *
slow_session_dir(
	ClawtMailboxRouter *router,
	const gchar        *agent_id,
	const gchar        *room_id,
	gboolean           *out_pending,
	gpointer            user_data
){
	guint *asked = user_data;

	(void)router;
	(void)agent_id;
	(void)room_id;

	*out_pending = ((*asked)++ == 0);

	return NULL;
}

/*
 * VENTURE #829, item 7.  The router holds a leased item while its room's
 * directory is made, for up to a minute.  A `lease_seconds` below that
 * ran out under the hold, the sweep reclaimed the item, and the next
 * drain handed over the held copy and then leased and handed over the
 * reclaimed item as well: one message, two turns.  The held copy is let
 * go once the mailbox has the item back.
 */
static void
test_a_held_item_whose_lease_ran_out_goes_once(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *peer = clawt_room_manager_direct_id("alpha", "beta");
	g_autoptr(GError) error = NULL;
	ClawtAgent *beta;
	guint asked = 0;

	daemon_setup_lease(&fixture, 1);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	give_link(&fixture, "beta");
	clawt_agent_note_typing(beta, peer, TRUE);
	clawt_mailbox_router_set_session_dir_func(fixture.daemon->router,
	                                          slow_session_dir, &asked);

	/* Leased for a second, and held for its directory. */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "beta", "only once, please", NULL, 0, &error), >=, 0);
	g_assert_no_error(error);
	g_assert_cmpuint(asked, ==, 1);
	g_assert_null(strstr(read_more(&fixture), "only once, please"));

	/* The lease runs out under the hold and the sweep takes it back. */
	g_usleep(2100 * 1000);
	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.daemon->router),
	                 >=, 1);

	clawt_mailbox_router_drain(fixture.daemon->router, "beta");
	g_assert_true(wait_for_delivery(&fixture, "only once, please", 5));
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");
	g_assert_cmpuint(count_of(read_more(&fixture), "only once, please"),
	                 ==, 1);

	clawt_mailbox_router_set_session_dir_func(fixture.daemon->router, NULL,
	                                          NULL);
	daemon_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/mailbox-due/nacked-is-sent-when-due",
	                test_a_nacked_item_is_sent_when_due);
	g_test_add_func("/mailbox-due/requeued-is-sent",
	                test_a_requeued_item_is_sent);
	g_test_add_func("/mailbox-due/reclaimed-is-sent",
	                test_a_reclaimed_item_is_sent);
	g_test_add_func("/mailbox-due/held-item-lease-ran-out-goes-once",
	                test_a_held_item_whose_lease_ran_out_goes_once);

	return g_test_run();
}
