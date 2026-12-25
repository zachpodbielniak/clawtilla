/*
 * test-routine-save.c - A routine is judged whole, before it is saved
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * routine.add and routine.update used to save what the next load, or
 * `config validate`, called broken: a conditional routine with no `when`,
 * an `every` nobody can read, an `expires` that is no date.  Reported as
 * saved, and never run.  So:
 *
 *   - what the edit would leave is judged, not only the fields it names;
 *   - a file that loads today still loads, and a routine broken before the
 *     edit can still be renamed or switched off;
 *   - blank means not set, for every key;
 *   - a routine checked by `every` says so wherever routines are listed,
 *     and not "daily at 09:00";
 *   - a calendar window past the last date there is, is refused.
 *
 * Hermetic: a scratch daemon, no agent process, no network.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"

typedef struct {
	gchar        *dir;
	gchar        *config_path;
	ClawtDaemon  *daemon;
	GMainContext *context;
} Fixture;

static const gchar ROUTINES[] =
	"routines:\n"
	"  - id: morning\n"
	"    agent: chief\n"
	"    instructions: look\n"
	"    schedule: daily\n"
	"    at: \"08:00\"\n"
	"    enabled: false\n"
	"  - id: gate\n"
	"    agent: chief\n"
	"    instructions: look\n"
	"    kind: conditional\n"
	"    every: 30m\n"
	"    when:\n"
	"      kind: time_window\n"
	"      start: \"08:00\"\n"
	"      end: \"18:00\"\n"
	"      timezone: UTC\n"
	"      days: weekdays\n"
	"  - id: hollow\n"
	"    agent: chief\n"
	"    instructions: look\n"
	"    kind: conditional\n"
	"    every: 30m\n"
	"    at: ''\n"
	"    expires: ''\n"
	"  - id: bare\n"
	"    agent: chief\n"
	"    instructions: look\n"
	"    kind: conditional\n"
	"    schedule: daily\n"
	"  - id: leftover\n"
	"    agent: chief\n"
	"    instructions: look\n"
	"    schedule: daily\n"
	"    enabled: false\n"
	"    when:\n"
	"      kind: time_window\n"
	"      start: \"08:00\"\n"
	"      end: \"18:00\"\n"
	"      timezone: UTC\n"
	"      days: weekdays\n"
	"  - id: evening\n"
	"    agent: chief\n"
	"    instructions: look\n"
	"    schedule: daily\n"
	"    at: \"11:30pm\"\n"
	"    enabled: false\n";

static void
quiet(const gchar *domain, GLogLevelFlags level, const gchar *message,
      gpointer data)
{
	(void)data;

	/* load warnings about the routines above are what they are for */
	if ((level & G_LOG_LEVEL_MASK) <= G_LOG_LEVEL_CRITICAL)
		g_log_default_handler(domain, level, message, NULL);
}

static void
fixture_setup(Fixture *fixture)
{
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;

	/* a critical still ends the test; a warning is only a warning */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	g_log_set_default_handler(quiet, NULL);

	fixture->dir = g_dir_make_tmp("clawt-rsave-XXXXXX", NULL);
	fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
	                                        NULL);
	yaml = g_strdup_printf(
		"daemon:\n"
		"  tailscale: false\n"
		"  state_dir: \"%s/state\"\n"
		"  socket: \"%s/daemon.sock\"\n"
		"  automation_dir: \"%s/pods\"\n"
		"secrets:\n  dir: \"%s/secrets\"\n"
		"skills:\n  dir: \"%s/skills\"\n"
		"defaults:\n  autostart: false\n  workspace_root: \"%s/agents\"\n"
		"agents:\n"
		"  - id: chief\n    computer:\n      type: none\n"
		"%s",
		fixture->dir, fixture->dir, fixture->dir, fixture->dir,
		fixture->dir, fixture->dir, ROUTINES);
	g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, NULL));

	fixture->context = g_main_context_new();
	g_main_context_push_thread_default(fixture->context);
	fixture->daemon = clawt_daemon_new(fixture->config_path,
	                                   fixture->context);
	g_assert_true(clawt_daemon_start(fixture->daemon, &error));
	g_assert_no_error(error);
}

static void
fixture_teardown(Fixture *fixture)
{
	clawt_daemon_stop(fixture->daemon);
	clawt_test_daemon_stopped();
	g_clear_object(&fixture->daemon);

	while (g_main_context_iteration(fixture->context, FALSE))
		;

	g_main_context_pop_thread_default(fixture->context);
	g_clear_pointer(&fixture->context, g_main_context_unref);
	clawt_test_remove_tree(fixture->dir);
	g_clear_pointer(&fixture->dir, g_free);
	g_clear_pointer(&fixture->config_path, g_free);
}

