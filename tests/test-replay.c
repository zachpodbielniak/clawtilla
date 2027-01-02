/*
 * test-replay.c - A turn a restart cut short: rerun once, or interrupted
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The mailbox keeps a record of every delivery until its turn ends; a
 * turn that reached outside the fleet is marked; after a restart an
 * unmarked turn is handed back once and every other one ends with an
 * interrupted notice in its room.  The daemon half includes
 * core/clawt-daemon-private.h, as test-shared-computer does.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "mailbox/clawt-mailbox-private.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>

/* ── Which calls are outward ─────────────────────────────────────── */

/* Whether @tool, called successfully, counts as outward. */
static gboolean
outward(
	const gchar       *tool,
	ClawtComputerType  computer
){
	g_autofree gchar *label = clawt_mcp_tools_outward_label(tool, computer);

	return label != NULL;
}

static gboolean
relay_outward(
	const gchar      *tool,
	ClawtActionClass  action
){
	g_autofree gchar *label = clawt_mcp_tools_relay_outward_label(tool,
		action);

	return label != NULL;
}

/*
 * One assertion per class, because the classification is a property of
 * the class table and a tool added later must land on the right side
 * without anybody remembering to list it.
 */
static void
test_outward_per_tool_class(void)
{
	/* A person, and the notifier behind it. */
	g_assert_true(outward("clawtilla_message_user", CLAWT_COMPUTER_NONE));

	/* Peers, tasks, rooms: inward, and rerunnable. */
	g_assert_false(outward("clawtilla_message_agent", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_ask_agent", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_delegate", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_post_room", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_task_complete", CLAWT_COMPUTER_NONE));

	/* clawtilla's own state, and every read. */
	g_assert_false(outward("clawtilla_memory_add", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_routine_add", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_create_agent", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_web_fetch", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_request_rebuild", CLAWT_COMPUTER_VM));

	/* A command: outward unless the machine is a sandbox. */
	g_assert_true(outward("clawtilla_computer_exec", CLAWT_COMPUTER_HOST));
	g_assert_true(outward("clawtilla_computer_exec", CLAWT_COMPUTER_DISTROBOX));
	g_assert_false(outward("clawtilla_computer_exec", CLAWT_COMPUTER_CONTAINER));
	g_assert_false(outward("clawtilla_computer_exec", CLAWT_COMPUTER_VM));

	/* External, desktop input and exec classes. */
	g_assert_true(outward("clawtilla_grok_message", CLAWT_COMPUTER_NONE));
	g_assert_true(outward("clawtilla_browser_click", CLAWT_COMPUTER_NONE));
	g_assert_true(outward("clawtilla_browser_eval", CLAWT_COMPUTER_NONE));
	g_assert_false(outward("clawtilla_browser_read", CLAWT_COMPUTER_NONE));

	/* A plugin's tool nobody classified is a third party's. */
	g_assert_true(outward("acme_send_invoice", CLAWT_COMPUTER_NONE));

	/* Through a relay: a connector writes unless its name reads. */
	g_assert_true(relay_outward("mcp__github__create_issue",
		CLAWT_ACTION_EXTERNAL));
	g_assert_true(relay_outward("send_email", CLAWT_ACTION_EXTERNAL));
	g_assert_false(relay_outward("mcp__github__list_issues",
		CLAWT_ACTION_EXTERNAL));
	g_assert_false(relay_outward("getFileContents", CLAWT_ACTION_EXTERNAL));
	g_assert_false(relay_outward("search-code", CLAWT_ACTION_EXTERNAL));
	g_assert_true(relay_outward("getaway_now", CLAWT_ACTION_EXTERNAL));
	g_assert_true(relay_outward("click", CLAWT_ACTION_DESKTOP_INPUT));

	/* The CLI's own tools are not judged: `ls` and `git push` look alike. */
	g_assert_false(relay_outward("Bash", CLAWT_ACTION_EXEC));
	g_assert_false(relay_outward("Read", CLAWT_ACTION_READ));
}

/* ── The mailbox's records ───────────────────────────────────────── */

/* Posts, leases and acknowledges one item: what a delivery leaves. */
static gchar *
delivered_item(
	ClawtMailbox *mailbox,
	const gchar  *body
){
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("user", "beta",
		body);
	g_autoptr(ClawtMailboxItem) leased = NULL;
	g_autoptr(GError) error = NULL;
	gchar *id;

	clawt_mailbox_item_set_room(item, "dm:beta:user");
	id = clawt_mailbox_post(mailbox, item, &error);
	g_assert_no_error(error);

	leased = clawt_mailbox_lease_id(mailbox, id, 0);
	g_assert_nonnull(leased);
	g_assert_true(clawt_mailbox_ack(mailbox, id, &error));
	g_assert_no_error(error);

	return id;
}

static gint64
open_for(
	ClawtMailbox *mailbox,
	const gchar  *id
){
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_get(mailbox, id);
	const gchar *ids[2] = { id, NULL };
	g_autoptr(GError) error = NULL;
	gint64 turn;

	turn = clawt_mailbox_turn_open(mailbox, "dm:beta:user", ids,
		clawt_mailbox_item_get_replays(item), &error);
	g_assert_no_error(error);
	g_assert_cmpint(turn, >, 0);

	return turn;
}

/*
 * A finished turn leaves nothing; an unmarked cut turn is handed back
 * once and a cut rerun is not handed back again, across as many
 * restarts as there are.
 */
static void
test_unmarked_is_rerun_once(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-replay-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *done = NULL;
	g_autofree gchar *cut = NULL;
	gint64 turn;

	mailbox = clawt_mailbox_new("beta", path, &error);
	g_assert_no_error(error);

	/* A turn that ended normally is forgotten. */
	done = delivered_item(mailbox, "finished work");
	turn = open_for(mailbox, done);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);
	g_assert_true(clawt_mailbox_turn_close(mailbox, turn, &error));
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);

	/* The first restart hands an unmarked turn back. */
	cut = delivered_item(mailbox, "write the report");
	open_for(mailbox, cut);
	{
		g_autoptr(GPtrArray) settled = clawt_mailbox_turn_recover(mailbox,
			TRUE, NULL, NULL, NULL, &error);
		ClawtTurnRecord *record;
		g_autoptr(ClawtMailboxItem) item = NULL;

		g_assert_no_error(error);
		g_assert_cmpuint(settled->len, ==, 1);
		record = g_ptr_array_index(settled, 0);
		g_assert_true(record->redelivered);
		g_assert_null(record->reason);
		g_assert_cmpstr(record->body, ==, "write the report");

		item = clawt_mailbox_get(mailbox, cut);
		g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
			CLAWT_MAILBOX_PENDING);
		g_assert_cmpuint(clawt_mailbox_item_get_replays(item), ==, 1);
		g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);
	}

	/* The rerun is delivered, and cut again. */
	{
		g_autoptr(ClawtMailboxItem) leased = clawt_mailbox_lease(mailbox, 0);

		g_assert_nonnull(leased);
		g_assert_cmpstr(clawt_mailbox_item_get_id(leased), ==, cut);
		g_assert_cmpuint(clawt_mailbox_item_get_replays(leased), ==, 1);
		g_assert_true(clawt_mailbox_ack(mailbox, cut, &error));
		open_for(mailbox, cut);
	}

	/* The second restart does not hand it back a second time. */
	{
		g_autoptr(GPtrArray) settled = clawt_mailbox_turn_recover(mailbox,
			TRUE, NULL, NULL, NULL, &error);
		ClawtTurnRecord *record;
		g_autoptr(ClawtMailboxItem) item = NULL;

		g_assert_no_error(error);
		g_assert_cmpuint(settled->len, ==, 1);
		record = g_ptr_array_index(settled, 0);
		g_assert_false(record->redelivered);
		g_assert_nonnull(strstr(record->reason, "already handed back"));

		item = clawt_mailbox_get(mailbox, cut);
		g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
			CLAWT_MAILBOX_ACKED);
		g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	}

	/* And a third finds nothing left to decide. */
	{
		g_autoptr(GPtrArray) settled = clawt_mailbox_turn_recover(mailbox,
			TRUE, NULL, NULL, NULL, &error);

		g_assert_no_error(error);
		g_assert_cmpuint(settled->len, ==, 0);
		g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	}

	g_clear_object(&mailbox);
	clawt_test_remove_tree(dir);
}

/* A turn that acted outward is never rerun, and says what it did. */
static void
test_marked_becomes_interrupted(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-replay-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(GPtrArray) settled = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	ClawtTurnRecord *record;
	gint64 turn;

	mailbox = clawt_mailbox_new("beta", path, &error);
	g_assert_no_error(error);

	id = delivered_item(mailbox, "email the customer");
	turn = open_for(mailbox, id);

	/* Each label once, however often the turn does the thing. */
	g_assert_true(clawt_mailbox_turn_mark_outward(mailbox, turn,
		"sent the operator a message", &error));
	g_assert_true(clawt_mailbox_turn_mark_outward(mailbox, turn,
		"used send_email through a connector", &error));
	g_assert_true(clawt_mailbox_turn_mark_outward(mailbox, turn,
		"sent the operator a message", &error));
	g_assert_no_error(error);

	settled = clawt_mailbox_turn_recover(mailbox, TRUE, NULL, NULL, NULL,
		&error);
	g_assert_no_error(error);
	g_assert_cmpuint(settled->len, ==, 1);
	record = g_ptr_array_index(settled, 0);
	g_assert_false(record->redelivered);
	g_assert_cmpstr(record->outward, ==, "sent the operator a message, "
		"used send_email through a connector");
	g_assert_nonnull(strstr(record->reason, "outside the fleet"));
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);

	g_clear_object(&mailbox);
	clawt_test_remove_tree(dir);
}

/* A caller's veto ends a turn that would have been rerun. */
static const gchar *
veto_everything(
	ClawtMailbox    *mailbox,
	ClawtTurnRecord *record,
	gpointer         user_data
){
	(void)mailbox;
	(void)record;

	*(guint *)user_data += 1;
	return "the task it was working on had already ended";
}

static void
test_veto_stops_a_rerun(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-replay-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autoptr(ClawtMailbox) mailbox = NULL;
	g_autoptr(GPtrArray) settled = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	guint asked = 0;

	mailbox = clawt_mailbox_new("beta", path, &error);
	g_assert_no_error(error);
	id = delivered_item(mailbox, "work for a failed task");
	open_for(mailbox, id);

	settled = clawt_mailbox_turn_recover(mailbox, TRUE, NULL,
		veto_everything, &asked, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(asked, ==, 1);
	g_assert_false(((ClawtTurnRecord *)g_ptr_array_index(settled, 0))->redelivered);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);

	g_clear_object(&mailbox);
	clawt_test_remove_tree(dir);
}

/*
 * The records are on disk: a mailbox reopened by the next daemon finds
 * the turn the last one left open, and the acknowledged item it names
 * survives the sweep that would otherwise reap it.
 */
static void
test_records_survive_reopening(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-replay-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "mailbox.db", NULL);
	g_autofree gchar *id = NULL;
	g_autoptr(GError) error = NULL;

	{
		g_autoptr(ClawtMailbox) mailbox = clawt_mailbox_new("beta", path,
			&error);

		g_assert_no_error(error);
		id = delivered_item(mailbox, "long job");
		open_for(mailbox, id);
	}

	{
		g_autoptr(ClawtMailbox) mailbox = clawt_mailbox_new("beta", path,
			&error);
		g_autoptr(GPtrArray) open = NULL;

		g_assert_no_error(error);
		g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);
		open = clawt_mailbox_turn_list_open(mailbox);
		g_assert_cmpstr(((ClawtTurnRecord *)g_ptr_array_index(open, 0))->items[0],
			==, id);
		g_assert_cmpstr(((ClawtTurnRecord *)g_ptr_array_index(open, 0))->room,
			==, "dm:beta:user");
	}

	clawt_test_remove_tree(dir);
}

