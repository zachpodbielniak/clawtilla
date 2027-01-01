/*
 * test-late-usage.c - A turn's cost is its own, however late its row is
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #1034.  libreclaw queues a turn's usage row as the turn ends and
 * may write it after the reply is out.  The daemon reads the rows when the
 * reply arrives, found nothing, and charged the row to whichever task the
 * agent replied about next.
 */

#include <clawtilla.h>
#include <libreclaw.h>

#include <glib/gstdio.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

typedef struct {
	gchar        *dir;
	gchar        *db_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
	GPtrArray    *costs;     /* "TASK COST" of each turn.cost, in order */
} Fixture;

static void
on_event(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
	Fixture *fixture = user_data;
	const gchar *task;

	(void)bus;
	if (g_strcmp0(clawt_event_get_kind(event), "turn.cost") != 0)
		return;

	task = clawt_event_get_detail(event, "task");
	g_ptr_array_add(fixture->costs, g_strdup_printf("%s %s",
		task != NULL ? task : "-",
		clawt_event_get_detail(event, "cost_micros")));
}

static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *sessions = NULL;
	g_autofree gchar *state_dir = NULL;
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-lateusage-XXXXXX", NULL);
	config_path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"agents:\n  - id: worker\n  - id: chief\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir);
	g_file_set_contents(config_path, yaml, -1, &error);
	g_assert_no_error(error);

	fixture->costs = g_ptr_array_new_with_free_func(g_free);
	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(config_path, fixture->context);

	config = clawt_config_load(config_path, &error);
	g_assert_no_error(error);
	state_dir = clawt_config_agent_state_dir(config, "worker");
	fixture->db_path = clawt_usage_database_path(state_dir);
	sessions = g_path_get_dirname(fixture->db_path);
	g_assert_cmpint(g_mkdir_with_parents(sessions, 0700), ==, 0);
	g_assert_true(lc_database_open(db, fixture->db_path, &error));
	g_assert_no_error(error);
	lc_database_close(db);

	clawt_daemon_start(fixture->daemon, &error);
	g_assert_no_error(error);
	clawt_store_writer_flush();
	g_signal_connect(fixture->daemon->bus, "event", G_CALLBACK(on_event),
	                 fixture);

	/* The rooms the replies are made in. */
	g_assert_nonnull(clawt_room_manager_get_direct(fixture->daemon->rooms,
		"user", "worker"));
	g_assert_nonnull(clawt_room_manager_get_direct(fixture->daemon->rooms,
		"chief", "worker"));
}

static void
fixture_teardown(Fixture *fixture)
{
	g_signal_handlers_disconnect_by_func(fixture->daemon->bus, on_event,
	                                     fixture);
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	while (g_main_context_iteration(fixture->context, FALSE))
		;
	g_clear_pointer(&fixture->context, g_main_context_unref);
	g_ptr_array_unref(fixture->costs);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->db_path);
	g_free(fixture->dir);
}

/* A task worker has started; its id. */
static gchar *
started(Fixture *fixture, const gchar *what)
{
	g_autoptr(GError) error = NULL;
	ClawtTask *task = clawt_task_manager_create(fixture->daemon->tasks,
		"user", "worker", what, NULL, &error);

	g_assert_no_error(error);
	g_assert_true(clawt_task_manager_start(fixture->daemon->tasks,
		clawt_task_get_id(task)));

	return g_strdup(clawt_task_get_id(task));
}

/* Now, in the seconds that libreclaw dates a row in. */
static gint64
now_seconds(void)
{
	return g_get_real_time() / G_USEC_PER_SEC;
}

/* libreclaw writes the row of a turn in @room that ended at @ended. */
static void
row_at(Fixture *fixture, const gchar *room, gint64 micros, gint64 ended)
{
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;

	g_assert_true(lc_database_open(db, fixture->db_path, &error));
	g_assert_true(lc_database_add_token_usage(db, "key", "clawtilla", room,
		"model", "model", 1, 1, micros, ended, &error));
	g_assert_no_error(error);
	lc_database_close(db);
}

