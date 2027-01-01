/*
 * test-context-bound.c - Fewer wakes, and sessions that do not grow forever
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two things that keep an agent from re-reading a huge context on every
 * small event:
 *
 *   - the notice digest (`mailbox.digest_seconds`): notices that want
 *     no answer are held and handed over as one turn per window, while
 *     a person's message, a question and anything urgent still go at
 *     once;
 *   - the fresh session (`session.fresh_on_task`): a new task drops the
 *     agent's session, and the first delivery of the new one opens with
 *     a short brief -- every open task with its latest progress, and the
 *     last thing said to the agent in each of its rooms -- instead of
 *     the whole history.
 */

#include <clawtilla.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"

/* CLAWT_CHANNEL_WAIT_SECONDS */
#include "mailbox/clawt-mailbox-private.h"

typedef struct {
	gchar              *dir;
	ClawtConfig        *config;
	ClawtAgentManager  *agents;
	ClawtRoomManager   *rooms;
	ClawtTaskManager   *tasks;
	ClawtMailboxRouter *router;
	GHashTable         *far_ends;   /* agent id -> GSocket */
	gint64              offset;     /* the router's clock, ahead of real */
	gint64              pinned;     /* if set, the clock's real part */
	guint               fresh_calls;
	gchar              *fresh_agent;
} Fixture;

static gint64
fixture_clock(gpointer user_data)
{
	Fixture *fixture = user_data;

	if (fixture->pinned != 0)
		return fixture->pinned + fixture->offset;

	return g_get_real_time() / G_USEC_PER_SEC + fixture->offset;
}

/*
 * Pin the clock's real part to when the oldest item in @mailbox was
 * made, so `offset` counts from it exactly.  An item is stamped with
 * real seconds, so with a clock that went on following real time a
 * check one second short of a window saw the window up whenever a
 * second turned over between the post and the check: under ASan it did,
 * in one gate run of twenty (VENTURE #426).
 */
static void
pin_clock_to_oldest(Fixture *fixture, ClawtMailbox *mailbox)
{
	g_autoptr(GPtrArray) items = clawt_mailbox_list(mailbox, NULL);
	guint i;

	g_assert_cmpuint(items->len, >, 0);
	fixture->pinned = G_MAXINT64;
	for (i = 0; i < items->len; i++)
		fixture->pinned = MIN(fixture->pinned,
		    clawt_mailbox_item_get_created_at(g_ptr_array_index(items, i)));
}

static void
on_fresh_session(ClawtMailboxRouter *router, const gchar *agent_id,
                 gpointer user_data)
{
	Fixture *fixture = user_data;

	fixture->fresh_calls++;
	g_free(fixture->fresh_agent);
	fixture->fresh_agent = g_strdup(agent_id);
}

static void
fixture_setup(Fixture *fixture, const gchar *yaml_tail)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-ctxb-XXXXXX", NULL);

	/* All three pinned, or a fixture scaffolds into the real fleet. */
	yaml = g_strdup_printf("daemon:\n"
	                       "  state_dir: \"%s\"\n"
	                       "  socket: \"%s/daemon.sock\"\n"
	                       "defaults:\n  workspace_root: \"%s/agents\"\n%s",
	                       fixture->dir, fixture->dir, fixture->dir,
	                       yaml_tail);

	fixture->config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	fixture->agents = clawt_agent_manager_new(fixture->config);
	clawt_agent_manager_load(fixture->agents, NULL);

	fixture->rooms = clawt_room_manager_new(NULL);
	fixture->tasks = clawt_task_manager_new();
	fixture->router = clawt_mailbox_router_new(fixture->agents,
	                                           fixture->rooms, NULL);
	clawt_mailbox_router_set_task_manager(fixture->router, fixture->tasks);
	clawt_mailbox_router_set_clock(fixture->router, fixture_clock, fixture);
	clawt_mailbox_router_set_fresh_session_func(fixture->router,
	                                            on_fresh_session, fixture);
	fixture->far_ends = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                          g_free, g_object_unref);
}

static void
fixture_teardown(Fixture *fixture)
{
	g_clear_pointer(&fixture->far_ends, g_hash_table_unref);
	g_clear_object(&fixture->router);
	g_clear_object(&fixture->tasks);
	g_clear_object(&fixture->rooms);
	g_clear_object(&fixture->agents);
	g_clear_object(&fixture->config);
	g_clear_pointer(&fixture->fresh_agent, g_free);

	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);

	g_clear_pointer(&fixture->dir, g_free);
}

/* A socketpair the drain really writes into, its far end kept per agent. */
static void
give_agent_a_link(Fixture *fixture, const gchar *agent_id)
{
	ClawtAgent *agent = clawt_agent_manager_get(fixture->agents, agent_id);
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	g_autoptr(GError) error = NULL;
	GSocket *far_end;
	int fds[2];

	g_assert_nonnull(agent);
	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);

	near_end = g_socket_new_from_fd(fds[0], &error);
	g_assert_no_error(error);
	far_end = g_socket_new_from_fd(fds[1], &error);
	g_assert_no_error(error);
	g_hash_table_replace(fixture->far_ends, g_strdup(agent_id), far_end);

	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);
}

/* Everything @agent_id has been handed since the last call, as one string. */
static gchar *
read_all(Fixture *fixture, const gchar *agent_id)
{
	GSocket *far_end = g_hash_table_lookup(fixture->far_ends, agent_id);
	g_autoptr(GString) out = g_string_new(NULL);
	gchar buffer[16384];

	g_assert_nonnull(far_end);
	g_socket_set_blocking(far_end, FALSE);

	for (;;) {
		gssize got = g_socket_receive(far_end, buffer, sizeof(buffer),
		                              NULL, NULL);

		if (got <= 0)
			break;
		g_string_append_len(out, buffer, got);
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * Ends @agent_id's turn, as its typing indicator falling would.  A
 * delivery sets the agent busy at once, and a fresh session is never
 * started under a running turn, so a test that hands a task over and
 * then expects the next new task to start one ends the turn between.
 * Every delivery that waits for its turn has it, and it is over.
 */
static void
end_turn(Fixture *fixture, const gchar *agent_id)
{
	ClawtAgent *agent = clawt_agent_manager_get(fixture->agents, agent_id);
	g_autofree gchar *chief = clawt_room_manager_direct_id("chief", agent_id);
	g_autofree gchar *user = clawt_room_manager_direct_id("user", agent_id);
	const gchar *rooms[] = { chief, user };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rooms); i++)
		while (clawt_agent_awaits_turn_in(agent, rooms[i])) {
			clawt_agent_note_typing(agent, rooms[i], TRUE);
			clawt_agent_note_typing(agent, rooms[i], FALSE);
		}
	clawt_agent_set_activity(agent, FALSE, NULL);
}

/* Busy, as just after a delivery: a turn is running. */
static gboolean
turn_running_for_test(ClawtAgent *agent)
{
	return clawt_agent_get_busy(agent) ||
	       clawt_agent_get_typing_rooms(agent) > 0;
}

/* A settle notice into @room for @agent_id, as send_settle_notice() does. */
static void
send_notice(Fixture *fixture, const gchar *room, const gchar *agent_id,
            const gchar *task_id, const gchar *body, ClawtPriority priority)
{
	g_autoptr(ClawtMessage) message =
		clawt_message_new(room, CLAWT_SYSTEM_SENDER, body);
	g_autoptr(GError) error = NULL;

	clawt_message_set_task_id(message, task_id);
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_only_for(message, agent_id);
	clawt_message_set_priority(message, priority);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);
}

/* A peer's `reply: none` message, as clawtilla_message_agent sends one. */
static void
send_one_way(Fixture *fixture, const gchar *from, const gchar *to,
             const gchar *body, ClawtPriority priority)
{
	g_autoptr(ClawtMessage) message = clawt_message_new(to, from, body);
	g_autoptr(GError) error = NULL;

	clawt_message_set_depth(message, 1);
	clawt_message_set_one_way(message, TRUE);
	clawt_message_set_priority(message, priority);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);
}

