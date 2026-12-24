/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

typedef struct {
	gchar        *dir;
	GMainContext *context;
	ClawtDaemon  *daemon;
	gint64        now_us;
	gint64        first_slot;
} Fixture;

static gint64
fixture_clock(
	gpointer user_data
){
	Fixture *fixture = user_data;

	return fixture->now_us;
}

static void
drain(
	Fixture *fixture
){
	while (g_main_context_iteration(fixture->context, FALSE))
		;
}

static void
fixture_setup(
	Fixture *fixture
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) hour = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	fixture->dir = g_dir_make_tmp("clawt-routine-hold-XXXXXX", NULL);
	g_assert_nonnull(fixture->dir);
	path = g_build_filename(fixture->dir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n"
		"orchestration:\n  cycle_seconds: 0\n"
		"agents:\n"
		"  - id: worker\n"
		"    runtime:\n      autostart: false\n"
		"  - id: bystander\n"
		"    runtime:\n      autostart: false\n"
		"routines:\n"
		"  - id: hourly\n"
		"    agent: worker\n"
		"    instructions: \"Check the backups.\"\n"
		"    schedule: custom\n"
		"    cron: \"0 * * * *\"\n",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir);
	g_assert_true(g_file_set_contents(path, yaml, -1, &error));

	fixture->context = g_main_context_new();
	fixture->daemon = clawt_daemon_new(path, fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, NULL));

	now = g_date_time_new_now_local();
	hour = g_date_time_new_local(g_date_time_get_year(now),
	                             g_date_time_get_month(now),
	                             g_date_time_get_day_of_month(now),
	                             g_date_time_get_hour(now), 0, 0);
	fixture->first_slot = g_date_time_to_unix(hour) + 3600;
	fixture->now_us = g_date_time_to_unix(now) * G_USEC_PER_SEC;
	clawt_routine_runner_set_clock(fixture->daemon->routines, fixture_clock,
	                               fixture);
}

static void
fixture_teardown(
	Fixture *fixture
){
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);
	drain(fixture);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
}

static void
request(
	Fixture     *fixture,
	const gchar *kind,
	const gchar *payload_json
){
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) reply = NULL;

	g_assert_true(json_parser_load_from_data(parser, payload_json, -1, NULL));
	clawt_ipc_frame_set_payload(frame,
	                            json_node_copy(json_parser_get_root(parser)));
	reply = clawt_daemon_handle_request(fixture->daemon, frame);
	g_assert_nonnull(reply);
	g_assert_false(clawt_ipc_frame_is_error(reply));
}

static void
tick_at_slot(
	Fixture *fixture,
	guint    n
){
	fixture->now_us = (fixture->first_slot + (gint64)n * 3600 + 30) *
	                  G_USEC_PER_SEC;
	clawt_routine_runner_tick(fixture->daemon->routines);
	drain(fixture);
}

static guint
queued(
	Fixture *fixture
){
	ClawtAgent *agent = clawt_agent_manager_get(fixture->daemon->agents,
	                                            "worker");

	g_assert_nonnull(agent);

	return clawt_mailbox_depth(clawt_agent_get_mailbox(agent));
}

static guint
history_count(
	Fixture         *fixture,
	ClawtRunOutcome  outcome
){
	g_autoptr(GPtrArray) history = clawt_routine_runner_get_history(
		fixture->daemon->routines, "hourly", fixture->first_slot,
		fixture->first_slot + 4 * 3600);
	guint count = 0;
	guint i;

	for (i = 0; history != NULL && i < history->len; i++) {
		ClawtRunEntry *entry = g_ptr_array_index(history, i);

		if (entry->outcome == outcome)
			count++;
	}

	return count;
}

static void
held_across_three_slots(
	const gchar *pause,
	const gchar *resume
){
	Fixture fixture = { 0 };
	g_autoptr(GPtrArray) history = NULL;
	ClawtRunEntry *last;

	fixture_setup(&fixture);

	request(&fixture, "control.pause", pause);
	tick_at_slot(&fixture, 0);
	tick_at_slot(&fixture, 1);
	tick_at_slot(&fixture, 2);
	g_assert_cmpuint(queued(&fixture), ==, 0);

	request(&fixture, "control.resume", resume);
	tick_at_slot(&fixture, 2);
	g_assert_cmpuint(queued(&fixture), ==, 1);

	g_assert_cmpuint(history_count(&fixture, CLAWT_RUN_OUTCOME_STARTED), ==,
	                 1);
	g_assert_cmpuint(history_count(&fixture, CLAWT_RUN_OUTCOME_CAUGHT_UP),
	                 ==, 2);

	history = clawt_routine_runner_get_history(
		fixture.daemon->routines, "hourly", fixture.first_slot,
		fixture.first_slot + 4 * 3600);
	last = g_ptr_array_index(history, history->len - 1);
	g_assert_cmpint(last->outcome, ==, CLAWT_RUN_OUTCOME_STARTED);
	g_assert_cmpint(last->slot, ==, fixture.first_slot + 2 * 3600);

	tick_at_slot(&fixture, 2);
	g_assert_cmpuint(queued(&fixture), ==, 1);

	fixture_teardown(&fixture);
}