/* ── The daemon ──────────────────────────────────────────────────── */

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
	GSocket      *far_end;
} DaemonFixture;

static const gchar FLEET[] =
	"agents:\n"
	"  - id: beta\n    computer:\n      type: none\n"
	"    runtime:\n      autostart: false\n"
	"  - id: alpha\n    computer:\n      type: none\n"
	"    runtime:\n      autostart: false\n"
	"  - id: gamma\n    computer:\n      type: none\n"
	"    runtime:\n      autostart: false\n";

static void
daemon_setup(
	DaemonFixture *fixture
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-replay-XXXXXX", NULL);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf("daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir, FLEET);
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

/* What the agent has been handed since the last read. */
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

/* The process died: what the agent's runtime exit leaves behind. */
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

/* The newest message in @room_id that is an interrupted notice. */
static ClawtMessage *
last_interrupted(
	DaemonFixture *fixture,
	const gchar   *room_id
){
	ClawtRoom *room = clawt_room_manager_get(fixture->daemon->rooms, room_id);
	g_autoptr(GPtrArray) history = NULL;
	guint i;

	if (room == NULL)
		return NULL;

	history = clawt_room_get_history(room, 0);
	for (i = history->len; i > 0; i--) {
		ClawtMessage *message = g_ptr_array_index(history, i - 1);

		if (clawt_message_get_interrupted(message))
			return clawt_message_copy(message);
	}

	return NULL;
}

static guint
count_interrupted(
	DaemonFixture *fixture,
	const gchar   *room_id
){
	ClawtRoom *room = clawt_room_manager_get(fixture->daemon->rooms, room_id);
	g_autoptr(GPtrArray) history = NULL;
	guint count = 0;
	guint i;

	if (room == NULL)
		return 0;

	history = clawt_room_get_history(room, 0);
	for (i = 0; i < history->len; i++)
		if (clawt_message_get_interrupted(g_ptr_array_index(history, i)))
			count++;

	return count;
}

/* A clawtilla tool call, as the agent's MCP link would make it. */
static gboolean
call_tool(
	DaemonFixture *fixture,
	const gchar   *agent_id,
	const gchar   *room_id,
	const gchar   *tool,
	const gchar   *arguments
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) response = NULL;
	g_autofree gchar *request = g_strdup_printf(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
		"\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);
	JsonObject *result;

	g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
	response = clawt_mcp_tools_call(fixture->daemon->mcp_tools, agent_id,
		room_id, json_parser_get_root(parser));
	result = json_object_get_object_member(json_node_get_object(response),
		"result");

	return !json_object_get_boolean_member_with_default(result, "isError",
		FALSE);
}

/*
 * The whole path, with two rooms so a mark cannot leak from one turn to
 * the other: the operator's turn sends them a message and is marked; a
 * peer's turn does nothing outward.  The first restart reruns the peer's
 * and posts an interrupted notice for the operator's; the rerun, cut
 * again, ends as interrupted; a third restart does nothing at all.
 */
static void
test_daemon_restart_reruns_once_and_notices_the_rest(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *user_room = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *peer_room = clawt_room_manager_direct_id("alpha", "beta");
	g_autofree gchar *handed = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	g_assert_nonnull(mailbox);
	give_link(&fixture, "beta");

	/* Two deliveries, two rooms, two turns running at once. */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "beta", "tell me when the build is green", NULL, 0, &error),
		>=, 0);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"alpha", "beta", "please tidy the notes", NULL, 1, &error), >=, 0);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 2);

	clawt_agent_note_typing(beta, user_room, TRUE);
	clawt_agent_note_typing(beta, peer_room, TRUE);

	/* The operator's turn reaches the operator; the mark is per room. */
	g_assert_true(call_tool(&fixture, "beta", user_room,
		"clawtilla_message_user", "{\"body\":\"the build is green\"}"));
	/* A peer message is inward and marks nothing. */
	(void)call_tool(&fixture, "beta", peer_room, "clawtilla_message_agent",
		"{\"agent_id\":\"alpha\",\"body\":\"on it\"}");

	{
		g_autoptr(GPtrArray) open = clawt_mailbox_turn_list_open(mailbox);
		guint i;
		guint marked = 0;

		for (i = 0; i < open->len; i++) {
			ClawtTurnRecord *record = g_ptr_array_index(open, i);

			if (record->outward != NULL) {
				marked++;
				g_assert_cmpstr(record->room, ==, user_room);
			}
		}
		g_assert_cmpuint(marked, ==, 1);
	}

	/* The process dies; the daemon settles what it was running. */
	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 1);

	{
		g_autoptr(ClawtMessage) notice = last_interrupted(&fixture, user_room);

		g_assert_nonnull(notice);
		g_assert_cmpstr(clawt_message_get_sender_id(notice), ==,
			CLAWT_SYSTEM_SENDER);
		g_assert_false(clawt_message_get_invites_reply(notice));
		g_assert_nonnull(strstr(clawt_message_get_body(notice),
			"sent the operator a message"));
		g_assert_nonnull(strstr(clawt_message_get_body(notice),
			"tell me when the build is green"));
	}
	g_assert_cmpuint(count_interrupted(&fixture, peer_room), ==, 0);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	/* The agent comes back and is handed the peer's message, as a rerun. */
	g_free(read_all(&fixture));
	give_link(&fixture, "beta");
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");
	handed = read_all(&fixture);
	g_assert_nonnull(strstr(handed, "please tidy the notes"));
	g_assert_nonnull(strstr(handed, "handed to you a second time"));
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);

	/* Cut again: interrupted, not handed back a third time. */
	clawt_agent_note_typing(beta, peer_room, TRUE);
	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(count_interrupted(&fixture, peer_room), ==, 1);
	{
		g_autoptr(ClawtMessage) notice = last_interrupted(&fixture, peer_room);

		g_assert_nonnull(strstr(clawt_message_get_body(notice),
			"already handed back once"));
	}
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);

	/* Nothing is left to settle, so a third restart changes nothing. */
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(count_interrupted(&fixture, peer_room), ==, 1);
	g_assert_cmpuint(count_interrupted(&fixture, user_room), ==, 1);

	daemon_teardown(&fixture);
}

/*
 * A turn that ends -- on its own falling edge, or because the daemon
 * ended it (an interrupt, the grace timer) -- leaves no record, so a
 * later restart reruns nothing that finished.
 */
static void
test_ended_turns_leave_nothing(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *user_room = clawt_room_manager_direct_id("user", "beta");
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	clawt_mailbox_router_send_to(fixture.daemon->router, "user", "beta",
		"first", NULL, 0, &error);
	clawt_agent_note_typing(beta, user_room, TRUE);
	clawt_agent_note_typing(beta, user_room, FALSE);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);

	/* An interrupt settles the turn through the daemon. */
	clawt_mailbox_router_send_to(fixture.daemon->router, "user", "beta",
		"second", NULL, 0, &error);
	clawt_agent_note_typing(beta, user_room, TRUE);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);
	clawt_daemon_turn_settle(fixture.daemon, "beta");
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);

	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(count_interrupted(&fixture, user_room), ==, 0);

	daemon_teardown(&fixture);
}

/* A stop somebody asked for ends the turn as interrupted, with no rerun. */
static void
test_operator_stop_is_not_rerun(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *user_room = clawt_room_manager_direct_id("user", "beta");
	g_autoptr(ClawtMessage) notice = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	clawt_mailbox_router_send_to(fixture.daemon->router, "user", "beta",
		"refactor everything", NULL, 0, &error);
	clawt_agent_note_typing(beta, user_room, TRUE);

	clawt_daemon_turns_abandon(fixture.daemon, "beta",
		"its operator stopped it");
	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);

	notice = last_interrupted(&fixture, user_room);
	g_assert_nonnull(notice);
	g_assert_nonnull(strstr(clawt_message_get_body(notice),
		"its operator stopped it"));
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * A turn in a room the agent is no longer in ends without a line there:
 * the interrupted notice goes to the operator's conversation (VENTURE
 * #87).
 */
static void
test_interrupted_notice_membership(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtRoom *ops;
	g_autofree gchar *user_room = clawt_room_manager_direct_id("user", "beta");
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	give_link(&fixture, "beta");

	ops = clawt_room_manager_create(fixture.daemon->rooms, "ops", "Ops",
		&error);
	g_assert_no_error(error);
	clawt_room_add_member(ops, "user");
	clawt_room_add_member(ops, "beta");

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "ops", "refactor everything", NULL, 0, &error), >=, 0);
	clawt_agent_note_typing(beta, "ops", TRUE);
	g_assert_true(clawt_room_remove_member(ops, "beta"));

	clawt_daemon_turns_abandon(fixture.daemon, "beta",
		"its operator stopped it");
	kill_process(&fixture, "beta");
	(void)clawt_daemon_turns_recover(fixture.daemon, "beta");

	g_assert_cmpuint(count_interrupted(&fixture, "ops"), ==, 0);
	g_assert_cmpuint(count_interrupted(&fixture, user_room), ==, 1);

	daemon_teardown(&fixture);
}

/*
 * The notice's mark survives the transcript, and room.history carries
 * it for a client opening the conversation later.
 */
static void
test_notice_is_marked_on_the_wire(void)
{
	g_autoptr(ClawtMessage) message = clawt_message_new("room",
		CLAWT_SYSTEM_SENDER, "[clawtilla] cut short");
	g_autoptr(ClawtMessage) copy = NULL;

	g_assert_false(clawt_message_get_interrupted(message));
	clawt_message_set_interrupted(message, TRUE);
	copy = clawt_message_copy(message);
	g_assert_true(clawt_message_get_interrupted(copy));
}

/* ── Deliveries the agent never took (VENTURE #429) ──────────────── */

/*
 * The #429 failure: a message reached the agent's socket, so the router
 * acknowledged it and marked the agent working, and the link went before
 * libreclaw read it.  The process lived on, so turn recovery never ran,
 * and the agent read as working on a message it did not have until
 * somebody restarted it.  Now the link going puts the delivery back in
 * the mailbox, and the next link is handed it -- as the same message,
 * not as a rerun.
 */
static void
test_untaken_goes_back_when_the_link_drops(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *user_room = clawt_room_manager_direct_id("user", "beta");
	g_autofree gchar *handed = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"user", "beta", "lost in the link", NULL, 0, &error), >=, 0);
	g_assert_no_error(error);
	handed = read_all(&fixture);
	g_assert_nonnull(strstr(handed, "lost in the link"));
	g_clear_pointer(&handed, g_free);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);
	g_assert_true(clawt_agent_get_busy(beta));

	/*
	 * The link goes, with no typing seen: the link server's own signal,
	 * so the daemon's handler is what is tested, not a helper it calls.
	 */
	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture.daemon),
		"link-removed", "beta");
	g_assert_null(clawt_agent_get_link(beta));
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);
	g_assert_false(clawt_agent_get_busy(beta));

	/* Nothing left to give back the second time. */
	g_assert_cmpuint(clawt_daemon_untaken_link_lost(fixture.daemon, "beta"),
		==, 0);

	/* The next link is handed it, as the message it was. */
	give_link(&fixture, "beta");
	clawt_mailbox_router_drain(fixture.daemon->router, "beta");
	handed = read_all(&fixture);
	g_assert_nonnull(strstr(handed, "lost in the link"));
	g_assert_null(strstr(handed, "handed to you a second time"));
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 1);

	/* Its own turn takes it: one record, the new delivery's. */
	clawt_agent_note_typing(beta, user_room, TRUE);
	g_assert_cmpint(clawt_agent_get_turn_record_in(beta, user_room), >, 0);
	clawt_agent_note_typing(beta, user_room, FALSE);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * Mid-turn, a delivery may be in libreclaw's queue behind the running
 * turn, and that queue outlives a link: handing it back would run it
 * twice.  So nothing goes back while a turn is running.
 */