/* A delegation's brief, as the daemon hands a started task over. */
static void
send_task(Fixture *fixture, const gchar *from, const gchar *to,
          const gchar *task_id, const gchar *body)
{
	g_autoptr(ClawtMessage) message = clawt_message_new(to, from, body);
	g_autoptr(GError) error = NULL;

	clawt_message_set_depth(message, 1);
	clawt_message_set_task_id(message, task_id);
	g_assert_cmpint(clawt_mailbox_router_send(fixture->router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);
}

static gchar *
start_task(Fixture *fixture, const gchar *origin, const gchar *assignee,
           const gchar *prompt)
{
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(fixture->tasks, origin,
	                                            assignee, prompt, NULL,
	                                            &error);

	g_assert_no_error(error);
	g_assert_nonnull(task);
	clawt_task_manager_start(fixture->tasks, clawt_task_get_id(task));
	return g_strdup(clawt_task_get_id(task));
}

#define DIGEST_FLEET \
	"orchestration:\n  mailbox:\n    digest_seconds: 600\n" \
	"agents:\n" \
	"  - id: lead\n    session:\n      routing_mode: agent\n" \
	"  - id: dev\n"

/* ── The notice digest ───────────────────────────────────────────── */

/*
 * Three notices in one window -- two task notices from clawtilla and a
 * peer's `reply: none` -- in two different rooms are one turn, handed
 * over when the oldest has waited the window and not a second before.
 */
static void
test_notices_in_one_window_are_one_turn(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *lead;
	ClawtMailbox *mailbox;
	const gchar *user_room;
	g_autofree gchar *dev_room = NULL;
	g_autofree gchar *delivered = NULL;

	fixture_setup(&fixture, DIGEST_FLEET);
	lead = clawt_agent_manager_get(fixture.agents, "lead");
	mailbox = clawt_agent_get_mailbox(lead);
	give_agent_a_link(&fixture, "lead");
	user_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));
	dev_room = clawt_room_manager_direct_id("dev", "lead");

	send_notice(&fixture, user_room, "lead", "t-1",
	            "[clawtilla] Task t-1 is finished.", CLAWT_PRIORITY_NORMAL);
	send_notice(&fixture, user_room, "lead", "t-2",
	            "[clawtilla] Task t-2 is finished.", CLAWT_PRIORITY_NORMAL);
	send_one_way(&fixture, "dev", "lead", "gate green on abc123",
	             CLAWT_PRIORITY_NORMAL);

	delivered = read_all(&fixture, "lead");
	g_assert_cmpstr(delivered, ==, "");
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 3);

	/* One second short of the window: still held, by a drain or a sweep. */
	pin_clock_to_oldest(&fixture, mailbox);
	fixture.offset = 599;
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "lead"),
	                 ==, 0);
	clawt_mailbox_router_sweep(fixture.router);
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_cmpstr(delivered, ==, "");

	/* The window is up: the once-a-minute sweep hands all three over. */
	fixture.offset = 600;
	clawt_mailbox_router_sweep(fixture.router);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);

	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_cmpuint(clawt_test_count_substrings(delivered,
		"notices for you, held"), ==, 1);
	g_assert_nonnull(strstr(delivered, "Task t-1 is finished"));
	g_assert_nonnull(strstr(delivered, "Task t-2 is finished"));
	g_assert_nonnull(strstr(delivered, "gate green on abc123"));
	g_assert_nonnull(strstr(delivered, dev_room));

	/* Exactly one frame on the socket -- one turn -- answering nobody. */
	g_assert_cmpuint(clawt_test_count_substrings(delivered, "\"body\""),
	                 ==, 1);
	g_assert_nonnull(strstr(delivered, "None of these asks for an answer"));

	fixture_teardown(&fixture);
}

/*
 * The operator's answer to a decision raised on a task that has since
 * finished reaches the asker (VENTURE #493): queued again without the
 * task and with a line saying it ended, rather than dead-lettered as
 * "the task has ended".  A peer's follow-up on the same finished task,
 * and the operator's own brief for a cancelled one, are still dropped.
 */
static void
test_an_operator_answer_outlives_its_task(void)
{
	Fixture fixture = { 0 };
	ClawtMailbox *mailbox;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) dead = NULL;
	g_autofree gchar *done_id = NULL;
	g_autofree gchar *cancelled_id = NULL;
	g_autofree gchar *contract = NULL;
	g_autofree gchar *brief = NULL;
	g_autofree gchar *delivered = NULL;
	ClawtTask *cancelled;

	fixture_setup(&fixture, DIGEST_FLEET);
	mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(fixture.agents,
	                                                          "dev"));

	done_id = start_task(&fixture, "lead", "dev", "research the store");
	g_assert_true(clawt_task_manager_complete(fixture.tasks, done_id,
	                                          "three options"));

	/* dev has no link yet: everything waits in its mailbox */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		"dev", "[clawtilla] Your decision was answered.\n\nThe answer "
		"is: Yes: option 3", done_id, 0, &error), >=, 0);
	g_assert_no_error(error);
	send_task(&fixture, "lead", "dev", done_id, "and check the license too");

	/* the operator's own brief for a task cancelled before it started */
	cancelled = clawt_task_manager_create(fixture.tasks, "user", "dev",
	                                      "port it", NULL, &error);
	g_assert_no_error(error);
	cancelled_id = g_strdup(clawt_task_get_id(cancelled));
	contract = clawt_task_assignment_guidance_for(cancelled);
	brief = g_strconcat("port it", contract, NULL);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		"dev", brief, cancelled_id, 0, &error), >=, 0);
	g_assert_no_error(error);
	g_assert_true(clawt_task_manager_cancel(fixture.tasks, cancelled_id,
	                                        "not now", "user"));

	give_agent_a_link(&fixture, "dev");
	clawt_mailbox_router_drain(fixture.router, "dev");
	delivered = read_all(&fixture, "dev");

	g_assert_nonnull(strstr(delivered, "Yes: option 3"));
	g_assert_nonnull(strstr(delivered, "has already ended (completed)"));
	g_assert_null(strstr(delivered, "check the license"));
	g_assert_null(strstr(delivered, "port it"));

	dead = clawt_mailbox_dead_letters(mailbox);
	g_assert_cmpuint(dead->len, ==, 3);

	fixture_teardown(&fixture);
}

/*
 * A stuck notice the digest holds, sent as clawt_daemon_send_stuck_notice()
 * sends one: one-way, normal priority, carrying the task's stall mark.
 */
static void
send_stuck_notice(Fixture *fixture, const gchar *room, const gchar *agent_id,
                  ClawtTask *task)
{
	g_autoptr(ClawtMessage) message = clawt_message_new(room,
		CLAWT_SYSTEM_SENDER, "[clawtilla] Task is stuck: its child "
		"settled and lead has not taken a turn since.");
	g_autoptr(GError) error = NULL;

	clawt_message_set_task_id(message, clawt_task_get_id(task));
	clawt_message_set_invites_reply(message, FALSE);
	clawt_message_set_one_way(message, TRUE);
	clawt_message_set_only_for(message, agent_id);
	clawt_message_set_stuck_since(message, clawt_task_get_stuck_since(task));
	g_assert_cmpint(clawt_mailbox_router_send(fixture->router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);
}

/*
 * A stuck notice the digest held is checked again when the window ends
 * (VENTURE #490): the task completed meanwhile -- its high-priority
 * completion notice went past the digest at once -- so the sweep drops
 * the stale "is stuck" rather than handing it over after the news that
 * it finished.  With @complete FALSE the task is still stuck and the
 * notice is delivered when the window is up, as before.
 */
static void
held_stuck_notice(gboolean complete)
{
	Fixture fixture = { 0 };
	ClawtAgent *lead;
	ClawtMailbox *mailbox;
	ClawtTask *task;
	const gchar *user_room;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *delivered = NULL;

	fixture_setup(&fixture, DIGEST_FLEET);
	lead = clawt_agent_manager_get(fixture.agents, "lead");
	mailbox = clawt_agent_get_mailbox(lead);
	give_agent_a_link(&fixture, "lead");
	user_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));

	task_id = start_task(&fixture, "user", "lead", "the parent");
	task = clawt_task_manager_get(fixture.tasks, task_id);
	clawt_task_set_stuck_since(task, 1700000000);
	send_stuck_notice(&fixture, user_room, "lead", task);

	delivered = read_all(&fixture, "lead");
	g_assert_cmpstr(delivered, ==, "");
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	if (complete) {
		g_assert_true(clawt_task_manager_complete(fixture.tasks, task_id,
		                                          "done"));
		send_notice(&fixture, user_room, "lead", task_id,
		            "[clawtilla] Task the parent is finished.",
		            CLAWT_PRIORITY_HIGH);
		g_clear_pointer(&delivered, g_free);
		delivered = read_all(&fixture, "lead");
		g_assert_nonnull(strstr(delivered, "is finished"));
		g_assert_null(strstr(delivered, "is stuck"));
		end_turn(&fixture, "lead");
	}

	pin_clock_to_oldest(&fixture, mailbox);
	fixture.offset = 600;
	clawt_mailbox_router_sweep(fixture.router);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);

	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");

	if (complete)
		g_assert_null(strstr(delivered, "is stuck"));
	else
		g_assert_nonnull(strstr(delivered, "is stuck"));

	fixture_teardown(&fixture);
}