/* The same of one that ended @ago seconds ago. */
static void
row(Fixture *fixture, const gchar *room, gint64 micros, gint64 ago)
{
	row_at(fixture, room, micros, now_seconds() - ago);
}

/* worker replies in @room about @task, and the drain that asks for lands. */
static void
reply(Fixture *fixture, const gchar *room, const gchar *task)
{
	g_signal_emit_by_name(clawt_daemon_get_link_server(fixture->daemon),
		"message", "worker", room, "Done.", task);
	clawt_store_writer_flush();
	while (g_main_context_iteration(fixture->context, FALSE))
		;
}

static gdouble
spent(Fixture *fixture, const gchar *task)
{
	return clawt_loop_guard_get_task_spend(fixture->daemon->guard, task);
}

static void
assert_cost(Fixture *fixture, guint index, const gchar *task,
            const gchar *micros)
{
	g_autofree gchar *expected = g_strconcat(task, " ", micros, NULL);

	g_assert_cmpuint(fixture->costs->len, >, index);
	g_assert_cmpstr(g_ptr_array_index(fixture->costs, index), ==, expected);
}

/*
 * The row turns up with the next task's: each is charged its own.  However
 * late it is written it is dated when its turn ended, before the reply; dated
 * now, on a busy machine it was a second younger than that, and the next
 * turn's.
 */
static void
test_a_late_row_is_its_own_turns(gconstpointer data)
{
	const gchar *second_room = data;
	gint64 ended;
	Fixture fixture = { 0 };
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	fixture_setup(&fixture);
	first = started(&fixture, "the dear one");
	second = started(&fixture, "the cheap one");

	ended = now_seconds();
	reply(&fixture, "dm:user:worker", first);
	g_assert_cmpfloat(spent(&fixture, first), ==, 0.0);

	row_at(&fixture, "dm:user:worker", 750000, ended);
	row(&fixture, second_room, 250000, 0);
	reply(&fixture, second_room, second);

	g_assert_cmpfloat(spent(&fixture, first), ==, 0.75);
	g_assert_cmpfloat(spent(&fixture, second), ==, 0.25);
	g_assert_cmpuint(fixture.costs->len, ==, 2);
	assert_cost(&fixture, 0, first, "750000");
	assert_cost(&fixture, 1, second, "250000");

	fixture_teardown(&fixture);
}

static gboolean
on_deadline(gpointer data)
{
	*(gboolean *)data = TRUE;

	return G_SOURCE_REMOVE;
}

/* And charged without the agent having to speak again. */
static void
test_a_late_row_is_looked_for(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *task = NULL;
	gboolean expired = FALSE;
	GSource *deadline = g_timeout_source_new_seconds(30);

	fixture_setup(&fixture);
	task = started(&fixture, "the only one");
	reply(&fixture, "dm:user:worker", task);
	row(&fixture, "dm:user:worker", 750000, 0);

	g_source_set_callback(deadline, on_deadline, &expired, NULL);
	g_source_attach(deadline, fixture.context);
	while (fixture.costs->len == 0 && !expired)
		g_main_context_iteration(fixture.context, TRUE);
	g_source_destroy(deadline);
	g_source_unref(deadline);

	g_assert_false(expired);
	g_assert_cmpfloat(spent(&fixture, task), ==, 0.75);
	assert_cost(&fixture, 0, task, "750000");

	fixture_teardown(&fixture);
}

/* A turn whose row is there before its reply, found by another room's. */
static void
test_a_row_ahead_of_its_reply(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *mine = NULL;
	g_autofree gchar *theirs = NULL;
	ClawtAgent *worker;

	fixture_setup(&fixture);
	mine = started(&fixture, "the one that replies");
	theirs = started(&fixture, "the one about to");
	worker = clawt_agent_manager_get(fixture.daemon->agents, "worker");
	clawt_agent_deliver_turn(worker, "dm:chief:worker", 1, TRUE, "chief",
	                         theirs);
	clawt_agent_note_typing(worker, "dm:chief:worker", TRUE);

	row(&fixture, "dm:user:worker", 250000, 0);
	row(&fixture, "dm:chief:worker", 750000, 0);
	reply(&fixture, "dm:user:worker", mine);

	g_assert_cmpfloat(spent(&fixture, mine), ==, 0.25);
	g_assert_cmpfloat(spent(&fixture, theirs), ==, 0.75);

	fixture_teardown(&fixture);
}