static JsonNode *
ask(Fixture *fixture, const gchar *kind, const gchar *payload_json)
{
	g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t1");
	g_autoptr(JsonNode) payload = json_from_string(payload_json, NULL);

	g_assert_nonnull(payload);
	clawt_ipc_frame_set_payload(frame, json_node_copy(payload));

	return clawt_daemon_handle_request(fixture->daemon, frame);
}

static void
assert_done(Fixture *fixture, const gchar *kind, const gchar *payload_json)
{
	g_autoptr(JsonNode) reply = ask(fixture, kind, payload_json);

	if (clawt_ipc_frame_is_error(reply)) {
		g_autofree gchar *text = json_to_string(reply, FALSE);

		g_error("%s %s: %s", kind, payload_json, text);
	}
}

/* Refused, saying @needle, with the file as it was. */
static void
assert_refused(Fixture *fixture, const gchar *kind, const gchar *payload_json,
               const gchar *needle)
{
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(JsonNode) reply = NULL;

	g_assert_true(g_file_get_contents(fixture->config_path, &before, NULL,
	                                  NULL));
	reply = ask(fixture, kind, payload_json);
	text = json_to_string(reply, FALSE);
	g_test_message("%s: %s", payload_json, text);
	g_assert_true(clawt_ipc_frame_is_error(reply));
	g_assert_nonnull(strstr(text, needle));
	g_assert_true(g_file_get_contents(fixture->config_path, &after, NULL,
	                                  NULL));
	g_assert_cmpstr(after, ==, before);
}

static ClawtRoutine *
routine(Fixture *fixture, const gchar *id)
{
	ClawtRoutine *found = clawt_config_get_routine(
		clawt_daemon_get_config(fixture->daemon), id);

	g_assert_nonnull(found);

	return found;
}

/* Member @id of an array of objects, or NULL. */
static JsonObject *
entry_of(JsonArray *array, const gchar *id)
{
	guint i;

	for (i = 0; i < json_array_get_length(array); i++) {
		JsonObject *entry = json_array_get_object_element(array, i);

		if (g_strcmp0(json_object_get_string_member_with_default(entry, "id",
		                                                         NULL),
		              id) == 0)
			return entry;
	}

	return NULL;
}

static void
test_what_cannot_run_is_refused(void)
{
	static const struct {
		const gchar *payload;
		const gchar *needle;
	} bad[] = {
		{ "{\"id\":\"morning\",\"kind\":\"conditional\"}", "when" },
		{ "{\"id\":\"gate\",\"when\":null}", "when" },
		{ "{\"id\":\"gate\",\"when\":\"yes\"}", "object" },
		{ "{\"id\":\"gate\",\"every\":\"often\"}", "every" },
		{ "{\"id\":\"gate\",\"every\":\"inf\"}", "every" },
		{ "{\"id\":\"gate\",\"cooldown\":\"nan\"}", "cooldown" },
		{ "{\"id\":\"gate\",\"expires\":\"someday\"}", "expires" },
		{ "{\"id\":\"morning\",\"at\":\"11:30pm\"}", "11:30pm" },
		{ "{\"id\":\"morning\",\"at\":900}", "text" },
		{ "{\"id\":\"morning\",\"schedule\":\"custom\"}", "cron" },
		{ "{\"id\":\"morning\",\"agent\":\"\"}", "agent" },
		{ "{\"id\":\"morning\",\"instructions\":null}", "instructions" },
		/* broken before, and not to be switched on as it is */
		{ "{\"id\":\"evening\",\"enabled\":true}", "11:30pm" }
	};
	Fixture fixture = { 0 };
	gsize i;

	fixture_setup(&fixture);

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
		assert_refused(&fixture, "routine.update", bad[i].payload,
		               bad[i].needle);

	assert_refused(&fixture, "routine.add",
	               "{\"id\":\"new\",\"agent\":\"chief\","
	               "\"instructions\":\"look\",\"kind\":\"conditional\","
	               "\"every\":\"1h\"}", "when");
	g_assert_null(clawt_config_get_routine(
		clawt_daemon_get_config(fixture.daemon), "new"));

	fixture_teardown(&fixture);
}