static void
test_a_held_stuck_notice_is_dropped_once_its_task_completed(void)
{
	held_stuck_notice(TRUE);
}

static void
test_a_held_stuck_notice_still_stuck_is_delivered(void)
{
	held_stuck_notice(FALSE);
}

/*
 * An urgent notice is its own turn at once, past the ones being held;
 * a person's message is never held at all.  Neither takes the held
 * notices with it, and those still go when their window is up.
 */
static void
test_urgent_and_people_are_not_held(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *lead;
	ClawtMailbox *mailbox;
	const gchar *user_room;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *delivered = NULL;

	fixture_setup(&fixture, DIGEST_FLEET);
	lead = clawt_agent_manager_get(fixture.agents, "lead");
	mailbox = clawt_agent_get_mailbox(lead);
	give_agent_a_link(&fixture, "lead");
	user_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));

	send_notice(&fixture, user_room, "lead", "t-1",
	            "[clawtilla] Task t-1 is finished.", CLAWT_PRIORITY_NORMAL);
	send_one_way(&fixture, "dev", "lead", "fyi: rebased",
	             CLAWT_PRIORITY_LOW);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 2);

	send_one_way(&fixture, "dev", "lead", "prod is down",
	             CLAWT_PRIORITY_URGENT);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "prod is down"));
	g_assert_null(strstr(delivered, "fyi: rebased"));
	g_assert_null(strstr(delivered, "Task t-1"));
	g_assert_cmpuint(clawt_test_count_substrings(delivered,
		"notices for you, held"), ==, 0);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 2);

	/*
	 * The urgent one's turn ends first: an agent-mode agent is handed
	 * nothing while a turn runs (VENTURE #216), and what is under test
	 * here is the digest, which never holds a person's message.
	 */
	clawt_agent_set_activity(lead, FALSE, NULL);

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "what is the status?", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "what is the status?"));
	g_assert_null(strstr(delivered, "Task t-1"));
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 2);

	/* And that turn ends before the window does. */
	clawt_agent_set_activity(lead, FALSE, NULL);

	fixture.offset = 600;
	clawt_mailbox_router_sweep(fixture.router);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "fyi: rebased"));
	g_assert_nonnull(strstr(delivered, "Task t-1"));

	fixture_teardown(&fixture);
}

/*
 * A fired wait is clawtilla's own one-way notice, but the agent asked to
 * be woken by it, so the daemon sends it high (daemon-wait.c) and the
 * digest hands it over at once and alone, past the notices it holds.
 */
static void
test_a_wait_notice_is_not_held(void)
{
	Fixture fixture = { 0 };
	ClawtMailbox *mailbox;
	const gchar *user_room;
	g_autofree gchar *delivered = NULL;

	fixture_setup(&fixture, DIGEST_FLEET);
	mailbox = clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture.agents, "lead"));
	give_agent_a_link(&fixture, "lead");
	user_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));

	send_notice(&fixture, user_room, "lead", "t-1",
	            "[clawtilla] Task t-1 is finished.", CLAWT_PRIORITY_NORMAL);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	send_notice(&fixture, user_room, "lead", NULL,
	            "[clawtilla] The wait you set is over: the gate is done",
	            CLAWT_PRIORITY_HIGH);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "The wait you set is over"));
	g_assert_null(strstr(delivered, "Task t-1"));
	g_assert_cmpuint(clawt_test_count_substrings(delivered,
		"notices for you, held"), ==, 0);
	g_assert_cmpuint(clawt_test_count_substrings(delivered, "\"body\""),
	                 ==, 1);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	fixture_teardown(&fixture);
}

/* With the window at 0, a notice goes the moment it arrives. */
static void
test_digest_zero_holds_nothing(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *delivered = NULL;

	fixture_setup(&fixture, "agents:\n  - id: lead\n  - id: dev\n");
	give_agent_a_link(&fixture, "lead");

	send_one_way(&fixture, "dev", "lead", "deployed", CLAWT_PRIORITY_NORMAL);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "deployed"));

	fixture_teardown(&fixture);
}

/* ── The fresh session ───────────────────────────────────────────── */

#define FRESH_FLEET \
	"agents:\n" \
	"  - id: lead\n    session:\n      routing_mode: agent\n" \
	"      fresh_on_task: true\n" \
	"  - id: chief\n  - id: dev\n"

/*
 * A new task for an agent with `session.fresh_on_task` asks the daemon
 * for a fresh session before anything is delivered, and the first
 * delivery after it opens with the brief -- the task itself, and the
 * last thing said in each room -- and not with what was said before.
 */
static void
test_a_new_task_starts_a_fresh_session(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *lead;
	const gchar *user_room;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *delivered = NULL;
	g_autofree gchar *task = NULL;

	fixture_setup(&fixture, FRESH_FLEET);
	lead = clawt_agent_manager_get(fixture.agents, "lead");
	give_agent_a_link(&fixture, "lead");
	user_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));

	/* An old conversation: delivered as usual, no fresh session for it. */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "an old long discussion", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	/* Its turn ends before the next: agent mode holds while one runs. */
	clawt_agent_set_activity(lead, FALSE, NULL);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "ship the release by friday", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "ship the release"));
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);

	/*
	 * The new task while the old one's turn is still running -- busy,
	 * with no room typing yet, as just after a delivery.  Dropping the
	 * session now would stop the agent in the middle of that turn, so
	 * the task waits and no fresh session is asked for.
	 */
	clawt_agent_set_activity(lead, TRUE, NULL);
	task = start_task(&fixture, "chief", "lead", "build the widget");
	send_task(&fixture, "chief", "lead", task, "please build the widget");
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(lead)),
	                 ==, 1);

	/* The turn ends: held, and the daemon asked for a fresh session. */
	end_turn(&fixture, "lead");
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "lead"),
	                 ==, 0);
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	g_assert_cmpstr(fixture.fresh_agent, ==, "lead");
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_cmpstr(delivered, ==, "");
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(lead)),
	                 ==, 1);

	/* A drain while the reset runs hands nothing to the old session. */
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "lead"),
	                 ==, 0);

	/* Restarted: a new link, and the first delivery opens with the brief. */
	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "This is a fresh session"));
	g_assert_nonnull(strstr(delivered, task));
	g_assert_nonnull(strstr(delivered, "ship the release by friday"));
	g_assert_nonnull(strstr(delivered, "please build the widget"));
	g_assert_null(strstr(delivered, "an old long discussion"));
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	/* Said once: the next delivery has no brief. */
	end_turn(&fixture, "lead");
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "thanks", NULL, 0, &error), ==, 1);
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "thanks"));
	g_assert_null(strstr(delivered, "This is a fresh session"));

	/* A second item on the same task is not a new task. */
	send_task(&fixture, "chief", "lead", task, "also paint it blue");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	fixture_teardown(&fixture);
}

/*
 * Not more often than `session.fresh_min_seconds`: a second new task
 * inside it goes to the session the first one started.
 */
static void
test_fresh_sessions_are_rate_limited(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *third = NULL;
	g_autofree gchar *delivered = NULL;

	fixture_setup(&fixture, FRESH_FLEET
		"orchestration:\n  mailbox:\n    digest_seconds: 0\n");
	give_agent_a_link(&fixture, "lead");

	first = start_task(&fixture, "chief", "lead", "one");
	send_task(&fixture, "chief", "lead", first, "task one");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	/* Task one's turn ends (agent mode holds while one runs, #216). */
	end_turn(&fixture, "lead");

	fixture.offset = 60;
	second = start_task(&fixture, "chief", "lead", "two");
	send_task(&fixture, "chief", "lead", second, "task two");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "task two"));

	/*
	 * Task two's turn ends first: a fresh session is never started
	 * under a running turn (busy just after a delivery counts).
	 */
	end_turn(&fixture, "lead");

	fixture.offset = 601;
	third = start_task(&fixture, "chief", "lead", "three");
	send_task(&fixture, "chief", "lead", third, "task three");
	g_assert_cmpuint(fixture.fresh_calls, ==, 2);

	fixture_teardown(&fixture);
}

/* The routine runs a test fleet has: the ids in a GHashTable. */
static gboolean
is_routine_run(ClawtMailboxRouter *router, const gchar *task_id,
               gpointer user_data)
{
	(void)router;

	return g_hash_table_contains(user_data, task_id);
}

/*
 * A routine or trigger run is a task for its agent, but not a reason to
 * drop the agent's session: it is delivered to the session there is,
 * with no brief.  A task a person asked for still gets one.
 */