/* A row from a room nobody replied in is still charged, as it was. */
static void
test_a_row_of_no_known_room(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *task = NULL;

	fixture_setup(&fixture);
	task = started(&fixture, "with a helper");
	row(&fixture, "dm:user:worker", 500000, 0);
	row(&fixture, "somewhere-else", 250000, 0);
	reply(&fixture, "dm:user:worker", task);

	g_assert_cmpfloat(spent(&fixture, task), ==, 0.75);
	g_assert_cmpuint(fixture.costs->len, ==, 1);

	fixture_teardown(&fixture);
}

/* worker starts a turn in @room about @task, a while after the last one. */
static void
turn_begins(Fixture *fixture, const gchar *room, const gchar *task)
{
	ClawtAgent *worker = clawt_agent_manager_get(fixture->daemon->agents,
	                                             "worker");

	g_usleep(2 * G_USEC_PER_SEC + G_USEC_PER_SEC / 10);
	clawt_agent_deliver_turn(worker, room, 0, TRUE, "user", task);
	clawt_agent_note_typing(worker, room, TRUE);
}

/*
 * A turn's second row, written once the next turn is under way: it was
 * recorded before that turn began, so it is not that turn's.
 */
static void
test_a_late_second_row(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	ClawtAgent *worker;

	fixture_setup(&fixture);
	first = started(&fixture, "the dear one");
	second = started(&fixture, "the cheap one");
	worker = clawt_agent_manager_get(fixture.daemon->agents, "worker");

	row(&fixture, "dm:user:worker", 125000, 0);
	reply(&fixture, "dm:user:worker", first);

	/* Found while the next runs, by a reply in another room... */
	turn_begins(&fixture, "dm:user:worker", second);
	row(&fixture, "dm:user:worker", 250000, 2);
	reply(&fixture, "dm:chief:worker", NULL);
	g_assert_cmpfloat(spent(&fixture, first), ==, 0.375);

	/* ...and once that one has replied. */
	row(&fixture, "dm:user:worker", 500000, 2);
	row(&fixture, "dm:user:worker", 625000, 0);
	clawt_agent_note_typing(worker, "dm:user:worker", FALSE);
	reply(&fixture, "dm:user:worker", second);
	g_assert_cmpfloat(spent(&fixture, first), ==, 0.875);
	g_assert_cmpfloat(spent(&fixture, second), ==, 0.625);

	fixture_teardown(&fixture);
}

/* The clock goes back a minute; the turn before it wrote no row. */
static void
test_the_clock_goes_back(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;

	fixture_setup(&fixture);
	first = started(&fixture, "the one refused");
	second = started(&fixture, "the one after");

	reply(&fixture, "dm:user:worker", first);
	fixture.daemon->usage_clock_skew = -60;
	row(&fixture, "dm:user:worker", 750000, 60);
	reply(&fixture, "dm:user:worker", second);

	g_assert_cmpfloat(spent(&fixture, first), ==, 0.0);
	g_assert_cmpfloat(spent(&fixture, second), ==, 0.75);

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_data_func("/late-usage/same-room", "dm:user:worker",
	                     test_a_late_row_is_its_own_turns);
	g_test_add_data_func("/late-usage/other-room", "dm:chief:worker",
	                     test_a_late_row_is_its_own_turns);
	g_test_add_func("/late-usage/looked-for", test_a_late_row_is_looked_for);
	g_test_add_func("/late-usage/ahead", test_a_row_ahead_of_its_reply);
	g_test_add_func("/late-usage/unknown-room",
	                test_a_row_of_no_known_room);

	g_test_add_func("/late-usage/second-row", test_a_late_second_row);
	g_test_add_func("/late-usage/clock-back", test_the_clock_goes_back);

	return g_test_run();
}