static void
test_one_agent_held(void)
{
	held_across_three_slots("{\"agent\":\"worker\"}", "{\"agent\":\"worker\"}");
}

static void
test_the_fleet_held(void)
{
	held_across_three_slots("{}", "{}");
}

static void
test_not_held_runs_every_slot(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture);

	request(&fixture, "control.pause", "{\"agent\":\"bystander\"}");
	tick_at_slot(&fixture, 0);
	g_assert_cmpuint(queued(&fixture), ==, 1);
	tick_at_slot(&fixture, 1);
	g_assert_cmpuint(queued(&fixture), ==, 2);
	tick_at_slot(&fixture, 2);
	g_assert_cmpuint(queued(&fixture), ==, 3);

	tick_at_slot(&fixture, 2);
	g_assert_cmpuint(queued(&fixture), ==, 3);

	g_assert_cmpuint(history_count(&fixture, CLAWT_RUN_OUTCOME_STARTED), ==,
	                 3);
	g_assert_cmpuint(history_count(&fixture, CLAWT_RUN_OUTCOME_CAUGHT_UP),
	                 ==, 0);
	g_assert_cmpuint(history_count(&fixture, CLAWT_RUN_OUTCOME_MISSED), ==,
	                 0);

	fixture_teardown(&fixture);
}

/*
 * A tick that comes late still finds the first run.  The look back for a
 * routine added while the daemon runs was a minute before the tick, so a
 * machine asleep over 09:00 lost it (#1002).  One added after its time is
 * still not run for it.
 */
static void
test_a_late_tick_finds_the_first_run(void)
{
	Fixture fixture = { 0 };
	ClawtMailbox *mailbox;

	fixture_setup(&fixture);
	mailbox = clawt_agent_get_mailbox(clawt_agent_manager_get(
		fixture.daemon->agents, "bystander"));

	fixture.now_us = (fixture.first_slot - 600) * G_USEC_PER_SEC;
	request(&fixture, "routine.add",
	        "{\"id\":\"fresh\",\"agent\":\"bystander\","
	        "\"instructions\":\"Look.\",\"schedule\":\"custom\","
	        "\"cron\":\"0 * * * *\"}");
	clawt_routine_runner_tick(fixture.daemon->routines);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 0);
	fixture.now_us = (fixture.first_slot + 600) * G_USEC_PER_SEC;
	clawt_routine_runner_tick(fixture.daemon->routines);
	drain(&fixture);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	request(&fixture, "routine.add",
	        "{\"id\":\"late\",\"agent\":\"bystander\","
	        "\"instructions\":\"Look.\",\"schedule\":\"custom\","
	        "\"cron\":\"0 * * * *\"}");
	clawt_routine_runner_tick(fixture.daemon->routines);
	drain(&fixture);
	g_assert_cmpuint(clawt_mailbox_depth(mailbox), ==, 1);

	fixture_teardown(&fixture);
}

/*
 * A routine added under a removed one's id has never run.  The removed
 * one's last run was kept, so the new one ran at once as if it had missed
 * its time, and showed runs it never made (#1002).
 */
static void
test_a_reused_id_starts_afresh(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture);

	tick_at_slot(&fixture, 0);
	g_assert_cmpuint(queued(&fixture), ==, 1);

	request(&fixture, "routine.remove", "{\"id\":\"hourly\"}");
	g_assert_cmpuint(history_count(&fixture, CLAWT_RUN_OUTCOME_STARTED), ==,
	                 0);

	/* Added after two of its times: neither was this one's to miss. */
	fixture.now_us = (fixture.first_slot + 2 * 3600 + 1800) *
	                 G_USEC_PER_SEC;
	request(&fixture, "routine.add",
	        "{\"id\":\"hourly\",\"agent\":\"worker\","
	        "\"instructions\":\"Another.\",\"schedule\":\"custom\","
	        "\"cron\":\"0 * * * *\"}");

	clawt_routine_runner_tick(fixture.daemon->routines);
	drain(&fixture);
	g_assert_cmpuint(queued(&fixture), ==, 1);

	tick_at_slot(&fixture, 3);
	g_assert_cmpuint(queued(&fixture), ==, 2);

	fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/routine-hold/one-agent-held-runs-once",
	                test_one_agent_held);
	g_test_add_func("/routine-hold/fleet-held-runs-once",
	                test_the_fleet_held);
	g_test_add_func("/routine-hold/not-held-runs-every-slot",
	                test_not_held_runs_every_slot);

	g_test_add_func("/routine-hold/late-tick-finds-the-first-run",
	                test_a_late_tick_finds_the_first_run);
	g_test_add_func("/routine-hold/reused-id-starts-afresh",
	                test_a_reused_id_starts_afresh);

	return g_test_run();
}