static void
test_a_routine_run_is_no_fresh_session(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GHashTable) runs = g_hash_table_new_full(g_str_hash,
		g_str_equal, g_free, NULL);
	g_autofree gchar *run = NULL;
	g_autofree gchar *asked = NULL;
	g_autofree gchar *delivered = NULL;

	fixture_setup(&fixture, FRESH_FLEET);
	clawt_mailbox_router_set_scheduled_task_func(fixture.router,
	                                             is_routine_run, runs);
	give_agent_a_link(&fixture, "lead");

	run = start_task(&fixture, "routine", "lead", "the morning sweep");
	g_hash_table_add(runs, g_strdup(run));
	send_task(&fixture, "routine", "lead", run, "run the morning sweep");
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "run the morning sweep"));
	g_assert_null(strstr(delivered, "This is a fresh session"));
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture.agents, "lead"))), ==, 0);
	end_turn(&fixture, "lead");

	asked = start_task(&fixture, "chief", "lead", "build it");
	send_task(&fixture, "chief", "lead", asked, "please build it");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	fixture_teardown(&fixture);
}

/*
 * The router remembers which tasks it has handed an agent, so a second
 * message about one is not a new task.  It forgets a task once it is
 * finished -- the set is the agent's open tasks, not every task it ever
 * had -- and a finished task is still not new.
 */
static void
test_finished_tasks_are_forgotten(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	fixture_setup(&fixture, FRESH_FLEET);
	give_agent_a_link(&fixture, "lead");

	first = start_task(&fixture, "chief", "lead", "one");
	send_task(&fixture, "chief", "lead", first, "task one");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	g_assert_cmpuint(clawt_mailbox_router_get_seen_task_count(
		fixture.router, "lead"), ==, 1);

	g_assert_true(clawt_task_manager_complete(fixture.tasks, first, "done"));
	end_turn(&fixture, "lead");

	fixture.offset = 601;
	second = start_task(&fixture, "chief", "lead", "two");
	send_task(&fixture, "chief", "lead", second, "task two");
	g_assert_cmpuint(fixture.fresh_calls, ==, 2);
	g_assert_cmpuint(clawt_mailbox_router_get_seen_task_count(
		fixture.router, "lead"), ==, 1);
	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");

	/* A late word about the finished one: no fresh session for it. */
	fixture.offset = 1300;
	send_task(&fixture, "chief", "lead", first, "thanks for task one");
	g_assert_cmpuint(fixture.fresh_calls, ==, 2);

	fixture_teardown(&fixture);
}

/* Without the option a new task is delivered to the session there is. */
static void
test_no_fresh_session_unless_asked(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *task = NULL;
	g_autofree gchar *delivered = NULL;

	fixture_setup(&fixture, "agents:\n  - id: dev\n  - id: chief\n");
	give_agent_a_link(&fixture, "dev");

	task = start_task(&fixture, "chief", "dev", "fix it");
	send_task(&fixture, "chief", "dev", task, "please fix it");
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);
	delivered = read_all(&fixture, "dev");
	g_assert_nonnull(strstr(delivered, "please fix it"));
	g_assert_null(strstr(delivered, "This is a fresh session"));

	fixture_teardown(&fixture);
}

/* ── The brief: the one thing a fresh session has ────────────────── */

/*
 * The brief is all a fresh session knows, so it must hold every open
 * task -- assigned or delegated -- with its latest progress, and the
 * last instruction in every room, and leave out what is finished.
 */
static void
test_the_brief_holds_every_open_task_and_last_instruction(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *brief = NULL;
	g_autofree gchar *done = NULL;
	ClawtRoom *standup;
	const gchar *user_room;
	guint i;
	gchar *ids[6] = { NULL };

	fixture_setup(&fixture, FRESH_FLEET);
	user_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));
	standup = clawt_room_manager_create(fixture.rooms, "standup", NULL,
	                                    &error);
	g_assert_no_error(error);
	clawt_room_add_member(standup, "lead");
	clawt_room_add_member(standup, "chief");
	clawt_room_add_member(standup, "dev");

	/* Rooms: each has an older line and a last instruction. */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "old user line", NULL, 0, &error), >=, 0);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "LAST-USER: cut the release", NULL, 0, &error), >=, 0);
	send_one_way(&fixture, "chief", "lead", "old chief line",
	             CLAWT_PRIORITY_NORMAL);
	send_one_way(&fixture, "chief", "lead", "LAST-CHIEF: own the gate",
	             CLAWT_PRIORITY_NORMAL);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "dev",
		"standup", "old standup line", NULL, 0, &error), >=, 0);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "dev",
		"standup", "LAST-STANDUP: @lead review my branch", NULL, 0,
		&error), >=, 0);

	/*
	 * After the last instruction, the agent's own answer and a machine
	 * notice: neither is an instruction, and neither may push it out.
	 */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "lead",
		user_room, "OWN-REPLY: on it", NULL, 0, &error), >=, 0);
	send_notice(&fixture, user_room, "lead", NULL, "SYSTEM-AFTER: a wait fired",
	            CLAWT_PRIORITY_NORMAL);

	/* Tasks: six open in both directions, one finished. */
	for (i = 0; i < G_N_ELEMENTS(ids); i++) {
		g_autofree gchar *prompt = g_strdup_printf("job %u", i);
		g_autofree gchar *note = g_strdup_printf("PROGRESS-%u", i);

		ids[i] = i % 2 == 0
			? start_task(&fixture, "chief", "lead", prompt)
			: start_task(&fixture, "lead", "dev", prompt);
		clawt_task_manager_note_progress(fixture.tasks, ids[i], note);
	}
	done = start_task(&fixture, "chief", "lead", "finished job");
	clawt_task_manager_complete(fixture.tasks, done, "all done");

	brief = clawt_session_brief_compose(fixture.tasks, fixture.rooms,
	                                    "lead");
	g_assert_nonnull(brief);

	for (i = 0; i < G_N_ELEMENTS(ids); i++) {
		g_autofree gchar *note = g_strdup_printf("PROGRESS-%u", i);

		g_assert_nonnull(strstr(brief, ids[i]));
		g_assert_nonnull(strstr(brief, note));
	}
	g_assert_null(strstr(brief, done));

	g_assert_nonnull(strstr(brief, "LAST-USER: cut the release"));
	g_assert_nonnull(strstr(brief, "LAST-CHIEF: own the gate"));
	g_assert_nonnull(strstr(brief, "LAST-STANDUP: @lead review my branch"));
	g_assert_null(strstr(brief, "old user line"));
	g_assert_null(strstr(brief, "old chief line"));
	g_assert_null(strstr(brief, "old standup line"));
	g_assert_null(strstr(brief, "OWN-REPLY"));
	g_assert_null(strstr(brief, "SYSTEM-AFTER"));

	/* Which side of each task the agent is on. */
	g_assert_nonnull(strstr(brief, "assigned to you by 'chief'"));
	g_assert_nonnull(strstr(brief, "you delegated to 'dev'"));

	for (i = 0; i < G_N_ELEMENTS(ids); i++)
		g_free(ids[i]);
	fixture_teardown(&fixture);
}

/* ── Clearing a session, keeping the ledger ──────────────────────── */

/*
 * What the daemon runs between stopping the agent and starting it: every
 * session row goes, and sessions.yaml with them -- so libreclaw restores
 * no conversation from either place -- but the database stays, because
 * it is also the usage ledger.
 */
