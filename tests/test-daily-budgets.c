/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <clawtilla.h>
#include <glib/gstdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include "clawt-test-util.h"
#include "usage/clawt-usage-private.h"

/* Persist real usage rows so reconstruction tests the production reader. */
static void
add_cost(ClawtConfig *config, const gchar *agent, gint64 cost, gint64 time)
{
	g_autofree gchar *state = clawt_config_agent_state_dir(config, agent);
	g_autofree gchar *sessions = g_build_filename(state, "sessions", NULL);
	g_autofree gchar *path = clawt_usage_database_path(state);
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);
	g_assert_true(lc_database_open(db, path, &error));
	g_assert_true(lc_database_add_token_usage(db, "s", "clawtilla", "r",
		"test", "test", 1, 1, cost, time, &error));
	g_assert_no_error(error);
	lc_database_close(db);
}

/* Covers exact integer thresholds, independent recipients, persistence and days. */
static void
test_daily(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-daily-XXXXXX", NULL);
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: '%s'\ndefaults:\n  workspace_root: '%s/work'\n"
		"orchestration:\n  daily_fleet_budget_micros: 100\n"
		"  daily_agent_budget_micros: 80\nagents:\n"
		"  - id: alice\n    daily_agent_budget_micros: 40\n  - id: bob\n", dir, dir);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml, &error);
	g_autoptr(ClawtAgentManager) agents = NULL;
	g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(NULL);
	g_autoptr(ClawtMailboxRouter) router = NULL;
	g_autoptr(ClawtEventBus) bus = clawt_event_bus_new(20);
	g_autoptr(GDateTime) today = g_date_time_new_now_local();
	g_autoptr(GDateTime) tomorrow = g_date_time_add_days(today, 1);
	gint64 now = g_date_time_to_unix(today);
	guint i;

	g_assert_no_error(error);
	agents = clawt_agent_manager_new(config);
	g_assert_cmpint(clawt_agent_config_get_int(clawt_config_get_agent(config, "bob"),
		"daily_agent_budget_micros"), ==, 80);
	router = clawt_mailbox_router_new(agents, rooms, NULL);
	clawt_mailbox_router_set_event_bus(router, bus);
	/* Pending/concurrent admissions make no speculative reservation. */
	for (i = 0; i < 10; i++)
		g_assert_true(clawt_mailbox_router_check_daily_budget(router, "alice", now, &error));
	add_cost(config, "alice", 39, now);
	g_assert_true(clawt_mailbox_router_check_daily_budget(router, "alice", now, &error));
	add_cost(config, "alice", 1, now);
	g_assert_false(clawt_mailbox_router_check_daily_budget(router, "alice", now, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);
	g_clear_error(&error);
	g_assert_cmpuint(clawt_event_bus_get_cursor(bus), ==, 1);
	for (i = 0; i < 3; i++) {
		g_assert_false(clawt_mailbox_router_check_daily_budget(router, "alice", now, &error));
		g_clear_error(&error);
	}
	g_assert_cmpuint(clawt_event_bus_get_cursor(bus), ==, 1);
	/* Reset sessions without discarding today's spend. */
	{
		g_autofree gchar *state = clawt_config_agent_state_dir(config, "alice");
		g_autofree gchar *old = g_build_filename(state, "sessions", NULL);
		g_autofree gchar *archive = g_build_filename(state, "sessions.reset-test", NULL);
		g_assert_cmpint(g_rename(old, archive), ==, 0);
	}
	g_assert_true(clawt_mailbox_router_check_daily_budget(router, "bob", now, &error));
	/* Reconstruct the router, as after daemon restart: the cap remains reached. */
	g_clear_object(&router);
	router = clawt_mailbox_router_new(agents, rooms, NULL);
	clawt_mailbox_router_set_event_bus(router, bus);
	g_assert_false(clawt_mailbox_router_check_daily_budget(router, "alice", now, &error));
	g_clear_error(&error);
	add_cost(config, "bob", 60, now);
	g_assert_false(clawt_mailbox_router_check_daily_budget(router, "bob", now, &error));
	g_clear_error(&error);
	g_assert_true(clawt_mailbox_router_check_daily_budget(router, "alice",
		g_date_time_to_unix(tomorrow), &error));
	g_assert_no_error(error);
	add_cost(config, "alice", 40, g_date_time_to_unix(tomorrow));
	g_assert_false(clawt_mailbox_router_check_daily_budget(router, "alice",
		g_date_time_to_unix(tomorrow), &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);
	g_clear_error(&error);
	g_assert_cmpuint(clawt_event_bus_get_cursor(bus), ==, 4);
	/* An unreadable existing ledger must refuse even without an error sink. */
	{
		g_autofree gchar *state = clawt_config_agent_state_dir(config, "bob");
		g_autofree gchar *path = clawt_usage_database_path(state);
		g_assert_cmpint(g_unlink(path), ==, 0);
		g_assert_cmpint(g_mkdir(path, 0700), ==, 0);
		g_assert_false(clawt_mailbox_router_check_daily_budget(router, "bob", now, NULL));
	}
	g_clear_object(&router);
	g_clear_object(&agents);
	g_clear_object(&rooms);
	g_clear_object(&config);
	clawt_test_remove_tree(dir);
}

/* The fleet of @names with a cap of 100, over @dir. */
static ClawtMailboxRouter *
fleet_of(const gchar *dir, const gchar *names, ClawtConfig **config)
{
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: '%s'\ndefaults:\n  workspace_root: '%s/work'\n"
		"orchestration:\n  daily_fleet_budget_micros: 100\nagents:\n%s",
		dir, dir, names);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtAgentManager) agents = NULL;
	g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(NULL);

	*config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	agents = clawt_agent_manager_new(*config);
	return clawt_mailbox_router_new(agents, rooms, NULL);
}