/* A broken one may be turned off, and mended. */
static void
test_a_broken_one_can_be_dealt_with(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture);

	/*
	 * A form sends every field, blank where the file is.  First, because a
	 * save writes the blank ones out of the file.
	 */
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"hollow\",\"enabled\":false,"
	            "\"kind\":\"conditional\",\"schedule\":\"daily\","
	            "\"at\":\"\",\"expires\":\"\",\"cooldown\":\"\","
	            "\"max_runs_per_day\":0}");
	g_assert_false(clawt_routine_get_boolean(routine(&fixture, "hollow"),
	                                         "enabled"));

	/* the start-failure guard turns one off with just this */
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"bare\",\"enabled\":false}");
	g_assert_false(clawt_routine_get_boolean(routine(&fixture, "bare"),
	                                         "enabled"));
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"evening\",\"instructions\":\"look hard\","
	            "\"at\":\"11:30pm\"}");
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"evening\",\"at\":\"23:30\",\"enabled\":true}");

	/* a sound one takes a change to what is judged, and stays on */
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"gate\",\"every\":\"15m\",\"cooldown\":\"1h\","
	            "\"enabled\":true}");
	g_assert_cmpint(clawt_routine_get_interval(routine(&fixture, "gate")),
	                ==, 15 * 60);

	/* made simple, it has no condition left behind */
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"gate\",\"kind\":\"simple\"}");
	{
		g_autoptr(JsonNode) when = clawt_routine_get_json(
			routine(&fixture, "gate"), "when");

		g_assert_null(when);
	}

	fixture_teardown(&fixture);
}

/*
 * Making a routine simple used to leave its `when` in the file.  It runs
 * on its schedule all the same, so it can still be edited and switched on,
 * and the condition stays: the file may only have forgotten `kind`.
 */
static void
test_a_leftover_condition_is_no_obstacle(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) when = NULL;

	fixture_setup(&fixture);
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"leftover\",\"at\":\"07:00\",\"enabled\":true}");
	when = clawt_routine_get_json(routine(&fixture, "leftover"), "when");
	g_assert_nonnull(when);

	/* a new one is still refused, and so is a time that is none */
	assert_refused(&fixture, "routine.update",
	               "{\"id\":\"leftover\",\"at\":\"7am\"}", "7am");
	assert_refused(&fixture, "routine.update",
	               "{\"id\":\"morning\",\"when\":{\"kind\":\"time_window\","
	               "\"start\":\"08:00\",\"end\":\"18:00\","
	               "\"timezone\":\"UTC\",\"days\":\"weekdays\"}}",
	               "conditional");
	fixture_teardown(&fixture);
}

/* How many of @config's load warnings hold @needle. */
static guint
warned(ClawtConfig *config, const gchar *needle)
{
	GPtrArray *warnings = clawt_config_get_warnings(config);
	guint found = 0;
	guint i;

	for (i = 0; i < warnings->len; i++)
		if (strstr(g_ptr_array_index(warnings, i), needle) != NULL) {
			g_test_message("%s", (gchar *)g_ptr_array_index(warnings, i));
			found++;
		}

	return found;
}

/* One fault, one warning; and none about a schedule nothing reads. */
static void
test_a_fault_is_said_once(void)
{
	static const gchar WHEN[] =
		"    when:\n      kind: time_window\n"
		"      start: \"08:00\"\n      end: \"18:00\"\n"
		"      timezone: UTC\n      days: weekdays\n";
	g_autofree gchar *yaml = g_strdup_printf(
		"agents:\n  - id: chief\n"
		"routines:\n"
		"  - id: often\n    agent: chief\n    instructions: look\n"
		"    kind: conditional\n    every: 5m\n    at: noonish\n%s"
		"  - id: badly\n    agent: chief\n    instructions: look\n"
		"    kind: conditional\n    at: noonish\n%s",
		WHEN, WHEN);
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;

	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(warned(config, "often"), ==, 0);
	g_assert_cmpuint(warned(config, "badly"), ==, 1);
}