static void
test_clearing_sessions_keeps_the_database(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-ctxb-XXXXXX", NULL);
	g_autofree gchar *sessions = g_build_filename(dir, "sessions", NULL);
	g_autofree gchar *yaml = g_build_filename(sessions, "sessions.yaml", NULL);
	g_autofree gchar *db_path = clawt_usage_database_path(dir);
	g_autoptr(GError) error = NULL;
	guint cleared;

	g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);
	g_assert_true(g_file_set_contents(yaml, "sessions: []\n", -1, NULL));

	{
		g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());

		g_assert_true(lc_database_open(db, db_path, &error));
		g_assert_no_error(error);
		g_assert_true(lc_database_save_session(db, "clawtilla:agent",
			"cli-1", "user", "clawtilla", "dm:lead:user", "hi", 1,
			&error));
		g_assert_true(lc_database_save_session(db, "clawtilla:other",
			"cli-2", "chief", "clawtilla", "dm:chief:lead", "yo", 2,
			&error));
		g_assert_no_error(error);
		lc_database_close(db);
	}

	cleared = clawt_session_clear(dir, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(cleared, ==, 2);
	g_assert_false(g_file_test(yaml, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(db_path, G_FILE_TEST_EXISTS));

	{
		g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
		g_autoptr(GPtrArray) rows = NULL;

		g_assert_true(lc_database_open(db, db_path, &error));
		rows = lc_database_load_sessions(db, NULL);
		g_assert_cmpuint(rows != NULL ? rows->len : 0, ==, 0);
		lc_database_close(db);
	}

	/* Nothing there is nothing to clear, and not an error. */
	g_assert_cmpuint(clawt_session_clear(dir, &error), ==, 0);
	g_assert_no_error(error);

	clawt_test_remove_tree(dir);
}

/* ── A session's age (session.max_age_minutes, VENTURE #225) ──────── */

#define AGE_FLEET \
	"agents:\n" \
	"  - id: lead\n    session:\n      routing_mode: agent\n" \
	"      max_age_minutes: 1\n"

/* The router's start time for @agent_id is between @low and @high. */
static void
assert_started_between(ClawtMailboxRouter *router, const gchar *agent_id,
                       gint64 low, gint64 high)
{
	gint64 started = clawt_mailbox_router_get_session_started(router,
	                                                          agent_id);

	g_assert_cmpint(started, >=, low);
	g_assert_cmpint(started, <=, high);
}

/* What the router published of @kind since @cursor, counted. */
static guint
events_of(ClawtEventBus *bus, guint64 cursor, const gchar *kind,
          gchar **detail_out, const gchar *detail_key)
{
	g_autoptr(GPtrArray) events = clawt_event_bus_replay(bus, cursor, NULL);
	guint count = 0;
	guint i;

	for (i = 0; events != NULL && i < events->len; i++) {
		ClawtEvent *event = g_ptr_array_index(events, i);

		if (g_strcmp0(clawt_event_get_kind(event), kind) != 0)
			continue;
		count++;
		if (detail_out != NULL && detail_key != NULL) {
			g_free(*detail_out);
			*detail_out = g_strdup(clawt_event_get_detail(event,
			                                              detail_key));
		}
	}

	return count;
}

/*
 * With max_age_minutes 1 and the router's clock moved past it: a session
 * whose turn is still running is left alone and the item for it waits;
 * the turn's end drops the session before the next delivery, which
 * waits for the new one and opens with the brief.  The reset is logged
 * and published as session.aged_out, and the age starts again.
 */
static void
test_an_old_session_is_reset_at_the_turn_boundary(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtEventBus) bus = clawt_event_bus_new(64);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *delivered = NULL;
	g_autofree gchar *minutes = NULL;
	ClawtAgent *lead;
	const gchar *user_room;
	gint64 first;

	fixture_setup(&fixture, AGE_FLEET);
	clawt_mailbox_router_set_event_bus(fixture.router, bus);
	lead = clawt_agent_manager_get(fixture.agents, "lead");
	give_agent_a_link(&fixture, "lead");
	user_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));

	/* The session's first turn: its age counts from this delivery. */
	g_assert_cmpint(clawt_mailbox_router_get_session_started(
		fixture.router, "lead"), ==, 0);
	first = fixture_clock(&fixture);
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "the first thing", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	assert_started_between(fixture.router, "lead", first,
	                       fixture_clock(&fixture));
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "the first thing"));

	/*
	 * A minute and more later, with that turn still running: nothing is
	 * touched and the new item waits -- it must not reach the old
	 * session either.
	 */
	fixture.offset = 61;
	g_assert_true(turn_running_for_test(lead));
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "while it works", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_cmpstr(delivered, ==, "");
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(lead)),
	                 ==, 1);

	/* The turn ends: dropped before the next delivery, which waits. */
	end_turn(&fixture, "lead");
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "lead"),
	                 ==, 0);
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	g_assert_cmpuint(events_of(bus, 0, "session.aged_out", &minutes,
	                           "age_minutes"), ==, 1);
	g_assert_cmpstr(minutes, ==, "1");
	g_assert_cmpint(clawt_mailbox_router_get_session_started(
		fixture.router, "lead"), ==, 0);
	g_assert_cmpuint(clawt_mailbox_router_get_session_generation(
		fixture.router, "lead"), ==, 1);

	/* Half-reset: a drain hands nothing over. */
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "lead"),
	                 ==, 0);
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_cmpstr(delivered, ==, "");

	/* The new session: its first delivery opens with the brief. */
	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "This is a fresh session"));
	g_assert_nonnull(strstr(delivered, "while it works"));
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	/* ...and the age starts again from it. */
	assert_started_between(fixture.router, "lead", first + 61,
	                       fixture_clock(&fixture));

	fixture_teardown(&fixture);
}

/* 0 never drops a session for its age, however old. */
static void
test_max_age_zero_never_resets(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *delivered = NULL;
	const gchar *room;
	guint i;

	fixture_setup(&fixture,
		"agents:\n  - id: dev\n    session:\n      max_age_minutes: 0\n");
	give_agent_a_link(&fixture, "dev");
	room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "dev", "user"));

	for (i = 0; i < 4; i++) {
		g_autofree gchar *body = g_strdup_printf("message %u", i);

		/* A year apart. */
		fixture.offset = (gint64)i * 365 * 24 * 3600;
		g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router,
			"user", room, body, NULL, 0, &error), ==, 1);
		g_assert_no_error(error);
		end_turn(&fixture, "dev");
	}

	delivered = read_all(&fixture, "dev");
	g_assert_nonnull(strstr(delivered, "message 3"));
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);

	fixture_teardown(&fixture);
}

/*
 * A new task's fresh session restarts the age: 100 s after the session
 * that preceded it began, but 50 s into the new one, a 1-minute limit
 * does not drop it.
 */
static void
test_a_fresh_task_session_restarts_the_age(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *task = NULL;
	g_autofree gchar *delivered = NULL;
	const gchar *room;

	fixture_setup(&fixture, AGE_FLEET
		"      fresh_on_task: true\n      fresh_min_seconds: 0\n");
	give_agent_a_link(&fixture, "lead");
	room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		room, "good morning", NULL, 0, &error), ==, 1);
	end_turn(&fixture, "lead");

	/* 50 s in, a new task: fresh_on_task drops the session. */
	fixture.offset = 50;
	task = start_task(&fixture, "chief", "lead", "the widget");
	send_task(&fixture, "chief", "lead", task, "build the widget");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	g_assert_cmpint(clawt_mailbox_router_get_session_started(
		fixture.router, "lead"), ==, 0);
	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	g_assert_cmpint(clawt_mailbox_router_get_session_started(
		fixture.router, "lead"), >=, fixture_clock(&fixture) - 1);
	end_turn(&fixture, "lead");

	/* 100 s after the first session began, 50 s into this one. */
	fixture.offset = 100;
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		room, "how is it going", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "how is it going"));
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	fixture_teardown(&fixture);
}

/*
 * Both reasons at one boundary -- a new task reaching a session past its
 * age -- are one fresh session, and the task is not taken as new again
 * by the session it started.  Then, inside session.fresh_min_seconds,
 * an old session is left alone; past it, it is dropped.
 */
static void
test_both_reasons_are_one_reset(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *task = NULL;
	g_autofree gchar *delivered = NULL;
	const gchar *room;

	fixture_setup(&fixture, AGE_FLEET
		"      fresh_on_task: true\n      fresh_min_seconds: 600\n");
	give_agent_a_link(&fixture, "lead");
	room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		room, "good morning", NULL, 0, &error), ==, 1);
	end_turn(&fixture, "lead");

	/* Old, and a new task arrives: one fresh session. */
	fixture.offset = 61;
	task = start_task(&fixture, "chief", "lead", "the widget");
	send_task(&fixture, "chief", "lead", task, "build the widget");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "lead"),
	                 ==, 0);
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "build the widget"));
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	g_assert_cmpuint(clawt_mailbox_router_get_session_generation(
		fixture.router, "lead"), ==, 1);
	end_turn(&fixture, "lead");

	/* 2 min into the new session, but inside fresh_min_seconds: kept. */
	fixture.offset = 61 + 120;
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		room, "still there?", NULL, 0, &error), ==, 1);
	g_clear_pointer(&delivered, g_free);
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "still there?"));
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	end_turn(&fixture, "lead");

	/* Past it: dropped. */
	fixture.offset = 61 + 601;
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		room, "and now?", NULL, 0, &error), ==, 1);
	g_assert_cmpuint(fixture.fresh_calls, ==, 2);

	fixture_teardown(&fixture);
}

/*
 * A start time read back from the disk: the older wins, and one read
 * for a session a fresh one has since replaced is not taken.
 */