static void
test_untaken_mid_turn_is_left(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	ClawtMailbox *mailbox;
	g_autofree gchar *user_room = clawt_room_manager_direct_id("user", "beta");
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	mailbox = clawt_agent_get_mailbox(beta);
	give_link(&fixture, "beta");

	clawt_mailbox_router_send_to(fixture.daemon->router, "user", "beta",
		"first", NULL, 0, &error);
	clawt_agent_note_typing(beta, user_room, TRUE);
	clawt_mailbox_router_send_to(fixture.daemon->router, "alpha", "beta",
		"second, queued behind the first", NULL, 1, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 2);

	clawt_agent_set_link(beta, NULL);
	g_assert_cmpuint(clawt_daemon_untaken_link_lost(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 2);

	daemon_teardown(&fixture);
}

static void
on_untaken_event(
	ClawtEventBus *bus,
	ClawtEvent    *event,
	gpointer       user_data
){
	GPtrArray *seen = user_data;

	(void)bus;

	if (g_strcmp0(clawt_event_get_kind(event), "turn.untaken") == 0)
		g_ptr_array_add(seen, g_strdup(clawt_event_get_detail(event,
			"room")));
}

static void
iterate_ms(
	DaemonFixture *fixture,
	guint          milliseconds
){
	gint64 until = g_get_monotonic_time() + (gint64)milliseconds * 1000;

	while (g_get_monotonic_time() < until) {
		g_main_context_iteration(fixture->context, FALSE);
		g_usleep(5 * 1000);
	}
}

/*
 * With the link up and still no turn, the delivery is said once, as an
 * error-tier event naming the room, instead of the agent reading as
 * working for ever.  A delivery a turn takes in time is never said.
 */
static void
test_untaken_is_reported_once(void)
{
	DaemonFixture fixture = { 0 };
	ClawtAgent *beta;
	g_autofree gchar *user_room = clawt_room_manager_direct_id("user", "beta");
	g_autoptr(GPtrArray) seen = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtEvent) probe = clawt_event_new("turn.untaken", "beta");
	gulong handler;

	daemon_setup(&fixture);
	beta = clawt_agent_manager_get(fixture.daemon->agents, "beta");
	give_link(&fixture, "beta");
	clawt_daemon_untaken_set_budget_ms(fixture.daemon, 150);
	handler = g_signal_connect(fixture.daemon->bus, "event",
		G_CALLBACK(on_untaken_event), seen);

	/* An error in every client's list, not a routine event. */
	g_assert_cmpint(clawt_alert_tier_for_event(probe), ==, CLAWT_ALERT_ERROR);

	/* Taken in time: nothing said. */
	clawt_mailbox_router_send_to(fixture.daemon->router, "user", "beta",
		"answered promptly", NULL, 0, &error);
	g_assert_no_error(error);
	clawt_agent_note_typing(beta, user_room, TRUE);
	iterate_ms(&fixture, 400);
	g_assert_cmpuint(seen->len, ==, 0);
	clawt_agent_note_typing(beta, user_room, FALSE);

	/* Never taken: said once, naming the room. */
	clawt_mailbox_router_send_to(fixture.daemon->router, "user", "beta",
		"never taken", NULL, 0, &error);
	g_assert_no_error(error);
	iterate_ms(&fixture, 400);
	g_assert_cmpuint(seen->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(seen, 0), ==, user_room);

	iterate_ms(&fixture, 400);
	g_assert_cmpuint(seen->len, ==, 1);

	g_signal_handler_disconnect(fixture.daemon->bus, handler);
	daemon_teardown(&fixture);
}

/* ── A cut turn that is not run again (VENTURE #1151) ────────────── */

/* A task of alpha's that @assignee works on. */
static gchar *
start_task(
	DaemonFixture *fixture,
	const gchar   *assignee
){
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(fixture->daemon->tasks,
		"alpha", assignee, "port the parser", NULL, &error);

	g_assert_no_error(error);
	clawt_task_manager_start(fixture->daemon->tasks, clawt_task_get_id(task));

	return g_strdup(clawt_task_get_id(task));
}

/*
 * Hands @items to beta, as one turn of its own that does not end: what the
 * process was at when it died.
 */
static gint64
in_one_turn(
	DaemonFixture    *fixture,
	ClawtMailboxItem *first,
	ClawtMailboxItem *second,
	ClawtMailboxItem *third
){
	ClawtMailbox *mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture->daemon->agents, "beta"));
	ClawtMailboxItem *items[] = { first, second, third };
	g_autofree gchar *room = clawt_room_manager_direct_id("alpha", "beta");
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	guint replays = 0;
	gint64 turn;
	guint i;

	/* As the router would have made it on the way. */
	clawt_room_manager_get_direct(fixture->daemon->rooms, "alpha", "beta");

	for (i = 0; i < G_N_ELEMENTS(items) && items[i] != NULL; i++) {
		g_autoptr(ClawtMailboxItem) leased = NULL;
		gchar *id;

		if (clawt_mailbox_item_get_room(items[i]) == NULL)
			clawt_mailbox_item_set_room(items[i], room);
		id = clawt_mailbox_post(mailbox, items[i], &error);
		g_assert_no_error(error);
		g_ptr_array_add(ids, id);
		replays = MAX(replays, clawt_mailbox_item_get_replays(items[i]));
		leased = clawt_mailbox_lease_id(mailbox, id, 0);
		g_assert_nonnull(leased);
		g_assert_true(clawt_mailbox_ack(mailbox, id, &error));
	}
	g_ptr_array_add(ids, NULL);

	turn = clawt_mailbox_turn_open(mailbox, room,
		(const gchar *const *)ids->pdata, replays, &error);
	g_assert_no_error(error);
	g_assert_cmpint(turn, >, 0);

	return turn;
}

/* One message about @task_id, in a turn of beta's. */
static gint64
in_its_turn(
	DaemonFixture *fixture,
	const gchar   *from,
	const gchar   *task_id,
	const gchar   *body
){
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new(from, "beta",
		body);

	clawt_mailbox_item_set_task_id(item, task_id);
	clawt_mailbox_item_set_depth(item, 3);

	return in_one_turn(fixture, item, NULL, NULL);
}

/* What @agent_id has from the daemon with @words in it. */
static GPtrArray *
told(
	DaemonFixture *fixture,
	const gchar   *agent_id,
	const gchar   *words
){
	ClawtMailboxFilter all_items = { -1, 0, TRUE };
	GPtrArray *items = clawt_mailbox_list(clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture->daemon->agents, agent_id)),
		&all_items);
	guint i = 0;

	while (i < items->len) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);

		if (g_strcmp0(clawt_mailbox_item_get_from(item),
				CLAWT_SYSTEM_SENDER) == 0 &&
			strstr(clawt_mailbox_item_get_body(item), words) != NULL)
			i++;
		else
			g_ptr_array_remove_index(items, i);
	}

	return items;
}

static guint
count_told(
	DaemonFixture *fixture,
	const gchar   *agent_id,
	const gchar   *words
){
	g_autoptr(GPtrArray) items = told(fixture, agent_id, words);

	return items->len;
}

#define CUT_WORDS     "whose turn was then cut short"
#define DROPPED_WORDS "count it as not read"

/* The daemon goes and another reads what it left. */
static void
restart(
	DaemonFixture *fixture
){
	g_autofree gchar *path = g_build_filename(fixture->dir, "config.yaml",
		NULL);

	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));

	/* Nobody is handed anything before what the tasks spent is read back. */
	while (fixture->daemon->spend_seed_pending)
		g_main_context_iteration(fixture->context, TRUE);
}

/*
 * beta dies over two messages of alpha's and one of gamma's, about a task
 * that fails with it.  The turns are not run again, and both are told: that
 * beta had the message and may have acted on it, not that it was unread.
 */
static void
test_cut_turn_tells_its_senders(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) notices = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *room = clawt_room_manager_direct_id("alpha", "beta");
	ClawtMailboxItem *notice;
	const gchar *body;

	daemon_setup(&fixture);
	task_id = start_task(&fixture, "beta");
	in_its_turn(&fixture, "alpha", task_id, "Keep the old column.");
	in_its_turn(&fixture, "alpha", task_id, "And the index.");
	in_its_turn(&fixture, "gamma", task_id, "The schema moved.");
	clawt_task_manager_fail(fixture.daemon->tasks, task_id, "beta died");

	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(count_interrupted(&fixture, room), ==, 3);

	notices = told(&fixture, "alpha", CUT_WORDS);
	g_assert_cmpuint(notices->len, ==, 1);
	notice = g_ptr_array_index(notices, 0);
	body = clawt_mailbox_item_get_body(notice);
	g_test_message("%s", body);
	g_assert_nonnull(strstr(body, "Your 2 messages about task "));
	g_assert_nonnull(strstr(body, task_id));
	g_assert_nonnull(strstr(body, "were handed to 'beta'"));
	g_assert_nonnull(strstr(body, "has ended (failed)"));
	g_assert_nonnull(strstr(body, "may well have read them and acted on "
		"them"));
	g_assert_nonnull(strstr(body, "Keep the old column."));
	g_assert_nonnull(strstr(body, "clawtilla_task_retry"));
	g_assert_null(strstr(body, "not handed"));
	g_assert_null(strstr(body, "not read"));
	g_assert_cmpstr(clawt_mailbox_item_get_room(notice), ==, room);
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(notice), ==, task_id);
	g_assert_true(clawt_mailbox_item_get_one_way(notice));
	g_assert_cmpint(clawt_mailbox_item_get_depth(notice), ==, 2);
	g_assert_cmpint(clawt_mailbox_item_get_priority(notice), ==,
		CLAWT_PRIORITY_HIGH);
	g_assert_cmpuint(count_told(&fixture, "gamma", CUT_WORDS), ==, 1);

	daemon_teardown(&fixture);
}

/*
 * One notice for one ending, whichever came first: the message that waited
 * for the task or the one whose turn was cut.  The task tried again and
 * ended again has another.
 */
static void
test_cut_and_dropped_are_told_once(
	gconstpointer data
){
	gboolean cut_first = GPOINTER_TO_INT(data);
	DaemonFixture fixture = { 0 };
	g_autofree gchar *task_id = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	daemon_setup(&fixture);
	task_id = start_task(&fixture, "beta");
	in_its_turn(&fixture, "alpha", task_id, "One.");
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.daemon->router,
		"alpha", "beta", "Two.", task_id, 0, &error), ==, 1);
	g_assert_no_error(error);
	clawt_task_manager_fail(fixture.daemon->tasks, task_id, "beta died");

	for (i = 0; i < 2; i++) {
		if ((i == 0) == cut_first) {
			clawt_daemon_turns_recover(fixture.daemon, "beta");
		} else {
			give_link(&fixture, "beta");
			clawt_mailbox_router_drain(fixture.daemon->router, "beta");
			kill_process(&fixture, "beta");
		}
		g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==,
			cut_first ? 1 : 0);
		g_assert_cmpuint(count_told(&fixture, "alpha", DROPPED_WORDS), ==,
			cut_first ? 0 : 1);
	}

	g_assert_true(clawt_task_manager_retry(fixture.daemon->tasks, task_id,
		"alpha", &error));
	g_assert_no_error(error);
	clawt_task_manager_start(fixture.daemon->tasks, task_id);
	in_its_turn(&fixture, "alpha", task_id, "Three.");
	clawt_task_manager_fail(fixture.daemon->tasks, task_id, "beta died");
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==,
		cut_first ? 2 : 1);

	daemon_teardown(&fixture);
}

/*
 * The daemon itself died: the next one settles the turn as it starts, with
 * no link up, and the notice waits for alpha.  The one after that, with
 * another turn cut over the same ended task, says nothing more.
 */
