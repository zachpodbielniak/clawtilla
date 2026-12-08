/*
 * test-settled-task-mail.c - A finished task's queued message starts no turn
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A message queued for an agent that is stopped stays in its mailbox.
 * When the task that message belongs to has ended, starting the agent
 * must not hand that message over as a turn.
 */

#include <clawtilla.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>

#include "clawt-test-util.h"

#define FLEET \
	"agents:\n" \
	"  - id: chief\n" \
	"  - id: worker\n"

/* What a drop writes on the item, so a dead letter says why it stopped. */
#define DROP_REASON "the task has ended"

typedef struct {
	gchar              *dir;
	ClawtConfig        *config;
	ClawtAgentManager  *agents;
	ClawtRoomManager   *rooms;
	ClawtTaskManager   *tasks;
	ClawtMailboxRouter *router;
	GHashTable         *far_ends;
} Fixture;

static void
fixture_setup(Fixture *fixture)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-settled-XXXXXX", NULL);
	yaml = g_strdup_printf("daemon:\n"
	                       "  state_dir: \"%s\"\n"
	                       "  socket: \"%s/daemon.sock\"\n"
	                       "defaults:\n  workspace_root: \"%s/agents\"\n%s",
	                       fixture->dir, fixture->dir, fixture->dir, FLEET);

	fixture->config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	fixture->agents = clawt_agent_manager_new(fixture->config);
	clawt_agent_manager_load(fixture->agents, NULL);
	fixture->rooms = clawt_room_manager_new(NULL);
	fixture->tasks = clawt_task_manager_new();
	fixture->router = clawt_mailbox_router_new(fixture->agents,
	                                           fixture->rooms, NULL);
	clawt_mailbox_router_set_task_manager(fixture->router, fixture->tasks);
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

	if (fixture->dir != NULL)
		clawt_test_remove_tree(fixture->dir);

	g_clear_pointer(&fixture->dir, g_free);
}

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

static gchar *
start_task(Fixture *fixture, const gchar *prompt)
{
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(fixture->tasks, "chief",
	                                            "worker", prompt, NULL,
	                                            &error);

	g_assert_no_error(error);
	g_assert_nonnull(task);
	clawt_task_manager_start(fixture->tasks, clawt_task_get_id(task));
	return g_strdup(clawt_task_get_id(task));
}

/*
 * Queue @body for a stopped worker.  @task_id, when set, is the task the
 * message belongs to.  Returns the mailbox item id.
 */
static gchar *
queue_while_stopped(Fixture *fixture, const gchar *task_id, const gchar *body)
{
	ClawtAgent *worker = clawt_agent_manager_get(fixture->agents, "worker");
	g_autoptr(ClawtMessage) message = clawt_message_new("worker", "chief",
	                                                    body);
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	ClawtMailboxItem *item;

	g_assert_null(clawt_agent_get_link(worker));

	if (task_id != NULL) {
		clawt_message_set_task_id(message, task_id);
		clawt_message_set_depth(message, 1);
	}

	g_assert_cmpint(clawt_mailbox_router_send(fixture->router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);

	waiting = clawt_mailbox_list(clawt_agent_get_mailbox(worker), NULL);
	g_assert_cmpuint(waiting->len, ==, 1);
	item = g_ptr_array_index(waiting, 0);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_PENDING);
	return g_strdup(clawt_mailbox_item_get_id(item));
}

/* The agent connects, which is when a stopped agent's queue is drained. */
static guint
start_agent(Fixture *fixture)
{
	give_agent_a_link(fixture, "worker");
	return clawt_mailbox_router_drain(fixture->router, "worker");
}

static void
end_task(Fixture *fixture, const gchar *task_id, ClawtTaskState state)
{
	if (state == CLAWT_TASK_CANCELLED) {
		g_assert_cmpuint(clawt_task_manager_cancel(fixture->tasks, task_id,
		                                           "stopped", "user"), >=, 1);
	} else if (state == CLAWT_TASK_FAILED) {
		g_assert_true(clawt_task_manager_fail(fixture->tasks, task_id,
		                                      "broke"));
	} else if (state == CLAWT_TASK_COMPLETED) {
		g_assert_true(clawt_task_manager_complete(fixture->tasks, task_id,
		                                          "done"));
	} else {
		g_assert_not_reached();
	}

	g_assert_cmpint(clawt_task_get_state(clawt_task_manager_get(
	                    fixture->tasks, task_id)), ==, state);
}

/*
 * Given a stopped worker with a pending item for task T, and T ended
 * as @state: when the worker starts, it takes no turn for that item,
 * and the item is marked not delivered, with a reason.
 */
static void
assert_ended_task_starts_no_turn(ClawtTaskState state)
{
	Fixture fixture = { 0 };
	ClawtAgent *worker;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *item_id = NULL;
	g_autofree gchar *handed = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	const gchar *body = "please do the queued job";

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "do the queued job");
	item_id = queue_while_stopped(&fixture, task_id, body);
	end_task(&fixture, task_id, state);

	g_assert_cmpuint(start_agent(&fixture), ==, 0);
	worker = clawt_agent_manager_get(fixture.agents, "worker");
	g_assert_false(clawt_agent_get_busy(worker));
	handed = read_all(&fixture, "worker");
	g_assert_null(strstr(handed, body));

	item = clawt_mailbox_get(clawt_agent_get_mailbox(worker), item_id);
	g_assert_nonnull(item);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_DEAD);
	g_assert_cmpstr(clawt_mailbox_item_get_last_error(item), ==,
	                DROP_REASON);

	fixture_teardown(&fixture);
}