static void
test_a_restored_start_time(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture, AGE_FLEET);

	g_assert_false(clawt_mailbox_router_restore_session_started(
		fixture.router, "lead", 0, 0));
	g_assert_true(clawt_mailbox_router_restore_session_started(
		fixture.router, "lead", 5000, 0));
	g_assert_cmpint(clawt_mailbox_router_get_session_started(
		fixture.router, "lead"), ==, 5000);

	/* Newer than what the router has: kept as it is. */
	g_assert_false(clawt_mailbox_router_restore_session_started(
		fixture.router, "lead", 6000, 0));
	g_assert_true(clawt_mailbox_router_restore_session_started(
		fixture.router, "lead", 4000, 0));
	g_assert_cmpint(clawt_mailbox_router_get_session_started(
		fixture.router, "lead"), ==, 4000);

	/* Another generation's is not this session's. */
	g_assert_false(clawt_mailbox_router_restore_session_started(
		fixture.router, "lead", 1000, 7));
	g_assert_cmpint(clawt_mailbox_router_get_session_started(
		fixture.router, "lead"), ==, 4000);

	fixture_teardown(&fixture);
}

/*
 * Room mode, where a busy agent is still handed another room's item: an
 * old session is not dropped under the running turn, and the item waits
 * -- it must not reach the old session -- until the turn's end.
 */
static void
test_an_old_session_waits_out_a_turn_in_room_mode(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *delivered = NULL;
	ClawtAgent *dev;
	const gchar *user_room;
	const gchar *peer_room;

	fixture_setup(&fixture,
		"agents:\n  - id: dev\n    session:\n      routing_mode: room\n"
		"      max_age_minutes: 1\n");
	dev = clawt_agent_manager_get(fixture.agents, "dev");
	give_agent_a_link(&fixture, "dev");
	user_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "dev", "user"));
	peer_room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "dev", "chief"));

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		user_room, "start on it", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	g_free(read_all(&fixture, "dev"));

	/* Old, mid-turn, and another room speaks: held, nothing dropped. */
	fixture.offset = 61;
	g_assert_true(turn_running_for_test(dev));
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "chief",
		peer_room, "a side question", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);
	delivered = read_all(&fixture, "dev");
	g_assert_null(strstr(delivered, "a side question"));
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(dev)),
	                 ==, 1);

	/* The turn ends: dropped, and the item waits for the new session. */
	end_turn(&fixture, "dev");
	g_assert_cmpuint(clawt_mailbox_router_drain(fixture.router, "dev"),
	                 ==, 0);
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	fixture_teardown(&fixture);
}

/*
 * Both reasons at one boundary with no minimum gap
 * (fresh_min_seconds: 0): still one reset.  The task the old session's
 * reset was for is remembered as seen, so the new session it starts is
 * not dropped for it again.
 */
static void
test_both_reasons_are_one_reset_without_a_gap(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *task = NULL;
	g_autofree gchar *delivered = NULL;
	const gchar *room;

	fixture_setup(&fixture, AGE_FLEET
		"      fresh_on_task: true\n      fresh_min_seconds: 0\n");
	give_agent_a_link(&fixture, "lead");
	room = clawt_room_get_id(
		clawt_room_manager_get_direct(fixture.rooms, "lead", "user"));

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "user",
		room, "good morning", NULL, 0, &error), ==, 1);
	end_turn(&fixture, "lead");

	fixture.offset = 61;
	task = start_task(&fixture, "chief", "lead", "the widget");
	send_task(&fixture, "chief", "lead", task, "build the widget");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "build the widget"));
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	fixture_teardown(&fixture);
}

/* ── A turn on a channel the daemon does not carry ───────────────── */

#define PERSONS_ROOM "!person:example.org"

/* A lead whose session is a minute old, with nothing running. */
static ClawtAgent *
setup_lead_with_an_old_session(Fixture *fixture, const gchar *fleet)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *delivered = NULL;

	fixture_setup(fixture, fleet);
	give_agent_a_link(fixture, "lead");
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture->router, "chief",
		"lead", "good morning", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	end_turn(fixture, "lead");
	delivered = read_all(fixture, "lead");
	g_assert_nonnull(strstr(delivered, "good morning"));
	fixture->offset = 61;

	return clawt_agent_manager_get(fixture->agents, "lead");
}

static void
send_a_delivery(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(clawt_mailbox_router_send_to(fixture->router, "chief",
		"lead", "the next thing", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
}

static void
assert_the_delivery_waits(Fixture *fixture, ClawtAgent *lead)
{
	g_autofree gchar *delivered = read_all(fixture, "lead");

	g_assert_cmpstr(delivered, ==, "");
	g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(lead)),
	                 ==, 1);
}

static void
test_an_old_session_waits_out_a_channel_turn(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtEventBus) bus = clawt_event_bus_new(64);
	ClawtAgent *lead = setup_lead_with_an_old_session(&fixture, AGE_FLEET);
	guint sessions_dropped_under_the_channel_turn;

	clawt_mailbox_router_set_event_bus(fixture.router, bus);
	clawt_agent_note_channel_turn(lead, "t-1", PERSONS_ROOM);
	send_a_delivery(&fixture);

	sessions_dropped_under_the_channel_turn =
		events_of(bus, 0, "session.aged_out", NULL, NULL);
	g_assert_cmpuint(sessions_dropped_under_the_channel_turn, ==, 0);
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);
	assert_the_delivery_waits(&fixture, lead);

	fixture_teardown(&fixture);
}

static void
test_an_old_session_waits_out_a_delivered_turn(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtEventBus) bus = clawt_event_bus_new(64);
	ClawtAgent *lead = setup_lead_with_an_old_session(&fixture, AGE_FLEET);

	clawt_mailbox_router_set_event_bus(fixture.router, bus);
	clawt_agent_set_activity(lead, TRUE, NULL);
	send_a_delivery(&fixture);

	g_assert_cmpuint(events_of(bus, 0, "session.aged_out", NULL, NULL),
	                 ==, 0);
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);
	assert_the_delivery_waits(&fixture, lead);

	fixture_teardown(&fixture);
}

static void
test_an_old_session_is_dropped_with_no_turn_running(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtEventBus) bus = clawt_event_bus_new(64);
	ClawtAgent *lead = setup_lead_with_an_old_session(&fixture, AGE_FLEET);

	clawt_mailbox_router_set_event_bus(fixture.router, bus);
	send_a_delivery(&fixture);

	g_assert_cmpuint(events_of(bus, 0, "session.aged_out", NULL, NULL),
	                 ==, 1);
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	assert_the_delivery_waits(&fixture, lead);

	fixture_teardown(&fixture);
}

static void
test_an_old_session_is_dropped_once_the_channel_turn_ended(void)
{
	Fixture fixture = { 0 };
	g_autoptr(ClawtEventBus) bus = clawt_event_bus_new(64);
	g_autofree gchar *delivered = NULL;
	ClawtAgent *lead = setup_lead_with_an_old_session(&fixture, AGE_FLEET);

	clawt_mailbox_router_set_event_bus(fixture.router, bus);
	clawt_agent_note_channel_turn(lead, "t-1", PERSONS_ROOM);
	clawt_agent_note_channel_turn(lead, "t-1", NULL);
	send_a_delivery(&fixture);

	g_assert_cmpuint(events_of(bus, 0, "session.aged_out", NULL, NULL),
	                 ==, 1);
	assert_the_delivery_waits(&fixture, lead);

	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	delivered = read_all(&fixture, "lead");
	g_assert_nonnull(strstr(delivered, "the next thing"));

	fixture_teardown(&fixture);
}

#define FRESH_ON_TASK_FLEET \
	"agents:\n" \
	"  - id: lead\n    session:\n      routing_mode: agent\n" \
	"      max_age_minutes: 0\n" \
	"      fresh_on_task: true\n      fresh_min_seconds: 0\n"

static void
test_a_new_tasks_fresh_session_waits_out_a_channel_turn(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *task = NULL;
	ClawtAgent *lead =
		setup_lead_with_an_old_session(&fixture, FRESH_ON_TASK_FLEET);
	guint sessions_dropped_under_the_channel_turn;

	clawt_agent_note_channel_turn(lead, "t-1", PERSONS_ROOM);
	task = start_task(&fixture, "chief", "lead", "the widget");
	send_task(&fixture, "chief", "lead", task, "build the widget");

	sessions_dropped_under_the_channel_turn = fixture.fresh_calls;
	g_assert_cmpuint(sessions_dropped_under_the_channel_turn, ==, 0);
	assert_the_delivery_waits(&fixture, lead);

	fixture_teardown(&fixture);
}

/* The pinned clock, @seconds after the channel first held an item back. */
static void
sweep_at(Fixture *fixture, gint64 held_at, gint64 seconds)
{
	fixture->offset = held_at + seconds;
	clawt_mailbox_router_sweep(fixture->router);
}