static void
test_cut_turn_is_told_at_the_start(void)
{
	DaemonFixture fixture = { 0 };
	g_autofree gchar *task_id = NULL;

	daemon_setup(&fixture);
	task_id = start_task(&fixture, "beta");
	in_its_turn(&fixture, "alpha", task_id, "One.");
	clawt_task_manager_fail(fixture.daemon->tasks, task_id, "beta died");
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 0);

	restart(&fixture);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 1);

	in_its_turn(&fixture, "alpha", task_id, "Two.");
	restart(&fixture);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 1);

	daemon_teardown(&fixture);
}

typedef struct {
	DaemonFixture *fixture;
	ClawtMailbox  *mailbox;   /* beta's */
	guint          waiting;
	guint          told;
} ToldWhen;

static void
on_told(
	ClawtMailbox *mailbox,
	const gchar  *item_id,
	gpointer      user_data
){
	ToldWhen *when = user_data;
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_get(mailbox, item_id);

	if (strstr(clawt_mailbox_item_get_body(item), CUT_WORDS) == NULL)
		return;

	when->told++;
	when->waiting += clawt_mailbox_depth(when->mailbox);
	/* Asked again from inside, there is nothing left to settle. */
	g_assert_cmpuint(clawt_daemon_turns_recover(when->fixture->daemon,
		"beta"), ==, 0);
}

/*
 * As beta stops, with a turn to tell of and one to run again: nobody is
 * told before every turn is settled and what goes back to beta is handed
 * over, since telling drains beta's mailbox with the rest of the room.
 */
static void
test_cut_turn_is_told_last(void)
{
	DaemonFixture fixture = { 0 };
	ToldWhen when = { &fixture, NULL, 0, 0 };
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *handed = NULL;

	daemon_setup(&fixture);
	when.mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture.daemon->agents, "beta"));
	task_id = start_task(&fixture, "beta");
	in_its_turn(&fixture, "alpha", task_id, "One.");
	in_its_turn(&fixture, "gamma", NULL, "Run me again.");
	clawt_task_manager_fail(fixture.daemon->tasks, task_id, "beta died");
	g_signal_connect(clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture.daemon->agents, "alpha")), "item-added",
		G_CALLBACK(on_told), &when);
	give_link(&fixture, "beta");

	g_signal_emit_by_name(fixture.daemon->agents, "agent-state-changed",
		"beta", CLAWT_AGENT_STATE_STOPPED, "stopped");

	g_assert_cmpuint(when.told, ==, 1);
	g_assert_cmpuint(when.waiting, ==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 1);
	g_assert_cmpuint(count_told(&fixture, "gamma", CUT_WORDS), ==, 0);
	handed = read_all(&fixture);
	g_assert_cmpuint(clawt_test_count_substrings(handed, "Run me again."),
		==, 1);

	daemon_teardown(&fixture);
}

typedef enum {
	QUIET_BRIEF,        /* the work itself */
	QUIET_OLD_BRIEF,    /* and known by its contract alone */
	QUIET_RESUME,       /* the note that resumes a cut turn */
	QUIET_DAEMON,
	QUIET_ANSWER,
	QUIET_GONE,
	QUIET_ITSELF,
	QUIET_GROK,
	QUIET_OPERATOR,
	QUIET_OPEN,         /* the task is not over: the turn runs again */
	QUIET_HANDED_ON,    /* work on a task that somebody else has now */
	QUIET_STOPPED,      /* the operator stopped the agent */
	QUIET_USER_BRIEF,   /* the work itself, from the operator */
	QUIET_USER_RESUME,  /* and the note that resumes a turn on it */
	QUIET_OTHERS_TASK,  /* about a task of gamma's: none of beta's work */
	N_QUIET
} Quiet;

/* Nobody is told of these. */
static void
test_cut_turn_tells_nobody(
	gconstpointer data
){
	static const gchar *const froms[N_QUIET] = {
		"alpha", "alpha", "alpha", CLAWT_SYSTEM_SENDER, "alpha", "ghost",
		"beta", "grok:scout", "user", "alpha", "alpha", "alpha",
		"user", "user", "alpha"
	};
	Quiet quiet = GPOINTER_TO_INT(data);
	DaemonFixture fixture = { 0 };
	ClawtMailbox *mailbox;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *contract = NULL;
	g_autofree gchar *body = NULL;

	daemon_setup(&fixture);
	mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture.daemon->agents, "beta"));
	task_id = start_task(&fixture, quiet == QUIET_HANDED_ON ||
		quiet == QUIET_OTHERS_TASK ? "gamma" : "beta");
	contract = clawt_task_assignment_guidance(task_id);
	body = g_strconcat("Mind the tabs.",
		quiet == QUIET_OLD_BRIEF ? contract : "", NULL);
	item = clawt_mailbox_item_new(froms[quiet], "beta", body);
	clawt_mailbox_item_set_task_id(item, task_id);
	if (quiet == QUIET_BRIEF || quiet == QUIET_HANDED_ON ||
	    quiet == QUIET_USER_BRIEF)
		clawt_mailbox_item_set_brief(item, 1);
	if (quiet == QUIET_RESUME || quiet == QUIET_USER_RESUME)
		clawt_mailbox_item_set_subject(item, CLAWT_MAILBOX_RESUME_SUBJECT);
	if (quiet == QUIET_ANSWER)
		clawt_mailbox_item_set_invites_reply(item, FALSE);
	in_one_turn(&fixture, item, NULL, NULL);
	if (quiet != QUIET_OPEN && quiet != QUIET_HANDED_ON)
		clawt_task_manager_fail(fixture.daemon->tasks, task_id, "beta died");

	if (quiet == QUIET_STOPPED)
		clawt_daemon_turns_abandon(fixture.daemon, "beta",
			"its operator stopped it");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, quiet == QUIET_OPEN || quiet == QUIET_DAEMON ||
		quiet == QUIET_OPERATOR || quiet == QUIET_OTHERS_TASK ? 1 : 0);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "beta", CUT_WORDS), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "gamma", CUT_WORDS), ==, 0);

	daemon_teardown(&fixture);
}

/* ── What expired, through the daemon (VENTURE #1151) ────────────── */

static gint64
fake_clock(
	gpointer user_data
){
	return *(gint64 *)user_data;
}

static void
write_expired(
	DaemonFixture *fixture,
	const gchar   *body
){
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("alpha", "beta",
		body);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;

	clawt_mailbox_item_set_expires_at(item, 1);
	id = clawt_mailbox_post(clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture->daemon->agents, "beta")), item, &error);
	g_assert_no_error(error);
}

/*
 * `clawtilla mailbox purge` tells whoever wrote what it deletes, as the
 * sweep does; and the day's notice is found by the next daemon.
 */
static void
test_purge_tells_the_senders(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = G_GINT64_CONSTANT(1798804800);
	g_autoptr(JsonNode) frame = clawt_ipc_request_new("mailbox.purge", "1");
	g_autoptr(JsonNode) reply = NULL;
	JsonObject *payload;

	daemon_setup(&fixture);
	clawt_mailbox_router_set_clock(fixture.daemon->router, fake_clock, &now);
	write_expired(&fixture, "One.");
	clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new("agent", "beta",
		NULL));
	reply = clawt_daemon_handle_request(fixture.daemon, frame);
	g_assert_nonnull(reply);
	payload = json_object_get_object_member(json_node_get_object(reply),
		"payload");
	g_assert_cmpint(json_object_get_int_member(payload, "purged"), ==, 1);
	g_assert_cmpuint(count_told(&fixture, "alpha", "expired in its mailbox"),
		==, 1);

	restart(&fixture);
	clawt_mailbox_router_set_clock(fixture.daemon->router, fake_clock, &now);
	write_expired(&fixture, "Two.");
	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.daemon->router),
		==, 1);
	g_assert_cmpuint(count_told(&fixture, "alpha", "expired in its mailbox"),
		==, 1);

	daemon_teardown(&fixture);
}

/* ── A brief that expires unread fails the task (VENTURE #1156) ──── */

#define BRIEF_NOW  G_GINT64_CONSTANT(1798804800)
#define BRIEF_WEEK (7 * G_GINT64_CONSTANT(86400))
#define BRIEF_FAR  G_GINT64_CONSTANT(4102444800)
#define BRIEF_WHY  "brief expired unread"

/* System messages waiting for @agent_id. */
static guint
count_from_system(
	DaemonFixture *fixture,
	const gchar   *agent_id
){
	ClawtMailboxFilter all_items = { -1, 0, TRUE };
	g_autoptr(GPtrArray) items = clawt_mailbox_list(clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture->daemon->agents, agent_id)),
		&all_items);
	guint count = 0;
	guint i;

	for (i = 0; items != NULL && i < items->len; i++) {
		ClawtMailboxItem *item = g_ptr_array_index(items, i);

		if (g_strcmp0(clawt_mailbox_item_get_from(item),
				CLAWT_SYSTEM_SENDER) == 0)
			count++;
	}

	return count;
}

/* A task of alpha's that @assignee has not started. */
static ClawtTask *
pending_task(
	DaemonFixture *fixture,
	const gchar   *assignee
){
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(fixture->daemon->tasks,
		"alpha", assignee, "port the parser", NULL, &error);

	g_assert_no_error(error);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_PENDING);

	return task;
}

/*
 * Queues @body for @to as a brief of @task, written at @created and kept
 * until @expires.  @brief is the owner round, or 0 for a brief an older
 * daemon left unmarked.
 *
 * Returns: the item's id, to be freed
 */
static gchar *
queue_brief(
	DaemonFixture *fixture,
	ClawtTask     *task,
	const gchar   *to,
	guint          brief,
	gint64         created,
	gint64         expires,
	const gchar   *body
){
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new("alpha", to,
		body);
	g_autoptr(GError) error = NULL;
	gchar *id;

	clawt_mailbox_item_set_task_id(item, clawt_task_get_id(task));
	clawt_mailbox_item_set_brief(item, brief);
	clawt_mailbox_item_set_created_at(item, created);
	clawt_mailbox_item_set_expires_at(item, expires);
	id = clawt_mailbox_post(clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture->daemon->agents, to)), item, &error);
	g_assert_no_error(error);
	g_assert_nonnull(id);

	return id;
}

/* The current brief, queued a week ago and already past its expiry. */
static void
queue_expired_brief(
	DaemonFixture *fixture,
	ClawtTask     *task,
	const gchar   *to
){
	g_free(queue_brief(fixture, task, to, clawt_task_get_owner_round(task),
		BRIEF_NOW - BRIEF_WEEK, 1, "Port the parser."));
}

static void
arm_brief_clock(
	DaemonFixture *fixture,
	gint64        *now
){
	*now = BRIEF_NOW;
	clawt_mailbox_router_set_clock(fixture->daemon->router, fake_clock, now);
}

/* The delegator was told the task failed, and not that a message expired. */
static void
assert_one_failure(
	DaemonFixture *fixture,
	ClawtTask     *task
){
	const gchar *reason = clawt_task_get_reason(task);

	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_FAILED);
	g_assert_nonnull(reason);
	g_assert_nonnull(strstr(reason, "beta's brief expired unread"));
	g_assert_nonnull(strstr(reason, "7d00h"));
	g_assert_cmpuint(count_told(fixture, "alpha", "failed"), ==, 1);
	g_assert_cmpuint(count_told(fixture, "alpha", BRIEF_WHY), ==, 1);
	g_assert_cmpuint(count_told(fixture, "alpha", "expired in its mailbox"),
		==, 0);
	g_assert_cmpuint(count_from_system(fixture, "alpha"), ==, 1);
}

/* @task is still @state, and alpha was not told it failed. */
static void
assert_not_failed(
	DaemonFixture  *fixture,
	ClawtTask      *task,
	ClawtTaskState  state
){
	g_assert_cmpint(clawt_task_get_state(task), ==, state);
	g_assert_cmpuint(count_told(fixture, "alpha", "failed"), ==, 0);
}