#define TURN_AWAY(router, agent, now) G_STMT_START {                         \
	g_autoptr(GError) refused = NULL;                                        \
	g_assert_false(clawt_mailbox_router_check_daily_budget(router, agent,    \
	                                                       now, &refused));  \
	g_assert_error(refused, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);            \
} G_STMT_END

/*
 * What an agent spent stays under the fleet's cap once the agent is gone
 * (VENTURE #1023): with its files left, with them removed, and once each
 * way, however often the removal is gone through.
 */
static void
test_removed_agents_still_count(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-daily-gone-XXXXXX", NULL);
	g_autofree gchar *alice = g_build_filename(dir, "agents", "alice", NULL);
	g_autofree gchar *aside = g_strconcat(alice, ".2.discarded", NULL);
	g_autofree gchar *kept_dir = g_build_filename(dir, "spent", NULL);
	guint alices = 0;
	guint i;
	g_autofree gchar *archive = g_build_filename(alice, "sessions.reset-1",
	                                             NULL);
	g_autofree gchar *sessions = g_build_filename(alice, "sessions", NULL);
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtConfig) later = NULL;
	g_autoptr(ClawtMailboxRouter) router = NULL;
	g_autoptr(GPtrArray) none = g_ptr_array_new();
	g_autoptr(GPtrArray) spent = NULL;
	g_autoptr(GError) error = NULL;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;

	router = fleet_of(dir, "  - id: alice\n  - id: bob\n", &config);
	add_cost(config, "alice", 30, now);
	g_assert_cmpint(g_rename(sessions, archive), ==, 0);
	add_cost(config, "alice", 40, now);
	add_cost(config, "bob", 29, now);
	g_assert_true(clawt_mailbox_router_check_daily_budget(router, "bob", now,
	                                                      &error));

	/* out of the fleet, its files left */
	g_clear_object(&router);
	router = fleet_of(dir, "  - id: bob\n", &later);
	g_assert_true(clawt_mailbox_router_check_daily_budget(router, "bob", now,
	                                                      &error));
	add_cost(config, "bob", 1, now);
	TURN_AWAY(router, "bob", now);

	/* put aside by `agent forget`: still what it spent, under its id */
	g_assert_cmpint(g_rename(alice, aside), ==, 0);
	TURN_AWAY(router, "bob", now);
	spent = clawt_usage_spent_list(dir, none, 0);
	g_assert_cmpuint(spent->len, ==, 2);
	for (i = 0; i < spent->len; i++)
		alices += g_strcmp0(((ClawtUsageSpent *)g_ptr_array_index(spent,
			i))->agent_id, "alice") == 0;
	g_assert_cmpuint(alices, ==, 1);
	g_clear_pointer(&spent, g_ptr_array_unref);

	/* and not taken for a later alice's, kept when she was removed */
	add_cost(config, "alice", 5, now + 60);
	g_assert_true(clawt_usage_spent_keep(dir, "alice", alice, &error));
	g_assert_true(clawt_remove_tree(alice, dir, &error));
	spent = clawt_usage_spent_list(dir, none, 0);
	g_assert_cmpuint(spent->len, ==, 3);
	g_clear_pointer(&spent, g_ptr_array_unref);
	g_assert_true(clawt_remove_tree(kept_dir, dir, &error));
	g_assert_cmpint(g_rename(aside, alice), ==, 0);

	/* its files kept, and not yet removed: once, not twice */
	g_assert_true(clawt_usage_spent_keep(dir, "alice", alice, &error));
	g_assert_true(clawt_usage_spent_keep(dir, "alice", alice, &error));
	spent = clawt_usage_spent_list(dir, none, 0);
	g_assert_cmpuint(spent->len, ==, 2);    /* that, and bob's files */
	g_clear_pointer(&spent, g_ptr_array_unref);

	/* a removal that got as far as one of the two, gone through again */
	g_assert_true(clawt_remove_tree(sessions, dir, &error));
	g_assert_true(clawt_usage_spent_keep(dir, "alice", alice, &error));
	g_assert_true(clawt_remove_tree(alice, dir, &error));
	g_assert_true(clawt_usage_spent_keep(dir, "alice", alice, &error));
	g_assert_no_error(error);
	spent = clawt_usage_spent_list(dir, none, 0);
	g_assert_cmpuint(spent->len, ==, 2);
	TURN_AWAY(router, "bob", now);

	/* and tomorrow is another day */
	g_assert_true(clawt_mailbox_router_check_daily_budget(
		router, "bob", now + 24 * 60 * 60, &error));
	g_assert_no_error(error);

	g_clear_object(&router);
	clawt_test_remove_tree(dir);
}