/* A web form sends every field, the empty ones too. */
static void
test_blank_is_not_set(void)
{
	Fixture fixture = { 0 };
	g_autofree gchar *line = NULL;
	g_autofree gchar *file = NULL;
	g_autoptr(ClawtConfig) again = NULL;
	g_autoptr(GError) error = NULL;

	fixture_setup(&fixture);
	assert_done(&fixture, "routine.remove", "{\"id\":\"hollow\"}");
	assert_done(&fixture, "routine.remove", "{\"id\":\"evening\"}");
	assert_done(&fixture, "routine.remove", "{\"id\":\"bare\"}");
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"morning\",\"at\":\"\",\"expires\":\"\","
	            "\"every\":\"\",\"cooldown\":\"\",\"cron\":\"\"}");

	line = clawt_routine_get_cron(routine(&fixture, "morning"), &error);
	g_assert_no_error(error);
	g_assert_cmpstr(line, ==, "0 9 * * *");

	g_assert_true(g_file_get_contents(fixture.config_path, &file, NULL,
	                                  NULL));
	g_assert_null(strstr(file, "expires"));

	/* a number is taken off the same way, by a null */
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"gate\",\"max_runs_per_day\":4,"
	            "\"error_limit\":7}");
	assert_done(&fixture, "routine.update",
	            "{\"id\":\"gate\",\"max_runs_per_day\":null,"
	            "\"error_limit\":null}");
	g_clear_pointer(&file, g_free);
	g_assert_true(g_file_get_contents(fixture.config_path, &file, NULL,
	                                  NULL));
	g_assert_null(strstr(file, "max_runs_per_day"));
	g_assert_null(strstr(file, "error_limit"));

	/* and one a client saved blank before still validates */
	again = clawt_config_load_from_string(
		"agents:\n  - id: chief\n"
		"routines:\n"
		"  - id: old\n    agent: chief\n    instructions: look\n"
		"    schedule: daily\n    at: ''\n    expires: ''\n", &error);
	g_assert_no_error(error);
	clawt_config_validate(again, &error);
	g_assert_no_error(error);

	fixture_teardown(&fixture);
}

/* What the file already says: it loads, runs as it did, and is warned of. */
static void
test_an_old_file_still_loads(void)
{
	Fixture fixture = { 0 };
	GPtrArray *warnings;
	g_autofree gchar *line = NULL;
	gboolean hollow = FALSE;
	gboolean evening = FALSE;
	guint i;

	fixture_setup(&fixture);

	line = clawt_routine_get_cron(routine(&fixture, "evening"), NULL);
	g_assert_cmpstr(line, ==, "30 11 * * *");

	warnings = clawt_config_get_warnings(
		clawt_daemon_get_config(fixture.daemon));

	for (i = 0; i < warnings->len; i++) {
		const gchar *said = g_ptr_array_index(warnings, i);

		hollow = hollow || strstr(said, "hollow") != NULL;
		evening = evening || strstr(said, "11:30pm") != NULL;
	}

	g_assert_true(hollow);
	g_assert_true(evening);

	fixture_teardown(&fixture);
}

/* One checked every half hour is not "daily, next at 09:00". */
static void
test_every_is_listed_as_what_it_is(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) list = NULL;
	g_autoptr(JsonNode) calendar = NULL;
	g_autoptr(JsonNode) upcoming = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) next = NULL;
	g_autofree gchar *text = NULL;
	JsonObject *gate;

	fixture_setup(&fixture);

	list = ask(&fixture, "routine.list", "{}");
	gate = entry_of(json_object_get_array_member(
		clawt_ipc_frame_get_payload(list), "routines"), "gate");
	g_assert_nonnull(gate);
	g_assert_false(json_object_has_member(gate, "expression"));

	/* never checked: the next tick, not tomorrow morning */
	now = g_date_time_new_now_local();
	g_assert_true(json_object_has_member(gate, "next_run"));
	next = g_date_time_new_from_iso8601(
		json_object_get_string_member(gate, "next_run"), NULL);
	g_assert_nonnull(next);
	g_assert_cmpint(ABS(g_date_time_difference(next, now)), <,
	                2 * G_TIME_SPAN_MINUTE);

	calendar = ask(&fixture, "routine.occurrences",
	               "{\"from\":\"2026-06-01\",\"to\":\"2026-06-08\"}");
	g_assert_false(clawt_ipc_frame_is_error(calendar));
	gate = entry_of(json_object_get_array_member(
		clawt_ipc_frame_get_payload(calendar), "unscheduled"), "gate");
	g_assert_nonnull(gate);
	g_assert_cmpstr(json_object_get_string_member(gate, "source"), ==,
	                "routine");
	g_assert_cmpint(json_object_get_int_member(gate, "interval_seconds"), ==,
	                1800);
	g_assert_null(entry_of(json_object_get_array_member(
		clawt_ipc_frame_get_payload(calendar), "routines"), "gate"));

	upcoming = ask(&fixture, "routine.upcoming", "{\"limit\":20}");
	text = json_to_string(upcoming, FALSE);
	g_assert_false(clawt_ipc_frame_is_error(upcoming));
	g_assert_null(strstr(text, "gate"));

	fixture_teardown(&fixture);
}