/*
 * The brief of a task that is still pending passes its expiry.  The task
 * is failed, and the delegator is told once: the settle notice, not an
 * expired-message notice as well.
 */
static void
test_expired_brief_fails_the_task(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	queue_expired_brief(&fixture, task, "beta");
	g_assert_cmpuint(clawt_mailbox_router_sweep(fixture.daemon->router),
		==, 1);
	assert_one_failure(&fixture, task);

	daemon_teardown(&fixture);
}

/* `clawtilla mailbox purge` fails that task the same way. */
static void
test_purge_fails_the_task(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;
	g_autoptr(JsonNode) frame = clawt_ipc_request_new("mailbox.purge", "1");
	g_autoptr(JsonNode) reply = NULL;
	JsonObject *payload;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	queue_expired_brief(&fixture, task, "beta");
	clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new("agent", "beta",
		NULL));
	reply = clawt_daemon_handle_request(fixture.daemon, frame);
	g_assert_nonnull(reply);
	payload = json_object_get_object_member(json_node_get_object(reply),
		"payload");
	g_assert_cmpint(json_object_get_int_member(payload, "purged"), ==, 1);
	assert_one_failure(&fixture, task);

	daemon_teardown(&fixture);
}

/*
 * A brief left behind by a task that has already ended is still not an
 * expired-message notice, and it does not fail the task again.
 */
static void
test_expired_brief_of_an_ended_task(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	g_assert_true(clawt_task_manager_fail(fixture.daemon->tasks,
		clawt_task_get_id(task), "beta died"));
	g_assert_cmpuint(count_told(&fixture, "alpha", "failed"), ==, 1);
	queue_expired_brief(&fixture, task, "beta");
	clawt_mailbox_router_sweep(fixture.daemon->router);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_FAILED);
	g_assert_cmpstr(clawt_task_get_reason(task), ==, "beta died");
	g_assert_cmpuint(count_told(&fixture, "alpha", "failed"), ==, 1);
	g_assert_cmpuint(count_told(&fixture, "alpha", "expired in its mailbox"),
		==, 0);

	daemon_teardown(&fixture);
}

/* A note about an open task is not its brief, so the task stays pending. */
static void
test_expired_note_does_not_fail_the_task(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	g_free(queue_brief(&fixture, task, "beta", 0, BRIEF_NOW - BRIEF_WEEK, 1,
		"Mind the tabs."));
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_PENDING);
	g_assert_cmpuint(count_told(&fixture, "alpha", "expired in its mailbox"),
		==, 1);

	daemon_teardown(&fixture);
}

/*
 * The note and the brief expire together.  The note's sender is told it
 * expired, as a message about a task that is still open; the brief fails
 * the task, and that is a second notice, not a second telling of the brief.
 */
static void
test_expired_note_beside_the_brief(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	queue_expired_brief(&fixture, task, "beta");
	g_free(queue_brief(&fixture, task, "beta", 0, BRIEF_NOW - BRIEF_WEEK, 1,
		"Mind the tabs."));
	clawt_mailbox_router_sweep(fixture.daemon->router);
	g_assert_cmpint(clawt_task_get_state(task), ==, CLAWT_TASK_FAILED);
	g_assert_cmpuint(count_told(&fixture, "alpha", "failed"), ==, 1);
	g_assert_cmpuint(count_told(&fixture, "alpha", "expired in its mailbox"),
		==, 1);
	g_assert_cmpuint(count_told(&fixture, "alpha", "which has ended"), ==, 0);
	g_assert_cmpuint(count_from_system(&fixture, "alpha"), ==, 2);

	daemon_teardown(&fixture);
}

/*
 * An unmarked brief, known by the assignment contract, still fails the
 * task when it is addressed to the assignee who has it.
 */
static void
test_expired_legacy_brief_fails_the_task(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;
	g_autofree gchar *contract = NULL;
	g_autofree gchar *body = NULL;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	contract = clawt_task_assignment_guidance_for(task);
	body = g_strconcat("Port the parser.", contract, NULL);
	g_free(queue_brief(&fixture, task, "beta", 0, BRIEF_NOW - BRIEF_WEEK, 1, body));
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_one_failure(&fixture, task);

	daemon_teardown(&fixture);
}

/*
 * The same unmarked brief, addressed to whoever used to have the task,
 * does not fail it.  The contract does not name the assignee; the address
 * does.
 */
static void
test_expired_brief_to_a_former_assignee(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;
	g_autofree gchar *contract = NULL;
	g_autofree gchar *body = NULL;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	g_assert_true(clawt_task_transfer_owner(task, "gamma"));
	contract = clawt_task_assignment_guidance_for(task);
	body = g_strconcat("Port the parser.", contract, NULL);
	g_free(queue_brief(&fixture, task, "beta", 0, BRIEF_NOW - BRIEF_WEEK, 1, body));
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_PENDING);
	g_assert_cmpstr(clawt_task_get_assignee(task), ==, "gamma");

	daemon_teardown(&fixture);
}

/*
 * A brief numbered ahead of the owner round is the notice sent before a
 * handoff moves the task.  Expiring in the current assignee's mailbox, it
 * is not the brief the task is waiting on.
 */
static void
test_expired_brief_from_a_later_round(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	g_free(queue_brief(&fixture, task, "beta",
		clawt_task_get_owner_round(task) + 1, BRIEF_NOW - BRIEF_WEEK, 1,
		"Port the parser."));
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_PENDING);

	daemon_teardown(&fixture);
}

/* A brief from before the task came back to this assignee does not fail it. */
static void
test_expired_brief_from_an_earlier_round(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	g_assert_true(clawt_task_transfer_owner(task, "gamma"));
	g_assert_true(clawt_task_transfer_owner(task, "beta"));
	g_assert_cmpuint(clawt_task_get_owner_round(task), ==, 3);
	g_free(queue_brief(&fixture, task, "beta", 1, BRIEF_NOW - BRIEF_WEEK, 1,
		"Port the parser."));
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_PENDING);

	daemon_teardown(&fixture);
}

/* An older copy expiring while a current one is still queued does not fail it. */
static void
test_expired_brief_while_a_newer_one_waits(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;
	guint round;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	round = clawt_task_get_owner_round(task);
	g_free(queue_brief(&fixture, task, "beta", round, BRIEF_NOW - BRIEF_WEEK, 1,
		"Port the parser."));
	g_free(queue_brief(&fixture, task, "beta", round, BRIEF_NOW, BRIEF_FAR,
		"Port the parser, again."));
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_PENDING);

	daemon_teardown(&fixture);
}

/* And not while that copy is leased, which the sweep does not delete. */
static void
test_expired_brief_while_a_leased_one_waits(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;
	g_autofree gchar *id = NULL;
	g_autoptr(ClawtMailboxItem) leased = NULL;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	id = queue_brief(&fixture, task, "beta",
		clawt_task_get_owner_round(task), BRIEF_NOW, BRIEF_FAR,
		"Port the parser, again.");
	leased = clawt_mailbox_lease_id(clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture.daemon->agents, "beta")), id, 0);
	g_assert_nonnull(leased);
	queue_expired_brief(&fixture, task, "beta");
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_PENDING);

	daemon_teardown(&fixture);
}

/*
 * A nack puts the copy back to pending with a not_before, which is the
 * retry the sweep must still count as the brief being alive.
 */
static void
test_expired_brief_while_a_retry_waits(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;
	g_autofree gchar *id = NULL;
	g_autoptr(ClawtMailboxItem) leased = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	id = queue_brief(&fixture, task, "beta",
		clawt_task_get_owner_round(task), BRIEF_NOW, BRIEF_FAR,
		"Port the parser, again.");
	leased = clawt_mailbox_lease_id(clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture.daemon->agents, "beta")), id, 0);
	g_assert_nonnull(leased);
	g_assert_true(clawt_mailbox_nack(clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture.daemon->agents, "beta")), id,
		"try again", &error));
	g_assert_no_error(error);
	queue_expired_brief(&fixture, task, "beta");
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_PENDING);

	daemon_teardown(&fixture);
}

/* A task that is already running is not failed because its brief expired. */
static void
test_expired_brief_of_a_running_task(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	g_assert_true(clawt_task_manager_start(fixture.daemon->tasks,
		clawt_task_get_id(task)));
	queue_expired_brief(&fixture, task, "beta");
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_RUNNING);

	daemon_teardown(&fixture);
}

/* Nor one held for a blocker or a person, which is no longer pending. */
static void
test_expired_brief_of_a_blocked_task(void)
{
	DaemonFixture fixture = { 0 };
	gint64 now = 0;
	ClawtTask *task;

	daemon_setup(&fixture);
	arm_brief_clock(&fixture, &now);
	task = pending_task(&fixture, "beta");
	clawt_task_set_state(task, CLAWT_TASK_BLOCKED);
	queue_expired_brief(&fixture, task, "beta");
	clawt_mailbox_router_sweep(fixture.daemon->router);
	assert_not_failed(&fixture, task, CLAWT_TASK_BLOCKED);

	daemon_teardown(&fixture);
}

/* ── Each item of a cut turn by itself (VENTURE #1155) ───────────── */

static ClawtMailbox *
betas_mailbox(
	DaemonFixture *fixture
){
	return clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture->daemon->agents, "beta"));
}

/* beta is there again, and has what waits for it: what it was handed. */
static gchar *
betas_mail(
	DaemonFixture *fixture
){
	give_link(fixture, "beta");
	clawt_mailbox_router_drain(fixture->daemon->router, "beta");

	return read_all(fixture);
}

static guint
count_in(
	const gchar *text,
	const gchar *words
){
	return clawt_test_count_substrings(text, words);
}

/* An item for beta, of one turn with others. */
static ClawtMailboxItem *
part_of_a_turn(
	const gchar *from,
	const gchar *task_id,
	const gchar *body
){
	ClawtMailboxItem *item = clawt_mailbox_item_new(from, "beta", body);

	clawt_mailbox_item_set_task_id(item, task_id);
	if (g_strcmp0(from, CLAWT_SYSTEM_SENDER) == 0)
		clawt_mailbox_item_set_invites_reply(item, FALSE);

	return item;
}

/* A task that beta gave gamma, which has ended. */
static gchar *
ended_task_of_gammas(
	DaemonFixture *fixture
){
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(fixture->daemon->tasks,
		"beta", "gamma", "write the docs", NULL, &error);

	g_assert_no_error(error);
	clawt_task_manager_start(fixture->daemon->tasks, clawt_task_get_id(task));
	clawt_task_manager_fail(fixture->daemon->tasks, clawt_task_get_id(task),
		"for the test");

	return g_strdup(clawt_task_get_id(task));
}

/*
 * beta gave gamma a task and is reading the result when its process, or the
 * daemon, goes.  It has the result again, once, and the room no line that
 * says otherwise; cut again, the turn ends as interrupted.
 */