/*
 * An agent that was gone before the stores were made has its media spend
 * and its ledger in its state directory still, and no start of its own
 * will move them (VENTURE #1022, #1023).  They are taken to a store and
 * counted, whether it was left or put aside, and kept when it is removed;
 * and one history nobody can read costs the totals that history alone.
 */
static void
test_agents_gone_before_the_stores(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-daily-old-XXXXXX", NULL);
	g_autofree gchar *agents = g_build_filename(dir, "agents", NULL);
	g_autofree gchar *stores = g_build_filename(dir, "stores", NULL);
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtConfig) later = NULL;
	g_autoptr(ClawtMailboxRouter) router = NULL;
	g_autoptr(GPtrArray) none = g_ptr_array_new();
	g_autoptr(GPtrArray) spent = NULL;
	g_autoptr(GError) error = NULL;
	static const gchar *const gone[] = { "alice", "alice.2.discarded" };
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	guint i;

	router = fleet_of(dir, "  - id: alice\n  - id: bob\n", &config);
	for (i = 0; i < G_N_ELEMENTS(gone); i++) {
		g_autofree gchar *state = g_build_filename(agents, gone[i], NULL);
		g_autofree gchar *media = g_build_filename(state,
			"media-spend.ndjson", NULL);
		g_autofree gchar *line = g_strdup_printf(
			"{\"ts\":%" G_GINT64_FORMAT ",\"service\":\"pixellab\","
			"\"operation\":\"o\",\"job\":\"j%u\",\"micro_usd\":20,"
			"\"credits\":0}\n", now, i);
		g_autofree gchar *alice = g_build_filename(agents, "alice", NULL);

		/* each its own moment, which is what tells them apart */
		add_cost(config, "alice", 30, now + 60 * (i + 1));
		if (i == 1)
			g_assert_cmpint(g_rename(alice, state), ==, 0);
		g_assert_true(g_file_set_contents(media, line, -1, NULL));
		if (i == 0) {
			/* the order: the one put aside is made second, from a new one */
			g_autofree gchar *hold = g_strconcat(dir, "/hold", NULL);

			g_assert_cmpint(g_rename(alice, hold), ==, 0);
		}
	}
	{
		g_autofree gchar *hold = g_strconcat(dir, "/hold", NULL);
		g_autofree gchar *alice = g_build_filename(agents, "alice", NULL);

		g_assert_cmpint(g_rename(hold, alice), ==, 0);
	}

	/* 2 x (30 + 20): the fleet's cap of 100 */
	g_clear_object(&router);
	router = fleet_of(dir, "  - id: bob\n", &later);
	TURN_AWAY(router, "bob", now);

	for (i = 0; i < G_N_ELEMENTS(gone); i++) {
		g_autofree gchar *left = g_build_filename(agents, gone[i],
			"media-spend.ndjson", NULL);
		g_autofree gchar *taken = g_build_filename(stores, gone[i],
			"media-spend.ndjson", NULL);

		g_assert_false(g_file_test(left, G_FILE_TEST_EXISTS));
		g_assert_true(g_file_test(taken, G_FILE_TEST_IS_REGULAR));
	}

	/* removed for good, with an archive that is not a database */
	{
		g_autofree gchar *state = g_build_filename(agents, "alice", NULL);
		g_autofree gchar *store = g_build_filename(stores, "alice", NULL);
		g_autofree gchar *archive = g_build_filename(state,
			"sessions.reset-1", NULL);
		g_autofree gchar *broken = g_build_filename(archive,
			"libreclaw.db", NULL);

		g_assert_cmpint(g_mkdir(archive, 0700), ==, 0);
		g_assert_true(g_file_set_contents(broken,
			"this is not a database, and is long enough to be read as "
			"one that is damaged: a header of a hundred bytes and more",
			-1, NULL));
		g_assert_false(clawt_usage_spent_keep(dir, "alice", state, &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
		g_assert_true(clawt_remove_tree(state, dir, &error));
		g_assert_true(clawt_remove_tree(store, dir, &error));
	}
	TURN_AWAY(router, "bob", now);
	spent = clawt_usage_spent_list(dir, none, 0);
	g_assert_cmpuint(spent->len, ==, 2);

	/* nothing was made for an agent that had nothing to move */
	{
		g_autofree gchar *bare = g_build_filename(agents, "carol", NULL);
		g_autofree gchar *store = g_build_filename(stores, "carol", NULL);

		g_assert_cmpint(g_mkdir(bare, 0700), ==, 0);
		g_clear_pointer(&spent, g_ptr_array_unref);
		spent = clawt_usage_spent_list(dir, none, 0);
		g_assert_cmpuint(spent->len, ==, 2);
		g_assert_false(g_file_test(store, G_FILE_TEST_EXISTS));
	}

	g_clear_object(&router);
	clawt_test_remove_tree(dir);
}

/* Prove the guard is wired before queueing and before leasing durable work. */
static void
test_delivery(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-daily-delivery-XXXXXX", NULL);
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: '%s'\ndefaults:\n  workspace_root: '%s/work'\n"
		"orchestration:\n  daily_fleet_budget_micros: 1\nagents:\n  - id: alice\n",
		dir, dir);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml, &error);
	g_autoptr(ClawtAgentManager) agents = clawt_agent_manager_new(config);
	g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(NULL);
	g_autoptr(ClawtMailboxRouter) router = clawt_mailbox_router_new(agents, rooms, NULL);
	g_autoptr(GSocket) near_end = NULL;
	g_autoptr(GSocket) far_end = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(ClawtLink) link = NULL;
	ClawtAgent *agent;
	ClawtMailbox *mailbox;
	int fds[2];

	g_assert_no_error(error);
	g_assert_true(clawt_agent_manager_load(agents, &error));
	agent = clawt_agent_manager_get(agents, "alice");
	mailbox = clawt_agent_get_mailbox(agent);
	g_assert_cmpint(clawt_mailbox_router_send_to(router, "user", "alice",
		"queued before cost", NULL, 0, &error), ==, 1);
	add_cost(config, "alice", 1, g_get_real_time() / G_USEC_PER_SEC);
	g_assert_cmpint(clawt_mailbox_router_send_to(router, "user", "alice",
		"refused after cost", NULL, 0, &error), ==, -1);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);
	g_clear_error(&error);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);
	g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
	near_end = g_socket_new_from_fd(fds[0], &error);
	far_end = g_socket_new_from_fd(fds[1], &error);
	connection = g_socket_connection_factory_create_connection(near_end);
	link = clawt_link_new(connection);
	clawt_agent_set_link(agent, link);
	g_assert_true(clawt_link_is_open(link));
	g_assert_cmpuint(clawt_mailbox_router_drain(router, "alice"), ==, 0);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);
	g_assert_true(clawt_config_set_string(config,
		"orchestration.daily_fleet_budget_micros", "2"));
	clawt_mailbox_router_sweep(router);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	g_assert_no_error(error);
	g_clear_object(&router);
	g_clear_object(&agents);
	g_clear_object(&rooms);
	g_clear_object(&config);
	clawt_test_remove_tree(dir);
}