static void
test_cancelled_task_starts_no_turn(void)
{
	assert_ended_task_starts_no_turn(CLAWT_TASK_CANCELLED);
}

static void
test_failed_task_starts_no_turn(void)
{
	assert_ended_task_starts_no_turn(CLAWT_TASK_FAILED);
}

static void
test_completed_task_starts_no_turn(void)
{
	assert_ended_task_starts_no_turn(CLAWT_TASK_COMPLETED);
}

/* A pending item for a task that is still open is delivered on start. */
static void
test_open_task_is_delivered(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *worker;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *item_id = NULL;
	g_autofree gchar *handed = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	const gchar *body = "please do the open job";

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "do the open job");
	item_id = queue_while_stopped(&fixture, task_id, body);

	g_assert_cmpuint(start_agent(&fixture), ==, 1);
	worker = clawt_agent_manager_get(fixture.agents, "worker");
	g_assert_true(clawt_agent_get_busy(worker));
	handed = read_all(&fixture, "worker");
	g_assert_nonnull(strstr(handed, body));

	item = clawt_mailbox_get(clawt_agent_get_mailbox(worker), item_id);
	g_assert_nonnull(item);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_ACKED);

	fixture_teardown(&fixture);
}

/* A message that names no task is delivered on start. */
static void
test_message_without_task_is_delivered(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *worker;
	g_autofree gchar *item_id = NULL;
	g_autofree gchar *handed = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	const gchar *body = "hello with no task";

	fixture_setup(&fixture);
	item_id = queue_while_stopped(&fixture, NULL, body);

	g_assert_cmpuint(start_agent(&fixture), ==, 1);
	worker = clawt_agent_manager_get(fixture.agents, "worker");
	g_assert_true(clawt_agent_get_busy(worker));
	handed = read_all(&fixture, "worker");
	g_assert_nonnull(strstr(handed, body));

	item = clawt_mailbox_get(clawt_agent_get_mailbox(worker), item_id);
	g_assert_nonnull(item);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_ACKED);

	fixture_teardown(&fixture);
}

/*
 * A system notice for a finished task still starts a turn.  The
 * delegator of a best-of group is also its assignee, and the notice
 * is the result.
 */
static void
test_system_notice_for_ended_task_is_delivered(void)
{
	Fixture fixture = { 0 };
	ClawtAgent *worker;
	g_autoptr(ClawtMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) waiting = NULL;
	g_autoptr(ClawtMailboxItem) item = NULL;
	g_autofree gchar *task_id = NULL;
	g_autofree gchar *item_id = NULL;
	g_autofree gchar *handed = NULL;
	const gchar *body = "the task ended and this is the notice";

	fixture_setup(&fixture);
	task_id = start_task(&fixture, "do the queued job");
	g_assert_null(clawt_agent_get_link(
		clawt_agent_manager_get(fixture.agents, "worker")));

	message = clawt_message_new("worker", CLAWT_SYSTEM_SENDER, body);
	clawt_message_set_task_id(message, task_id);
	clawt_message_set_invites_reply(message, FALSE);
	g_assert_cmpint(clawt_mailbox_router_send(fixture.router, message,
	                                          &error), ==, 1);
	g_assert_no_error(error);
	waiting = clawt_mailbox_list(clawt_agent_get_mailbox(
		clawt_agent_manager_get(fixture.agents, "worker")), NULL);
	g_assert_cmpuint(waiting->len, ==, 1);
	item_id = g_strdup(clawt_mailbox_item_get_id(
		g_ptr_array_index(waiting, 0)));

	end_task(&fixture, task_id, CLAWT_TASK_CANCELLED);

	g_assert_cmpuint(start_agent(&fixture), ==, 1);
	worker = clawt_agent_manager_get(fixture.agents, "worker");
	g_assert_true(clawt_agent_get_busy(worker));
	handed = read_all(&fixture, "worker");
	g_assert_nonnull(strstr(handed, body));

	item = clawt_mailbox_get(clawt_agent_get_mailbox(worker), item_id);
	g_assert_nonnull(item);
	g_assert_cmpint(clawt_mailbox_item_get_state(item), ==,
	                CLAWT_MAILBOX_ACKED);

	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/settled-task-mail/cancelled-starts-no-turn",
	                test_cancelled_task_starts_no_turn);
	g_test_add_func("/settled-task-mail/failed-starts-no-turn",
	                test_failed_task_starts_no_turn);
	g_test_add_func("/settled-task-mail/completed-starts-no-turn",
	                test_completed_task_starts_no_turn);
	g_test_add_func("/settled-task-mail/open-task-is-delivered",
	                test_open_task_is_delivered);
	g_test_add_func("/settled-task-mail/no-task-is-delivered",
	                test_message_without_task_is_delivered);
	g_test_add_func("/settled-task-mail/system-notice-is-delivered",
	                test_system_notice_for_ended_task_is_delivered);

	return g_test_run();
}