static void
test_a_cut_result_is_handed_over_again(
	gconstpointer data
){
	gboolean daemon_goes = GPOINTER_TO_INT(data);
	DaemonFixture fixture = { 0 };
	ClawtTask *task;
	g_autofree gchar *room = clawt_room_manager_direct_id("beta", "gamma");
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *third = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	task = clawt_task_manager_create(fixture.daemon->tasks, "beta", "gamma",
		"write the docs", NULL, &error);
	g_assert_no_error(error);
	clawt_task_manager_start(fixture.daemon->tasks, clawt_task_get_id(task));
	clawt_task_manager_complete(fixture.daemon->tasks,
		clawt_task_get_id(task), "THE RESULT");
	first = betas_mail(&fixture);
	g_assert_cmpuint(count_in(first, "THE RESULT"), ==, 1);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(betas_mailbox(&fixture)),
		==, 1);

	if (daemon_goes) {
		restart(&fixture);
	} else {
		kill_process(&fixture, "beta");
		g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
			==, 1);
	}
	g_assert_cmpuint(count_interrupted(&fixture, room), ==, 0);
	second = betas_mail(&fixture);
	g_assert_cmpuint(count_in(second, "THE RESULT"), ==, 1);
	g_assert_cmpuint(count_in(second, "handed to you a second time"), ==, 1);

	if (daemon_goes) {
		restart(&fixture);
	} else {
		kill_process(&fixture, "beta");
		g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
			==, 0);
	}
	g_assert_cmpuint(count_interrupted(&fixture, room), ==, 1);
	third = betas_mail(&fixture);
	g_assert_cmpuint(count_in(third, "THE RESULT"), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * One turn with a message about beta's own task that failed with it, or the
 * brief of one that is gamma's now, between a result and a message about
 * something else.  The first stays, and the room and its sender hear so;
 * the others are handed over again, once.
 */
static void
test_each_part_goes_its_way(
	gconstpointer data
){
	gboolean moved = GPOINTER_TO_INT(data);
	DaemonFixture fixture = { 0 };
	g_autofree gchar *room = clawt_room_manager_direct_id("alpha", "beta");
	g_autofree gchar *own = NULL;
	g_autofree gchar *given = NULL;
	g_autofree gchar *handed = NULL;
	g_autofree gchar *again = NULL;
	g_autoptr(ClawtMailboxItem) result = NULL;
	g_autoptr(ClawtMailboxItem) work = NULL;
	g_autoptr(ClawtMailboxItem) other = NULL;
	g_autoptr(ClawtMessage) line = NULL;
	const gchar *said;

	daemon_setup(&fixture);
	own = start_task(&fixture, "beta");
	given = ended_task_of_gammas(&fixture);
	result = part_of_a_turn(CLAWT_SYSTEM_SENDER, given, "THE RESULT");
	work = part_of_a_turn("alpha", own, "OWN WORK");
	other = part_of_a_turn("gamma", NULL, "SOMETHING ELSE");
	if (moved)
		clawt_mailbox_item_set_brief(work, 1);
	in_one_turn(&fixture, result, work, other);
	if (moved)
		g_assert_true(clawt_task_transfer_owner(clawt_task_manager_get(
			fixture.daemon->tasks, own), "gamma"));
	else
		clawt_task_manager_fail(fixture.daemon->tasks, own, "beta died");

	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 1);
	g_assert_cmpuint(count_interrupted(&fixture, room), ==, 1);
	line = last_interrupted(&fixture, room);
	said = clawt_message_get_body(line);
	g_test_message("%s", said);
	g_assert_nonnull(strstr(said, "part of it will not be resumed"));
	g_assert_nonnull(strstr(said, moved ? "had been handed on"
		: "had already ended"));
	g_assert_nonnull(strstr(said, "The rest is handed over again"));
	g_assert_nonnull(strstr(said, "OWN WORK"));
	g_assert_nonnull(strstr(said, "a message from 'alpha'"));
	g_assert_null(strstr(said, "THE RESULT"));
	g_assert_null(strstr(said, "SOMETHING ELSE"));
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==,
		moved ? 0 : 1);
	g_assert_cmpuint(count_told(&fixture, "gamma", CUT_WORDS), ==, 0);

	handed = betas_mail(&fixture);
	g_assert_cmpuint(count_in(handed, "THE RESULT"), ==, 1);
	g_assert_cmpuint(count_in(handed, "SOMETHING ELSE"), ==, 1);
	g_assert_cmpuint(count_in(handed, "OWN WORK"), ==, 0);
	g_assert_nonnull(strstr(handed, "is not yours to carry on"));

	/*
	 * A third time nothing is.  (The notice that gamma's task failed went
	 * over with them, for the first time, and may come back.)
	 */
	kill_process(&fixture, "beta");
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	again = betas_mail(&fixture);
	g_assert_cmpuint(count_in(again, "THE RESULT"), ==, 0);
	g_assert_cmpuint(count_in(again, "SOMETHING ELSE"), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==,
		moved ? 0 : 1);

	daemon_teardown(&fixture);
}

typedef enum {
	KEPT_OUTWARD,   /* the turn acted outside the fleet */
	KEPT_RERUN,     /* or was a rerun */
	KEPT_STOPPED,   /* or its agent was stopped by the operator */
	N_KEPT
} Kept;

/*
 * Such a turn is handed back in no part.  An operator's stop tells
 * nobody.  One that acted outward, or was a rerun, tells the sender of
 * the message about the ended task, once (VENTURE #1161).
 */
static void
test_what_ends_a_turn_ends_all_of_it(
	gconstpointer data
){
	Kept kept = GPOINTER_TO_INT(data);
	DaemonFixture fixture = { 0 };
	g_autofree gchar *room = clawt_room_manager_direct_id("alpha", "beta");
	g_autofree gchar *own = NULL;
	g_autofree gchar *given = NULL;
	g_autoptr(ClawtMailboxItem) result = NULL;
	g_autoptr(ClawtMailboxItem) work = NULL;
	g_autoptr(ClawtMessage) line = NULL;
	g_autoptr(GError) error = NULL;
	gint64 turn;

	daemon_setup(&fixture);
	own = start_task(&fixture, "beta");
	given = ended_task_of_gammas(&fixture);
	result = part_of_a_turn(CLAWT_SYSTEM_SENDER, given, "THE RESULT");
	work = part_of_a_turn("alpha", own, "OWN WORK");
	if (kept == KEPT_RERUN)
		clawt_mailbox_item_set_replays(result, 1);
	turn = in_one_turn(&fixture, result, work, NULL);
	if (kept == KEPT_OUTWARD)
		g_assert_true(clawt_mailbox_turn_mark_outward(
			betas_mailbox(&fixture), turn, "sent the operator a message",
			&error));
	clawt_task_manager_fail(fixture.daemon->tasks, own, "beta died");
	if (kept == KEPT_STOPPED)
		clawt_daemon_turns_abandon(fixture.daemon, "beta",
			"its operator stopped it");

	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(count_interrupted(&fixture, room), ==, 1);
	line = last_interrupted(&fixture, room);
	g_assert_nonnull(strstr(clawt_message_get_body(line),
		"will not be resumed"));
	g_assert_null(strstr(clawt_message_get_body(line), "The rest"));
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==,
		kept == KEPT_STOPPED ? 0 : 1);
	{
		g_autofree gchar *handed = betas_mail(&fixture);

		g_assert_cmpuint(count_in(handed, "THE RESULT"), ==, 0);
		g_assert_cmpuint(count_in(handed, "OWN WORK"), ==, 0);
	}

	daemon_teardown(&fixture);
}

typedef enum {
	NOTICE_NEWS,       /* an answer beta waited for, say */
	NOTICE_WORK,       /* changes asked for, a wait over, a nudge */
	NOTICE_ONCE,       /* #1145's and #1151's, with a key */
	NOTICE_OPERATOR,   /* not the daemon's, and not dropped (#493) */
	N_NOTICES
} Notice;

/*
 * beta was reading a notice about its own task, which has ended.  News it
 * has again, with a line that the task is over; to go on with the task it is
 * not told again.
 */
static void
test_notices_about_its_own_task(
	gconstpointer data
){
	Notice notice = GPOINTER_TO_INT(data);
	gboolean again = notice != NOTICE_WORK;
	DaemonFixture fixture = { 0 };
	ClawtMailbox *mailbox;
	g_autofree gchar *own = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *third = NULL;
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(GError) error = NULL;

	daemon_setup(&fixture);
	mailbox = betas_mailbox(&fixture);
	own = start_task(&fixture, "beta");
	message = clawt_message_new(clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.daemon->rooms, "alpha",
			"beta")), CLAWT_SYSTEM_SENDER, "Take the left one.");
	clawt_message_set_task_id(message, own);
	clawt_message_set_only_for(message, "beta");
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_work(message, notice == NOTICE_WORK);
	if (notice == NOTICE_ONCE) {
		clawt_message_set_one_way(message, TRUE);
		clawt_message_set_once_key(message, "unread:task-9:0:1");
	}
	if (notice == NOTICE_OPERATOR) {
		clawt_mailbox_router_send_to(fixture.daemon->router, "user", "beta",
			"Take the left one.", own, 0, &error);
	} else {
		clawt_mailbox_router_send(fixture.daemon->router, message, &error);
	}
	g_assert_no_error(error);
	first = betas_mail(&fixture);
	g_assert_cmpuint(count_in(first, "Take the left one."), ==, 1);
	g_assert_null(strstr(first, "do no more work on it"));

	kill_process(&fixture, "beta");
	clawt_task_manager_fail(fixture.daemon->tasks, own, "beta died");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, again ? 1 : 0);
	second = betas_mail(&fixture);
	g_test_message("%s", second);
	g_assert_cmpuint(count_in(second, "Take the left one."), ==,
		again ? 1 : 0);
	g_assert_cmpint(strstr(second, "do no more work on it") != NULL, ==,
		again && notice != NOTICE_OPERATOR);
	g_assert_cmpint(strstr(second, "has already ended (failed)") != NULL, ==,
		notice == NOTICE_OPERATOR);
	g_assert_cmpint(strstr(second, "handed to you a second time") != NULL,
		==, again);
	if (notice == NOTICE_ONCE)
		g_assert_true(clawt_mailbox_has_key(mailbox, "unread:task-9:0:1"));

	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	third = betas_mail(&fixture);
	g_assert_cmpuint(count_in(third, "Take the left one."), ==, 0);

	/*
	 * The line is for what is handed over again, not for every notice:
	 * neither for one alone, nor for the parts of a merged delivery.
	 */
	if (notice == NOTICE_NEWS) {
		guint parts;

		for (parts = 1; parts <= 2; parts++) {
			g_autofree gchar *later = NULL;
			guint i;

			kill_process(&fixture, "beta");
			for (i = 0; i < parts; i++) {
				g_autoptr(ClawtMessage) next = clawt_message_new(
					clawt_message_get_room_id(message),
					CLAWT_SYSTEM_SENDER, "And then the right one.");

				clawt_message_set_task_id(next, own);
				clawt_message_set_only_for(next, "beta");
				clawt_message_set_invites_reply(next, FALSE);
				clawt_mailbox_router_send(fixture.daemon->router, next,
					&error);
				g_assert_no_error(error);
			}

			later = betas_mail(&fixture);
			g_test_message("%s", later);
			g_assert_cmpuint(count_in(later, "And then the right one."),
				==, parts);
			g_assert_null(strstr(later, "do no more work on it"));
		}
	}

	daemon_teardown(&fixture);
}

typedef enum {
	SESSION_WHOLE,     /* nothing of the turn was beta's own work */
	SESSION_PART,      /* something of it was, and is over */
	SESSION_BEHIND,    /* so was something of another turn of the session */
	SESSION_ANSWER,    /* the work is over, and nothing stays behind */
	SESSION_MOVED,     /* the same, of work that is gamma's now */
	N_SESSIONS
} Session;

#define RESUMED "your session has been resumed"

/*
 * The session of a turn that was at work which is over is not resumed, for
 * any turn of it: told to carry on, it would carry on that.  What goes back
 * is handed over again instead.  Any other session is, as ever.
 */