static void
assert_delivered(Fixture *fixture, const gchar *text)
{
	g_autofree gchar *delivered = read_all(fixture, "lead");

	g_assert_nonnull(strstr(delivered, text));
}

/* Counts the lines that say a channel is not waited for any longer. */
static void
count_given_up(const gchar *domain, GLogLevelFlags level,
               const gchar *message, gpointer user_data)
{
	guint *count = user_data;

	(void)domain;
	(void)level;

	if (strstr(message, "a fresh session is due and has waited") != NULL)
		(*count)++;
}

/*
 * A channel that never goes quiet.  The sweep alone hands the item over
 * when the time is up, to the session there is; what follows does not
 * wait again; and the drop comes once the channel is quiet.
 */
static void
test_a_channel_that_is_never_quiet_does_not_keep_the_mail(void)
{
	Fixture fixture = { 0 };
	g_autoptr(GError) error = NULL;
	ClawtAgent *lead = setup_lead_with_an_old_session(&fixture, AGE_FLEET);
	gint64 held_at = fixture.offset;
	guint said_again = 0;
	guint handler;

	fixture.pinned = g_get_real_time() / G_USEC_PER_SEC;
	clawt_agent_note_channel_turn(lead, "t-1", PERSONS_ROOM);
	send_a_delivery(&fixture);
	assert_the_delivery_waits(&fixture, lead);

	/* One turn there after the other, with never a gap. */
	clawt_agent_note_channel_busy(lead, "t-2");
	clawt_agent_note_channel_turn(lead, "t-1", NULL);
	clawt_agent_note_channel_turn(lead, "t-2", PERSONS_ROOM);
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS - 1);
	assert_the_delivery_waits(&fixture, lead);

	g_test_expect_message("Clawtilla", G_LOG_LEVEL_MESSAGE,
		"*agent lead: *waited 600 s for turn t-2 in room " PERSONS_ROOM "*");
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS);
	g_test_assert_expected_messages();
	assert_delivered(&fixture, "the next thing");
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);

	/* Our own turn is waited for as ever, and the channel not again. */
	g_assert_cmpint(clawt_mailbox_router_send_to(fixture.router, "chief",
		"lead", "one more thing", NULL, 0, &error), ==, 1);
	g_assert_no_error(error);
	assert_the_delivery_waits(&fixture, lead);
	end_turn(&fixture, "lead");
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MESSAGE,
	                            count_given_up, &said_again);
	clawt_mailbox_router_drain(fixture.router, "lead");
	g_log_remove_handler("Clawtilla", handler);
	g_assert_cmpuint(said_again, ==, 0);
	assert_delivered(&fixture, "one more thing");
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);

	/* Quiet: the drop that stayed due, before the next delivery. */
	end_turn(&fixture, "lead");
	clawt_agent_note_channel_turn(lead, "t-2", NULL);
	send_a_delivery(&fixture);
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	assert_the_delivery_waits(&fixture, lead);

	fixture_teardown(&fixture);
}

/* A wait that ended in quiet counts nothing towards the next one. */
static void
test_each_channel_wait_has_its_own_time(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *lead = setup_lead_with_an_old_session(&fixture, AGE_FLEET);
	gint64 held_at = fixture.offset;

	fixture.pinned = g_get_real_time() / G_USEC_PER_SEC;
	clawt_agent_note_channel_turn(lead, "t-1", PERSONS_ROOM);
	send_a_delivery(&fixture);
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS - 1);
	assert_the_delivery_waits(&fixture, lead);

	clawt_agent_note_channel_turn(lead, "t-1", NULL);
	clawt_mailbox_router_drain(fixture.router, "lead");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	give_agent_a_link(&fixture, "lead");
	clawt_mailbox_router_fresh_session_done(fixture.router, "lead");
	assert_delivered(&fixture, "the next thing");
	end_turn(&fixture, "lead");

	/* The new session grows old as well, and the channel is busy again. */
	held_at = fixture.offset + CLAWT_CHANNEL_WAIT_SECONDS;
	fixture.offset = held_at;
	clawt_agent_note_channel_turn(lead, "t-2", PERSONS_ROOM);
	send_a_delivery(&fixture);
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS - 1);
	assert_the_delivery_waits(&fixture, lead);
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS);
	assert_delivered(&fixture, "the next thing");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);

	/*
	 * Quiet with no mail there to drop the session for, and busy again:
	 * the wait that was given up is over, and this is another one.
	 */
	end_turn(&fixture, "lead");
	clawt_agent_note_channel_turn(lead, "t-2", NULL);
	clawt_mailbox_router_drain(fixture.router, "lead");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	held_at = fixture.offset;
	clawt_agent_note_channel_turn(lead, "t-3", PERSONS_ROOM);
	send_a_delivery(&fixture);
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS - 1);
	assert_the_delivery_waits(&fixture, lead);
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS);
	assert_delivered(&fixture, "the next thing");

	fixture_teardown(&fixture);
}

/*
 * The same for a new task: it goes to the running session, which keeps
 * it, and the next new task has the fresh one.
 */
static void
test_a_new_task_does_not_wait_for_a_channel_without_end(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *task = NULL;
	g_autofree gchar *next = NULL;
	ClawtAgent *lead =
		setup_lead_with_an_old_session(&fixture, FRESH_ON_TASK_FLEET);
	gint64 held_at = fixture.offset;

	fixture.pinned = g_get_real_time() / G_USEC_PER_SEC;
	clawt_agent_note_channel_busy(lead, "t-1");
	task = start_task(&fixture, "chief", "lead", "the widget");
	send_task(&fixture, "chief", "lead", task, "build the widget");
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS - 1);
	assert_the_delivery_waits(&fixture, lead);

	g_test_expect_message("Clawtilla", G_LOG_LEVEL_MESSAGE,
		"*agent lead: *waited 600 s for turn t-1;*");
	sweep_at(&fixture, held_at, CLAWT_CHANNEL_WAIT_SECONDS);
	g_test_assert_expected_messages();
	assert_delivered(&fixture, "build the widget");
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);

	/* Quiet, and more about that task: its session is not dropped. */
	end_turn(&fixture, "lead");
	clawt_agent_note_channel_turn(lead, "t-1", NULL);
	send_task(&fixture, "chief", "lead", task, "in blue");
	assert_delivered(&fixture, "in blue");
	g_assert_cmpuint(fixture.fresh_calls, ==, 0);

	end_turn(&fixture, "lead");
	next = start_task(&fixture, "chief", "lead", "the gadget");
	send_task(&fixture, "chief", "lead", next, "build the gadget");
	g_assert_cmpuint(fixture.fresh_calls, ==, 1);
	assert_the_delivery_waits(&fixture, lead);

	fixture_teardown(&fixture);
}