/*
 * A file may hold a conditional routine with nothing to check.  It never
 * runs, and it was listed with the next time of its schedule.
 */
static void
test_what_never_runs_has_no_next_run(void)
{
	Fixture fixture = { 0 };
	g_autoptr(JsonNode) list = NULL;
	g_autoptr(JsonNode) calendar = NULL;
	g_autoptr(JsonNode) upcoming = NULL;
	g_autofree gchar *runs = NULL;
	g_autofree gchar *text = NULL;
	JsonObject *bare;

	fixture_setup(&fixture);

	list = ask(&fixture, "routine.list", "{}");
	bare = entry_of(json_object_get_array_member(
		clawt_ipc_frame_get_payload(list), "routines"), "bare");
	g_assert_nonnull(bare);
	g_assert_false(json_object_has_member(bare, "next_run"));
	g_assert_nonnull(strstr(json_object_get_string_member(bare, "problem"),
	                        "when"));

	calendar = ask(&fixture, "routine.occurrences",
	               "{\"from\":\"2126-06-01\",\"to\":\"2126-06-08\"}");
	bare = entry_of(json_object_get_array_member(
		clawt_ipc_frame_get_payload(calendar), "routines"), "bare");
	g_assert_nonnull(bare);
	g_assert_true(json_object_has_member(bare, "problem"));
	{
		JsonNode *node = json_object_get_member(
			clawt_ipc_frame_get_payload(calendar), "occurrences");

		runs = json_to_string(node, FALSE);
		g_assert_null(strstr(runs, "bare"));
	}

	upcoming = ask(&fixture, "routine.upcoming", "{\"limit\":20}");
	text = json_to_string(upcoming, FALSE);
	g_assert_null(strstr(text, "bare"));

	fixture_teardown(&fixture);
}

/* The last date there is has no day after it (VENTURE #1022). */
static void
test_a_window_past_the_last_date_is_refused(void)
{
	Fixture fixture = { 0 };

	fixture_setup(&fixture);

	assert_refused(&fixture, "routine.occurrences",
	               "{\"from\":\"9999-12-31\"}", "9999-12-31");
	assert_refused(&fixture, "routine.occurrences",
	               "{\"from\":\"9999-12-27\"}", "9999-12-31");
	assert_done(&fixture, "routine.occurrences",
	            "{\"from\":\"2026-06-01\",\"to\":\"2026-06-02\"}");

	/* at either end of the calendar: an answer or a refusal, no critical */
	{
		static const gchar *const edges[] = {
			"{\"from\":\"9999-12-30\",\"to\":\"9999-12-31\"}",
			"{\"from\":\"9999-12-24\"}",
			"{\"from\":\"9999-12-31T00:00:00-14:00\","
			"\"to\":\"9999-12-31T23:59:59-14:00\"}",
			"{\"from\":\"9999-12-25T00:00:00+14:00\",\"collapse\":true,"
			"\"to\":\"9999-12-31T23:59:59Z\"}",
			"{\"from\":\"0001-01-01\"}",
			"{\"from\":\"0001-01-01T00:00:00+14:00\","
			"\"to\":\"0001-01-02T00:00:00Z\"}",
			"{\"to\":\"0001-01-02\"}"
		};
		gsize i;

		for (i = 0; i < G_N_ELEMENTS(edges); i++) {
			g_autoptr(JsonNode) reply = ask(
				&fixture, "routine.occurrences", edges[i]);

			g_assert_nonnull(reply);
		}
	}

	fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/routine-save/what-cannot-run",
	                test_what_cannot_run_is_refused);
	g_test_add_func("/routine-save/a-broken-one",
	                test_a_broken_one_can_be_dealt_with);
	g_test_add_func("/routine-save/blank-is-not-set", test_blank_is_not_set);
	g_test_add_func("/routine-save/a-leftover-condition",
	                test_a_leftover_condition_is_no_obstacle);
	g_test_add_func("/routine-save/said-once", test_a_fault_is_said_once);
	g_test_add_func("/routine-save/never-runs",
	                test_what_never_runs_has_no_next_run);
	g_test_add_func("/routine-save/an-old-file", test_an_old_file_still_loads);
	g_test_add_func("/routine-save/every-is-listed",
	                test_every_is_listed_as_what_it_is);
	g_test_add_func("/routine-save/past-the-last-date",
	                test_a_window_past_the_last_date_is_refused);

	return g_test_run();
}