/* Reject malformed limits before the daemon can admit any work. */
static void
test_invalid_limits(void)
{
	const gchar *values[] = { "-1", "1.5", "9223372036854775808", "nope", NULL };
	guint i;

	for (i = 0; values[i] != NULL; i++) {
		g_autofree gchar *yaml = g_strdup_printf(
			"orchestration:\n  daily_fleet_budget_micros: '%s'\n", values[i]);
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml, &error);
		g_assert_no_error(error);
		g_assert_false(clawt_config_validate(config, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	}
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
			"agents:\n  - id: bad\n    daily_agent_budget_micros: -1\n", &error);
		g_assert_no_error(error);
		g_assert_false(clawt_config_validate(config, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
	}
}

/* ENOTDIR and EACCES are unavailable accounting, never proof of zero usage. */
static void
test_unavailable_paths(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-daily-unavailable-XXXXXX", NULL);
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: '%s'\norchestration:\n"
		"  daily_fleet_budget_micros: 1\nagents:\n  - id: alice\n", dir);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml, &error);
	g_autoptr(ClawtAgentManager) agents = clawt_agent_manager_new(config);
	g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(NULL);
	g_autoptr(ClawtMailboxRouter) router = clawt_mailbox_router_new(agents, rooms, NULL);
	g_autofree gchar *state = clawt_config_agent_state_dir(config, "alice");
	g_autofree gchar *sessions = g_build_filename(state, "sessions", NULL);
	g_autofree gchar *archive = g_build_filename(state, "sessions.reset-test", NULL);
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;

	g_assert_no_error(error);
	/* A genuinely absent database still means this agent has spent nothing. */
	g_assert_true(clawt_mailbox_router_check_daily_budget(router, "alice", now, &error));
	g_assert_cmpint(g_mkdir_with_parents(state, 0700), ==, 0);
	g_assert_true(g_file_set_contents(sessions, "not a directory", -1, &error));
	g_assert_false(clawt_mailbox_router_check_daily_budget(router, "alice", now, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
	g_clear_error(&error);
	g_assert_false(clawt_mailbox_router_check_daily_budget(router, "alice", now, NULL));
	g_assert_cmpint(g_unlink(sessions), ==, 0);
	g_assert_cmpint(g_mkdir(sessions, 0700), ==, 0);
	if (geteuid() != 0) {
		gboolean admitted;

		g_assert_cmpint(g_chmod(sessions, 0000), ==, 0);
		admitted = clawt_mailbox_router_check_daily_budget(router, "alice", now, &error);
		/* Restore access before assertions so failed tests retain readable evidence. */
		g_assert_cmpint(g_chmod(sessions, 0700), ==, 0);
		g_assert_false(admitted);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
		g_clear_error(&error);
	} else {
		g_test_message("Permission denial check skipped for privileged uid 0");
	}
	/* Archives use the same strict read path as the current sessions directory. */
	g_assert_true(g_file_set_contents(archive, "not a directory", -1, &error));
	g_assert_false(clawt_mailbox_router_check_daily_budget(router, "alice", now, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
	g_clear_error(&error);
	g_clear_object(&router);
	g_clear_object(&agents);
	g_clear_object(&rooms);
	g_clear_object(&config);
	clawt_test_remove_tree(dir);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/daily-budgets/persisted-limits", test_daily);
	g_test_add_func("/daily-budgets/delivery", test_delivery);
	g_test_add_func("/daily-budgets/removed-agents-still-count",
	                test_removed_agents_still_count);
	g_test_add_func("/daily-budgets/gone-before-the-stores",
	                test_agents_gone_before_the_stores);
	g_test_add_func("/daily-budgets/invalid-limits", test_invalid_limits);
	g_test_add_func("/daily-budgets/unavailable-paths", test_unavailable_paths);
	return g_test_run();
}