/* `config validate` refuses a negative max_age_minutes. */
static void
test_a_negative_max_age_is_refused(void)
{
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = clawt_config_load_from_string(
		"agents:\n  - id: lead\n    session:\n      max_age_minutes: -5\n",
		&error);
	g_assert_no_error(error);
	g_assert_false(clawt_config_validate(config, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	g_assert_nonnull(strstr(error->message, "session.max_age_minutes"));
	g_clear_error(&error);
	g_clear_object(&config);

	config = clawt_config_load_from_string(
		"agents:\n  - id: lead\n    session:\n      max_age_minutes: 0\n",
		&error);
	g_assert_no_error(error);
	g_assert_true(clawt_config_validate(config, &error));
	g_assert_no_error(error);
}

/* ── Defaults ────────────────────────────────────────────────────── */

/*
 * On for the agents whose one session takes every coordination wake --
 * the chief of staff and a team's lead -- and off for everybody else;
 * a fleet value said out loud wins over the role's default.
 */
static void
test_defaults_follow_the_role(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtConfig) fleet = NULL;
	ClawtAgentConfig *chief;
	ClawtAgentConfig *dev;

	config = clawt_config_load_from_string(
		"agents:\n  - id: chief\n    chief_of_staff: true\n"
		"  - id: dev\n", &error);
	g_assert_no_error(error);
	chief = clawt_config_get_agent(config, "chief");
	dev = clawt_config_get_agent(config, "dev");

	g_assert_cmpint(clawt_agent_config_get_int(chief,
		"mailbox.digest_seconds"), ==, 600);
	g_assert_true(clawt_agent_config_get_boolean(chief,
		"session.fresh_on_task"));
	g_assert_cmpint(clawt_agent_config_get_int(chief,
		"session.fresh_min_seconds"), ==, 600);
	g_assert_cmpint(clawt_agent_config_get_int(dev,
		"mailbox.digest_seconds"), ==, 0);
	g_assert_false(clawt_agent_config_get_boolean(dev,
		"session.fresh_on_task"));

	fleet = clawt_config_load_from_string(
		"orchestration:\n  mailbox:\n    digest_seconds: 120\n"
		"agents:\n  - id: chief\n    chief_of_staff: true\n"
		"    session:\n      fresh_on_task: false\n"
		"  - id: dev\n", &error);
	g_assert_no_error(error);
	g_assert_cmpint(clawt_agent_config_get_int(
		clawt_config_get_agent(fleet, "chief"),
		"mailbox.digest_seconds"), ==, 120);
	g_assert_cmpint(clawt_agent_config_get_int(
		clawt_config_get_agent(fleet, "dev"),
		"mailbox.digest_seconds"), ==, 120);
	g_assert_false(clawt_agent_config_get_boolean(
		clawt_config_get_agent(fleet, "chief"), "session.fresh_on_task"));
}

/*
 * A fresh session clears every session the agent has, so the role asks
 * for one only where that is one conversation: routing_mode agent.  A
 * chief of staff that keeps a session per room keeps the digest but
 * not the fresh session, unless it says so; a team lead (agent mode by
 * its role) gets both.
 */
static void
test_fresh_default_follows_routing_mode(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = NULL;
	ClawtAgentConfig *chief;
	ClawtAgentConfig *lead;
	ClawtAgentConfig *asked;

	config = clawt_config_load_from_string(
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"    session:\n      routing_mode: room\n"
		"  - id: asked\n    chief_of_staff: true\n"
		"    session:\n      routing_mode: sender-room\n"
		"      fresh_on_task: true\n"
		"  - id: lead\n    team: build\n    team_role: lead\n"
		"  - id: dev\n    team: build\n    team_role: member\n",
		&error);
	g_assert_no_error(error);
	chief = clawt_config_get_agent(config, "chief");
	asked = clawt_config_get_agent(config, "asked");
	lead = clawt_config_get_agent(config, "lead");

	g_assert_cmpint(clawt_agent_config_get_int(chief,
		"mailbox.digest_seconds"), ==, 600);
	g_assert_false(clawt_agent_config_get_boolean(chief,
		"session.fresh_on_task"));
	g_assert_true(clawt_agent_config_get_boolean(asked,
		"session.fresh_on_task"));

	g_assert_cmpstr(clawt_agent_config_get_string(lead,
		"session.routing_mode"), ==, "agent");
	g_assert_cmpint(clawt_agent_config_get_int(lead,
		"mailbox.digest_seconds"), ==, 600);
	g_assert_true(clawt_agent_config_get_boolean(lead,
		"session.fresh_on_task"));
	g_assert_false(clawt_agent_config_get_boolean(
		clawt_config_get_agent(config, "dev"), "session.fresh_on_task"));
}

/*
 * session.max_age_minutes follows session.fresh_on_task's default: a day
 * for a coordinator in routing_mode agent, 0 for one in room mode and
 * for everybody else, and a value said out loud wins.
 */
static void
test_max_age_default_follows_the_role(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = NULL;

	config = clawt_config_load_from_string(
		"agents:\n"
		"  - id: chief\n    chief_of_staff: true\n"
		"    session:\n      routing_mode: room\n"
		"  - id: lead\n    team: build\n    team_role: lead\n"
		"  - id: quiet\n    team: build\n    team_role: lead\n"
		"    session:\n      max_age_minutes: 0\n"
		"  - id: dev\n    team: build\n    team_role: member\n"
		"  - id: asked\n    session:\n      max_age_minutes: 90\n",
		&error);
	g_assert_no_error(error);

	g_assert_cmpint(clawt_agent_config_get_int(clawt_config_get_agent(
		config, "lead"), "session.max_age_minutes"), ==, 1440);
	g_assert_cmpint(clawt_agent_config_get_int(clawt_config_get_agent(
		config, "chief"), "session.max_age_minutes"), ==, 0);
	g_assert_cmpint(clawt_agent_config_get_int(clawt_config_get_agent(
		config, "quiet"), "session.max_age_minutes"), ==, 0);
	g_assert_cmpint(clawt_agent_config_get_int(clawt_config_get_agent(
		config, "dev"), "session.max_age_minutes"), ==, 0);
	g_assert_cmpint(clawt_agent_config_get_int(clawt_config_get_agent(
		config, "asked"), "session.max_age_minutes"), ==, 90);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/context-bound/digest/one-window-one-turn",
	                test_notices_in_one_window_are_one_turn);
	g_test_add_func("/context-bound/digest/urgent-and-people-not-held",
	                test_urgent_and_people_are_not_held);
	g_test_add_func("/context-bound/digest/wait-notice-not-held",
	                test_a_wait_notice_is_not_held);
	g_test_add_func("/context-bound/ended-task/operator-answer-outlives-its-task",
	                test_an_operator_answer_outlives_its_task);
	g_test_add_func("/context-bound/digest/stuck-notice-dropped-after-completion",
	                test_a_held_stuck_notice_is_dropped_once_its_task_completed);
	g_test_add_func("/context-bound/digest/stuck-notice-still-stuck-delivered",
	                test_a_held_stuck_notice_still_stuck_is_delivered);
	g_test_add_func("/context-bound/digest/zero-holds-nothing",
	                test_digest_zero_holds_nothing);
	g_test_add_func("/context-bound/fresh/new-task-fresh-session",
	                test_a_new_task_starts_a_fresh_session);
	g_test_add_func("/context-bound/fresh/rate-limited",
	                test_fresh_sessions_are_rate_limited);
	g_test_add_func("/context-bound/fresh/routine-run-no-fresh-session",
	                test_a_routine_run_is_no_fresh_session);
	g_test_add_func("/context-bound/fresh/finished-tasks-forgotten",
	                test_finished_tasks_are_forgotten);
	g_test_add_func("/context-bound/fresh/off-unless-asked",
	                test_no_fresh_session_unless_asked);
	g_test_add_func("/context-bound/brief/every-task-and-last-instruction",
	                test_the_brief_holds_every_open_task_and_last_instruction);
	g_test_add_func("/context-bound/clear/keeps-the-database",
	                test_clearing_sessions_keeps_the_database);
	g_test_add_func("/context-bound/defaults/follow-the-role",
	                test_defaults_follow_the_role);
	g_test_add_func("/context-bound/age/reset-at-the-turn-boundary",
	                test_an_old_session_is_reset_at_the_turn_boundary);
	g_test_add_func("/context-bound/age/room-mode-waits-out-a-turn",
	                test_an_old_session_waits_out_a_turn_in_room_mode);
	g_test_add_func("/context-bound/age/both-reasons-one-reset-no-gap",
	                test_both_reasons_are_one_reset_without_a_gap);
	g_test_add_func("/context-bound/age/zero-never-resets",
	                test_max_age_zero_never_resets);
	g_test_add_func("/context-bound/age/fresh-task-restarts-the-age",
	                test_a_fresh_task_session_restarts_the_age);
	g_test_add_func("/context-bound/age/both-reasons-one-reset",
	                test_both_reasons_are_one_reset);
	g_test_add_func("/context-bound/age/restored-start-time",
	                test_a_restored_start_time);
	g_test_add_func("/context-bound/channel-turn/old-session-waits-it-out",
	                test_an_old_session_waits_out_a_channel_turn);
	g_test_add_func("/context-bound/channel-turn/fresh-on-task-waits-it-out",
	                test_a_new_tasks_fresh_session_waits_out_a_channel_turn);
	g_test_add_func("/context-bound/channel-turn/never-quiet",
	                test_a_channel_that_is_never_quiet_does_not_keep_the_mail);
	g_test_add_func("/context-bound/channel-turn/each-wait-its-own-time",
	                test_each_channel_wait_has_its_own_time);
	g_test_add_func("/context-bound/channel-turn/fresh-on-task-never-quiet",
	                test_a_new_task_does_not_wait_for_a_channel_without_end);
	g_test_add_func("/context-bound/channel-turn/control-old-session-waits-out-a-delivered-turn",
	                test_an_old_session_waits_out_a_delivered_turn);
	g_test_add_func("/context-bound/channel-turn/control-old-session-dropped-with-no-turn",
	                test_an_old_session_is_dropped_with_no_turn_running);
	g_test_add_func("/context-bound/channel-turn/control-old-session-dropped-after-it-ended",
	                test_an_old_session_is_dropped_once_the_channel_turn_ended);
	g_test_add_func("/context-bound/age/negative-refused",
	                test_a_negative_max_age_is_refused);
	g_test_add_func("/context-bound/defaults/max-age-follows-role",
	                test_max_age_default_follows_the_role);
	g_test_add_func("/context-bound/defaults/fresh-follows-routing-mode",
	                test_fresh_default_follows_routing_mode);

	return g_test_run();
}