static void
test_which_sessions_are_resumed(
	gconstpointer data
){
	Session session = GPOINTER_TO_INT(data);
	DaemonFixture fixture = { 0 };
	ClawtMailbox *mailbox;
	g_autofree gchar *room = clawt_room_manager_direct_id("alpha", "beta");
	g_autofree gchar *own = NULL;
	g_autofree gchar *given = NULL;
	g_autofree gchar *handed = NULL;
	g_autoptr(ClawtMailboxItem) result = NULL;
	g_autoptr(ClawtMailboxItem) work = NULL;
	g_autoptr(ClawtMailboxItem) other = NULL;

	daemon_setup(&fixture);
	mailbox = betas_mailbox(&fixture);
	own = start_task(&fixture, "beta");
	given = ended_task_of_gammas(&fixture);
	result = part_of_a_turn(CLAWT_SYSTEM_SENDER, given, "THE RESULT");
	other = part_of_a_turn("gamma", NULL, "SOMETHING ELSE");
	work = part_of_a_turn(session == SESSION_ANSWER ? CLAWT_SYSTEM_SENDER
		: "alpha", own, "OWN WORK");

	switch (session) {
	case SESSION_PART:
		in_one_turn(&fixture, result, work, other);
		break;
	case SESSION_BEHIND:
		in_one_turn(&fixture, result, other, NULL);
		in_one_turn(&fixture, work, NULL, NULL);
		break;
	case SESSION_ANSWER:
	case SESSION_MOVED:
		in_one_turn(&fixture, work, NULL, NULL);
		in_one_turn(&fixture, result, other, NULL);
		break;
	default:
		in_one_turn(&fixture, result, other, NULL);
		break;
	}
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room,
		"0b6c1f3e-0000-4000-8000-000000001155", NULL));
	if (session == SESSION_MOVED)
		clawt_task_transfer_owner(clawt_task_manager_get(
			fixture.daemon->tasks, own), "gamma");
	else
		clawt_task_manager_fail(fixture.daemon->tasks, own, "beta died");

	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"), ==,
		session == SESSION_ANSWER || session == SESSION_MOVED ? 2 : 1);
	g_assert_cmpuint(clawt_mailbox_turn_count_open(mailbox), ==, 0);
	handed = betas_mail(&fixture);
	g_assert_cmpuint(count_in(handed, RESUMED), ==,
		session == SESSION_WHOLE ? 1 : 0);
	g_assert_cmpuint(count_in(handed, "THE RESULT"), ==,
		session == SESSION_WHOLE ? 0 : 1);
	g_assert_cmpuint(count_in(handed, "SOMETHING ELSE"), ==,
		session == SESSION_WHOLE ? 0 : 1);
	g_assert_cmpuint(count_in(handed, "OWN WORK"), ==,
		session == SESSION_ANSWER || session == SESSION_MOVED ? 1 : 0);

	daemon_teardown(&fixture);
}

/* ── A turn that will not be run again (VENTURE #1161) ───────────── */

#define LOST_WORDS    "cut short after it had begun"
#define EXPIRED_WORDS "expired in its mailbox"

static void
mark_cut(DaemonFixture *fixture, gint64 turn)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_mailbox_turn_mark_outward(betas_mailbox(fixture),
		turn, "sent the operator a message", &error));
	g_assert_no_error(error);
}

/* Posted, and left pending: the turn's message is back in the queue. */
static gint64
open_pending_turn(DaemonFixture *fixture, ClawtMailboxItem *item)
{
	ClawtMailbox *mailbox = betas_mailbox(fixture);
	g_autofree gchar *room = clawt_room_manager_direct_id("alpha", "beta");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	const gchar *ids[2];
	gint64 turn;

	clawt_room_manager_get_direct(fixture->daemon->rooms, "alpha", "beta");

	if (clawt_mailbox_item_get_room(item) == NULL)
		clawt_mailbox_item_set_room(item, room);

	id = clawt_mailbox_post(mailbox, item, &error);
	g_assert_no_error(error);
	ids[0] = id;
	ids[1] = NULL;
	turn = clawt_mailbox_turn_open(mailbox, room, ids,
		clawt_mailbox_item_get_replays(item), &error);
	g_assert_no_error(error);
	g_assert_cmpint(turn, >, 0);

	return turn;
}

static ClawtMailboxItem *
one_lost(DaemonFixture *fixture, const gchar *agent, const gchar *quote)
{
	g_autoptr(GPtrArray) notices = told(fixture, agent, LOST_WORDS);
	ClawtMailboxItem *notice;
	const gchar *body;
	const gchar *key;

	g_assert_cmpuint(notices->len, ==, 1);
	notice = g_ptr_array_index(notices, 0);
	body = clawt_mailbox_item_get_body(notice);
	g_test_message("%s", body);
	g_assert_nonnull(strstr(body, quote));
	g_assert_nonnull(strstr(body, "will not be run again"));
	g_assert_nonnull(strstr(body, "check what was done before you send"));
	g_assert_null(clawt_mailbox_item_get_task_id(notice));
	g_assert_true(clawt_mailbox_item_get_one_way(notice));
	g_assert_cmpint(clawt_mailbox_item_get_priority(notice), ==,
		CLAWT_PRIORITY_HIGH);
	key = clawt_mailbox_item_get_idempotency_key(notice);
	g_assert_nonnull(key);
	g_assert_true(g_str_has_prefix(key, "cut:beta:"));

	return clawt_mailbox_item_copy(notice);
}

/* An outward turn tells its sender once, and names no open task. */
static void
test_lost_turn_outward(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(ClawtMailboxItem) notice = NULL;

	daemon_setup(&fixture);
	item = clawt_mailbox_item_new("alpha", "beta", "Keep the old column.");
	clawt_mailbox_item_set_depth(item, 3);
	mark_cut(&fixture, in_one_turn(&fixture, item, NULL, NULL));
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	notice = one_lost(&fixture, "alpha", "Keep the old column.");
	g_assert_cmpint(clawt_mailbox_item_get_depth(notice), ==, 2);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 0);

	daemon_teardown(&fixture);
}

/* A rerun cut again is the same notice, without an outward mark. */
static void
test_lost_turn_rerun(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(ClawtMailboxItem) notice = NULL;

	daemon_setup(&fixture);
	item = clawt_mailbox_item_new("alpha", "beta", "Run that once already.");
	clawt_mailbox_item_set_replays(item, 1);
	in_one_turn(&fixture, item, NULL, NULL);
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	notice = one_lost(&fixture, "alpha", "Run that once already.");
	g_assert_nonnull(notice);

	daemon_teardown(&fixture);
}

/* Two messages of one sender in one turn are one notice. */
static void
test_lost_turn_two_of_one_sender(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) first = NULL;
	g_autoptr(ClawtMailboxItem) second = NULL;
	g_autoptr(GPtrArray) notices = NULL;
	const gchar *body;

	daemon_setup(&fixture);
	first = clawt_mailbox_item_new("alpha", "beta", "Keep the old column.");
	second = clawt_mailbox_item_new("alpha", "beta", "And the index.");
	mark_cut(&fixture, in_one_turn(&fixture, first, second, NULL));
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	notices = told(&fixture, "alpha", LOST_WORDS);
	g_assert_cmpuint(notices->len, ==, 1);
	body = clawt_mailbox_item_get_body(g_ptr_array_index(notices, 0));
	g_test_message("%s", body);
	g_assert_nonnull(strstr(body, "Your 2 messages"));
	g_assert_nonnull(strstr(body, "Keep the old column."));
	g_assert_null(strstr(body, "And the index."));

	daemon_teardown(&fixture);
}

/* Two senders of one turn are told one each. */
static void
test_lost_turn_two_senders(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) alpha = NULL;
	g_autoptr(ClawtMailboxItem) gamma = NULL;

	g_autoptr(GPtrArray) alpha_mail = NULL;

	daemon_setup(&fixture);
	alpha = clawt_mailbox_item_new("alpha", "beta", "From alpha.");
	gamma = clawt_mailbox_item_new("gamma", "beta", "From gamma.");
	mark_cut(&fixture, in_one_turn(&fixture, alpha, gamma, NULL));
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 1);
	g_assert_cmpuint(count_told(&fixture, "gamma", LOST_WORDS), ==, 1);
	alpha_mail = told(&fixture, "alpha", LOST_WORDS);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(alpha_mail, 0)), "From alpha."));

	daemon_teardown(&fixture);
}

/*
 * Two turns are two notices.  The key names the turn, so a second turn
 * of the same sender is not swallowed by the first.
 */
static void
test_lost_turn_two_turns(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) first = NULL;
	g_autoptr(ClawtMailboxItem) second = NULL;
	g_autoptr(GPtrArray) notices = NULL;
	const gchar *key_a;
	const gchar *key_b;

	daemon_setup(&fixture);
	first = clawt_mailbox_item_new("alpha", "beta", "Turn one.");
	second = clawt_mailbox_item_new("alpha", "beta", "Turn two.");
	mark_cut(&fixture, in_one_turn(&fixture, first, NULL, NULL));
	mark_cut(&fixture, in_one_turn(&fixture, second, NULL, NULL));
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	notices = told(&fixture, "alpha", LOST_WORDS);
	g_assert_cmpuint(notices->len, ==, 2);
	key_a = clawt_mailbox_item_get_idempotency_key(
		g_ptr_array_index(notices, 0));
	key_b = clawt_mailbox_item_get_idempotency_key(
		g_ptr_array_index(notices, 1));
	g_assert_nonnull(key_a);
	g_assert_nonnull(key_b);
	g_assert_cmpstr(key_a, !=, key_b);

	daemon_teardown(&fixture);
}

/* The task has ended as well: the ended-task notice, and not this one. */
static void
test_lost_turn_ended_task(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(GPtrArray) notices = NULL;
	g_autofree gchar *task_id = NULL;
	ClawtMailboxItem *notice;
	const gchar *key;

	daemon_setup(&fixture);
	task_id = start_task(&fixture, "beta");
	mark_cut(&fixture, in_its_turn(&fixture, "alpha", task_id,
		"About the ended task."));
	clawt_task_manager_fail(fixture.daemon->tasks, task_id, "beta died");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 0);
	notices = told(&fixture, "alpha", CUT_WORDS);
	g_assert_cmpuint(notices->len, ==, 1);
	notice = g_ptr_array_index(notices, 0);
	g_assert_cmpstr(clawt_mailbox_item_get_task_id(notice), ==, task_id);
	key = clawt_mailbox_item_get_idempotency_key(notice);
	g_assert_nonnull(key);
	g_assert_true(g_str_has_prefix(key, "unread:"));

	daemon_teardown(&fixture);
}

/* A second settle, and a second daemon, do not tell again. */
static void
test_lost_turn_told_once(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;

	daemon_setup(&fixture);
	item = clawt_mailbox_item_new("alpha", "beta", "Only once.");
	mark_cut(&fixture, in_one_turn(&fixture, item, NULL, NULL));
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 1);
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 1);

	restart(&fixture);
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 1);
	restart(&fixture);
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 1);

	daemon_teardown(&fixture);
}

/* The operator stopped the agent.  Not a crash, and nobody is told. */
static void
test_lost_turn_quiet_stopped(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;

	daemon_setup(&fixture);
	item = clawt_mailbox_item_new("alpha", "beta", "Do not tell.");
	mark_cut(&fixture, in_one_turn(&fixture, item, NULL, NULL));
	clawt_daemon_turns_abandon(fixture.daemon, "beta",
		"its operator stopped it");
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 0);

	daemon_teardown(&fixture);
}

/* The brief of work somebody else has now. */
static void
test_lost_turn_quiet_handed_on(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autofree gchar *task_id = NULL;

	daemon_setup(&fixture);
	task_id = start_task(&fixture, "beta");
	item = clawt_mailbox_item_new("alpha", "beta", "The brief.");
	clawt_mailbox_item_set_task_id(item, task_id);
	clawt_mailbox_item_set_brief(item, 1);
	mark_cut(&fixture, in_one_turn(&fixture, item, NULL, NULL));
	g_assert_true(clawt_task_transfer_owner(clawt_task_manager_get(
		fixture.daemon->tasks, task_id), "gamma"));
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 0);

	daemon_teardown(&fixture);
}

/* The message is pending again.  It is not lost. */
static void
test_lost_turn_quiet_queued(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;

	daemon_setup(&fixture);
	item = clawt_mailbox_item_new("alpha", "beta", "Still queued.");
	mark_cut(&fixture, open_pending_turn(&fixture, item));
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", EXPIRED_WORDS), ==, 0);

	daemon_teardown(&fixture);
}

/*
 * Expired takes the expiry notice, and not the lost-turn one.
 *
 * A lease refuses an item that has already expired, and nothing updates
 * a stored expires_at.  The item is acked while it is still deliverable,
 * then the second it was given is waited out.  The row stays: a purge
 * deletes pending and failed items, not an acknowledged one.
 */
static void
test_lost_turn_expired(void)
{
	DaemonFixture fixture = { 0 };
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autoptr(GPtrArray) notices = NULL;
	ClawtMailboxItem *notice;
	gint64 expires;
	gint64 deadline;

	daemon_setup(&fixture);
	item = clawt_mailbox_item_new("alpha", "beta", "This one expired.");
	expires = g_get_real_time() / G_USEC_PER_SEC + 2;
	clawt_mailbox_item_set_expires_at(item, expires);
	mark_cut(&fixture, in_one_turn(&fixture, item, NULL, NULL));
	deadline = expires + 5;
	while (g_get_real_time() / G_USEC_PER_SEC <= expires) {
		g_assert_cmpint(g_get_real_time() / G_USEC_PER_SEC, <, deadline);
		g_usleep(200000);
	}
	clawt_daemon_turns_recover(fixture.daemon, "beta");
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 0);
	notices = told(&fixture, "alpha", EXPIRED_WORDS);
	g_assert_cmpuint(notices->len, ==, 1);
	notice = g_ptr_array_index(notices, 0);
	g_assert_null(clawt_mailbox_item_get_task_id(notice));
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(notice),
		"This one expired."));

	daemon_teardown(&fixture);
}

/*
 * A resumed turn cut again.  The record holds the note, which tells
 * nobody.  The carrier and the folded message are what was lost.
 */
static void
test_lost_turn_resumed_again(void)
{
	DaemonFixture fixture = { 0 };
	ClawtMailbox *mailbox;
	g_autofree gchar *room = clawt_room_manager_direct_id("alpha", "beta");
	g_autoptr(ClawtMailboxItem) carrier = NULL;
	g_autoptr(ClawtMailboxItem) folded = NULL;
	g_autoptr(GPtrArray) alpha = NULL;
	g_autoptr(GPtrArray) gamma = NULL;
	g_autofree gchar *handed = NULL;

	daemon_setup(&fixture);
	mailbox = betas_mailbox(&fixture);
	carrier = clawt_mailbox_item_new("alpha", "beta", "The carrier text.");
	folded = clawt_mailbox_item_new("gamma", "beta", "The folded text.");
	in_one_turn(&fixture, carrier, NULL, NULL);
	in_one_turn(&fixture, folded, NULL, NULL);
	g_assert_true(clawt_mailbox_turn_set_cli_session(mailbox, room,
		"0b6c1f3e-0000-4000-8000-000000001161", NULL));
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 1);
	g_assert_cmpuint(count_told(&fixture, "alpha", LOST_WORDS), ==, 0);
	g_assert_cmpuint(count_told(&fixture, "gamma", LOST_WORDS), ==, 0);

	handed = betas_mail(&fixture);
	g_assert_cmpuint(count_in(handed, RESUMED), ==, 1);
	kill_process(&fixture, "beta");
	g_assert_cmpuint(clawt_daemon_turns_recover(fixture.daemon, "beta"),
		==, 0);

	alpha = told(&fixture, "alpha", LOST_WORDS);
	gamma = told(&fixture, "gamma", LOST_WORDS);
	g_assert_cmpuint(alpha->len, ==, 1);
	g_assert_cmpuint(gamma->len, ==, 1);
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(alpha, 0)), "The carrier text."));
	g_assert_nonnull(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(gamma, 0)), "The folded text."));
	g_assert_null(strstr(clawt_mailbox_item_get_body(
		g_ptr_array_index(alpha, 0)), RESUMED));
	g_assert_cmpuint(count_told(&fixture, "alpha", CUT_WORDS), ==, 0);

	daemon_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	static const gchar *const quiet_names[N_QUIET] = {
		"brief", "brief-by-contract", "resume-note", "daemon", "answer",
		"gone", "itself", "grok", "operator", "task-open", "handed-on",
		"operator-stop", "operators-brief",
		"operators-resume-note", "others-task"
	};
	guint i;

	clawt_test_init(&argc, &argv);

	g_test_add_func("/replay/outward-per-tool-class",
		test_outward_per_tool_class);
	g_test_add_func("/replay/unmarked-is-rerun-once",
		test_unmarked_is_rerun_once);
	g_test_add_func("/replay/marked-becomes-interrupted",
		test_marked_becomes_interrupted);
	g_test_add_func("/replay/veto-stops-a-rerun", test_veto_stops_a_rerun);
	g_test_add_func("/replay/records-survive-reopening",
		test_records_survive_reopening);
	g_test_add_func("/replay/daemon-reruns-once-and-notices-the-rest",
		test_daemon_restart_reruns_once_and_notices_the_rest);
	g_test_add_func("/replay/ended-turns-leave-nothing",
		test_ended_turns_leave_nothing);
	g_test_add_func("/replay/operator-stop-is-not-rerun",
		test_operator_stop_is_not_rerun);
	g_test_add_func("/replay/interrupted-notice-membership",
		test_interrupted_notice_membership);
	g_test_add_func("/replay/notice-is-marked",
		test_notice_is_marked_on_the_wire);
	g_test_add_func("/replay/untaken-goes-back-when-the-link-drops",
		test_untaken_goes_back_when_the_link_drops);
	g_test_add_func("/replay/untaken-mid-turn-is-left",
		test_untaken_mid_turn_is_left);
	g_test_add_func("/replay/untaken-is-reported-once",
		test_untaken_is_reported_once);

	g_test_add_func("/replay/cut-turn/its-senders-are-told",
		test_cut_turn_tells_its_senders);
	g_test_add_data_func("/replay/cut-turn/told-once/cut-first",
		GINT_TO_POINTER(TRUE), test_cut_and_dropped_are_told_once);
	g_test_add_data_func("/replay/cut-turn/told-once/dropped-first",
		GINT_TO_POINTER(FALSE), test_cut_and_dropped_are_told_once);
	g_test_add_func("/replay/cut-turn/told-at-the-start",
		test_cut_turn_is_told_at_the_start);
	g_test_add_func("/replay/cut-turn/told-last", test_cut_turn_is_told_last);
	g_test_add_func("/replay/lost-turn/outward", test_lost_turn_outward);
	g_test_add_func("/replay/lost-turn/rerun", test_lost_turn_rerun);
	g_test_add_func("/replay/lost-turn/two-of-one-sender",
		test_lost_turn_two_of_one_sender);
	g_test_add_func("/replay/lost-turn/two-senders",
		test_lost_turn_two_senders);
	g_test_add_func("/replay/lost-turn/two-turns", test_lost_turn_two_turns);
	g_test_add_func("/replay/lost-turn/ended-task",
		test_lost_turn_ended_task);
	g_test_add_func("/replay/lost-turn/told-once", test_lost_turn_told_once);
	g_test_add_func("/replay/lost-turn/quiet/stopped",
		test_lost_turn_quiet_stopped);
	g_test_add_func("/replay/lost-turn/quiet/handed-on",
		test_lost_turn_quiet_handed_on);
	g_test_add_func("/replay/lost-turn/quiet/queued",
		test_lost_turn_quiet_queued);
	g_test_add_func("/replay/lost-turn/expired", test_lost_turn_expired);
	g_test_add_func("/replay/lost-turn/resumed-again",
		test_lost_turn_resumed_again);
	for (i = 0; i < N_QUIET; i++) {
		g_autofree gchar *path = g_strdup_printf(
			"/replay/cut-turn/nobody-told/%s", quiet_names[i]);

		g_test_add_data_func(path, GINT_TO_POINTER(i),
			test_cut_turn_tells_nobody);
	}
	g_test_add_func("/replay/expired/purge-tells-the-senders",
		test_purge_tells_the_senders);
	g_test_add_func("/replay/expired/brief-fails-the-task",
		test_expired_brief_fails_the_task);
	g_test_add_func("/replay/expired/purge-fails-the-task",
		test_purge_fails_the_task);
	g_test_add_func("/replay/expired/brief-of-an-ended-task",
		test_expired_brief_of_an_ended_task);
	g_test_add_func("/replay/expired/a-note-does-not-fail-it",
		test_expired_note_does_not_fail_the_task);
	g_test_add_func("/replay/expired/note-beside-the-brief",
		test_expired_note_beside_the_brief);
	g_test_add_func("/replay/expired/legacy-contract",
		test_expired_legacy_brief_fails_the_task);
	g_test_add_func("/replay/expired/former-assignee",
		test_expired_brief_to_a_former_assignee);
	g_test_add_func("/replay/expired/later-round",
		test_expired_brief_from_a_later_round);
	g_test_add_func("/replay/expired/earlier-round",
		test_expired_brief_from_an_earlier_round);
	g_test_add_func("/replay/expired/newer-copy-waits",
		test_expired_brief_while_a_newer_one_waits);
	g_test_add_func("/replay/expired/leased-copy-waits",
		test_expired_brief_while_a_leased_one_waits);
	g_test_add_func("/replay/expired/retry-waits",
		test_expired_brief_while_a_retry_waits);
	g_test_add_func("/replay/expired/running-is-not-failed",
		test_expired_brief_of_a_running_task);
	g_test_add_func("/replay/expired/blocked-is-not-failed",
		test_expired_brief_of_a_blocked_task);

	g_test_add_data_func("/replay/items/result/process-gone",
		GINT_TO_POINTER(FALSE), test_a_cut_result_is_handed_over_again);
	g_test_add_data_func("/replay/items/result/daemon-gone",
		GINT_TO_POINTER(TRUE), test_a_cut_result_is_handed_over_again);
	g_test_add_data_func("/replay/items/mixed/ended",
		GINT_TO_POINTER(FALSE), test_each_part_goes_its_way);
	g_test_add_data_func("/replay/items/mixed/handed-on",
		GINT_TO_POINTER(TRUE), test_each_part_goes_its_way);
	g_test_add_data_func("/replay/items/none/acted-outward",
		GINT_TO_POINTER(KEPT_OUTWARD), test_what_ends_a_turn_ends_all_of_it);
	g_test_add_data_func("/replay/items/none/rerun",
		GINT_TO_POINTER(KEPT_RERUN), test_what_ends_a_turn_ends_all_of_it);
	g_test_add_data_func("/replay/items/none/operator-stop",
		GINT_TO_POINTER(KEPT_STOPPED), test_what_ends_a_turn_ends_all_of_it);
	g_test_add_data_func("/replay/items/own-task/news",
		GINT_TO_POINTER(NOTICE_NEWS), test_notices_about_its_own_task);
	g_test_add_data_func("/replay/items/own-task/work",
		GINT_TO_POINTER(NOTICE_WORK), test_notices_about_its_own_task);
	g_test_add_data_func("/replay/items/own-task/told-once",
		GINT_TO_POINTER(NOTICE_ONCE), test_notices_about_its_own_task);
	g_test_add_data_func("/replay/items/own-task/operator",
		GINT_TO_POINTER(NOTICE_OPERATOR), test_notices_about_its_own_task);
	g_test_add_data_func("/replay/items/session/whole",
		GINT_TO_POINTER(SESSION_WHOLE), test_which_sessions_are_resumed);
	g_test_add_data_func("/replay/items/session/part",
		GINT_TO_POINTER(SESSION_PART), test_which_sessions_are_resumed);
	g_test_add_data_func("/replay/items/session/one-behind",
		GINT_TO_POINTER(SESSION_BEHIND), test_which_sessions_are_resumed);
	g_test_add_data_func("/replay/items/session/answer",
		GINT_TO_POINTER(SESSION_ANSWER), test_which_sessions_are_resumed);
	g_test_add_data_func("/replay/items/session/handed-on",
		GINT_TO_POINTER(SESSION_MOVED), test_which_sessions_are_resumed);

	return g_test_run();
}
