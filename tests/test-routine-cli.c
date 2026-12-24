/*
 * test-routine-cli.c - Conditional routine arguments and their text
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The CLI is a binary. The payload builder and the formatters live in
 * clients/cli/routine.c so this can call them with no daemon: flags
 * become the IPC object, and a fixture reply becomes the lines the
 * operator reads.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "../clients/cli/routine.c"

/* The IPC object. Transfer full. */
static JsonNode *
payload_of(gint argc, gchar **argv, const gchar **method)
{
	g_autoptr(GError) error = NULL;
	JsonNode *node = NULL;
	gint status;

	status = clawt_cli_routine_change_payload(argc, argv, &node, method,
	                                          &error);
	g_assert_cmpint(status, ==, CLAWT_CLI_ROUTINE_OK);
	g_assert_no_error(error);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(node));

	return node;
}

static void
test_flags_become_the_conditional_payload(void)
{
	gchar *argv[] = {
		"clawtilla", "routine", "add", "gate",
		"--agent", "researcher",
		"--conditional",
		"--every", "10m",
		"--when", "kind: command\ncommand: echo\n",
		"--instructions", "Look",
		"--fire", "while_true",
		"--cooldown", "1h",
		"--max-runs-per-day", "3",
		"--once",
		"--expires", "2026-12-01",
		NULL
	};
	const gchar *method = NULL;
	g_autoptr(JsonNode) node = NULL;
	JsonObject *payload;
	JsonObject *when;

	node = payload_of(G_N_ELEMENTS(argv) - 1, argv, &method);
	payload = json_node_get_object(node);
	g_assert_cmpstr(method, ==, "routine.add");
	g_assert_cmpstr(json_object_get_string_member(payload, "id"), ==, "gate");
	g_assert_cmpstr(json_object_get_string_member(payload, "agent"), ==,
	                "researcher");
	g_assert_cmpstr(json_object_get_string_member(payload, "kind"), ==,
	                "conditional");
	g_assert_cmpstr(json_object_get_string_member(payload, "every"), ==, "10m");
	g_assert_cmpstr(json_object_get_string_member(payload, "instructions"), ==,
	                "Look");
	g_assert_cmpstr(json_object_get_string_member(payload, "fire"), ==,
	                "while_true");
	g_assert_cmpstr(json_object_get_string_member(payload, "cooldown"), ==,
	                "1h");
	g_assert_cmpint(json_object_get_int_member(payload, "max_runs_per_day"),
	                ==, 3);
	g_assert_true(json_object_get_boolean_member(payload, "once"));
	g_assert_cmpstr(json_object_get_string_member(payload, "expires"), ==,
	                "2026-12-01");

	when = json_object_get_object_member(payload, "when");
	g_assert_nonnull(when);
	g_assert_cmpstr(json_object_get_string_member(when, "kind"), ==, "command");
	g_assert_cmpstr(json_object_get_string_member(when, "command"), ==, "echo");
}

static void
test_json_when_and_the_old_key_value_form(void)
{
	gchar *modern[] = {
		"clawtilla", "routine", "add", "gate",
		"--agent", "researcher",
		"--every", "30m",
		"--when", "{\"kind\":\"command\",\"command\":\"true\"}",
		"--instructions", "Look",
		NULL
	};
	gchar *legacy[] = {
		"clawtilla", "routine", "add", "standup", "chief",
		"schedule=weekdays", "at=09:00", "instructions=Summarise.",
		NULL
	};
	const gchar *method = NULL;
	g_autoptr(JsonNode) modern_node = NULL;
	g_autoptr(JsonNode) legacy_node = NULL;
	JsonObject *payload;
	JsonObject *when;

	modern_node = payload_of(G_N_ELEMENTS(modern) - 1, modern, &method);
	payload = json_node_get_object(modern_node);
	g_assert_cmpstr(json_object_get_string_member(payload, "kind"), ==,
	                "conditional");
	when = json_object_get_object_member(payload, "when");
	g_assert_cmpstr(json_object_get_string_member(when, "command"), ==, "true");

	legacy_node = payload_of(G_N_ELEMENTS(legacy) - 1, legacy, &method);
	payload = json_node_get_object(legacy_node);
	g_assert_cmpstr(method, ==, "routine.add");
	g_assert_cmpstr(json_object_get_string_member(payload, "id"), ==, "standup");
	g_assert_cmpstr(json_object_get_string_member(payload, "agent"), ==,
	                "chief");
	g_assert_cmpstr(json_object_get_string_member(payload, "schedule"), ==,
	                "weekdays");
	g_assert_cmpstr(json_object_get_string_member(payload, "at"), ==, "09:00");
	g_assert_cmpstr(json_object_get_string_member(payload, "instructions"), ==,
	                "Summarise.");
	g_assert_false(json_object_has_member(payload, "kind"));
	g_assert_false(json_object_has_member(payload, "when"));
}

static void
test_a_bad_regex_names_its_path(void)
{
	gchar *argv[] = {
		"clawtilla", "routine", "add", "gate",
		"--agent", "researcher",
		"--conditional",
		"--when", "kind: command\ncommand: echo\nstdout_matches: \"[\"\n",
		"--instructions", "Look",
		NULL
	};
	g_autoptr(GError) error = NULL;
	JsonNode *node = NULL;
	const gchar *method = NULL;
	gint status;

	status = clawt_cli_routine_change_payload(G_N_ELEMENTS(argv) - 1, argv,
	                                          &node, &method, &error);
	g_assert_cmpint(status, ==, -1);
	g_assert_null(node);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "when.stdout_matches"));
}

static void
test_a_file_is_overridden_by_flags(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-routine-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "routine.yaml", NULL);
	g_autofree gchar *argv_file = NULL;
	gchar *argv[12];
	const gchar *method = NULL;
	g_autoptr(JsonNode) node = NULL;
	JsonObject *payload;
	const gchar *yaml =
		"id: fromfile\n"
		"agent: scribe\n"
		"kind: conditional\n"
		"every: 30m\n"
		"instructions: From the file\n"
		"when:\n"
		"  kind: command\n"
		"  command: echo\n";

	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
	argv_file = g_strdup(path);
	argv[0] = "clawtilla";
	argv[1] = "routine";
	argv[2] = "add";
	argv[3] = "gate";
	argv[4] = "--agent";
	argv[5] = "researcher";
	argv[6] = "--file";
	argv[7] = argv_file;
	argv[8] = "--every";
	argv[9] = "10m";
	argv[10] = NULL;

	node = payload_of(10, argv, &method);
	payload = json_node_get_object(node);
	g_assert_cmpstr(json_object_get_string_member(payload, "id"), ==, "gate");
	g_assert_cmpstr(json_object_get_string_member(payload, "agent"), ==,
	                "researcher");
	g_assert_cmpstr(json_object_get_string_member(payload, "every"), ==, "10m");
	g_assert_cmpstr(json_object_get_string_member(payload, "instructions"), ==,
	                "From the file");
	g_assert_cmpstr(json_object_get_string_member(payload, "kind"), ==,
	                "conditional");
	g_assert_nonnull(json_object_get_object_member(payload, "when"));

	g_unlink(path);
	g_rmdir(dir);
}

/*
 * A number where the id belongs is refused, not dereferenced (VENTURE
 * #829): `id: 2024` in a file is a YAML integer, and reading it as a
 * string gave NULL, which the check indexed.
 */
static void
test_a_numeric_id_in_a_file_is_refused(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-routine-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "routine.yaml", NULL);
	g_autofree gchar *agent_path = g_build_filename(dir, "agent.yaml", NULL);
	g_autoptr(GError) error = NULL;
	JsonNode *node = NULL;
	const gchar *method = NULL;
	gchar *argv[] = { "clawtilla", "routine", "add", "--file", NULL, NULL };
	gint status;

	g_assert_true(g_file_set_contents(path,
	                                  "id: 2024\n"
	                                  "agent: scribe\n"
	                                  "every: 30m\n"
	                                  "instructions: Look\n", -1, NULL));
	argv[4] = path;

	status = clawt_cli_routine_change_payload(G_N_ELEMENTS(argv) - 1, argv,
	                                          &node, &method, &error);
	g_assert_cmpint(status, ==, -1);
	g_assert_null(node);
	g_assert_nonnull(strstr(error->message, "id must be text"));
	g_clear_error(&error);

	g_assert_true(g_file_set_contents(agent_path,
	                                  "id: gate\n"
	                                  "agent: 42\n"
	                                  "every: 30m\n"
	                                  "instructions: Look\n", -1, NULL));
	argv[4] = agent_path;

	status = clawt_cli_routine_change_payload(G_N_ELEMENTS(argv) - 1, argv,
	                                          &node, &method, &error);
	g_assert_cmpint(status, ==, -1);
	g_assert_nonnull(strstr(error->message, "agent must be text"));

	g_unlink(path);
	g_unlink(agent_path);
	g_rmdir(dir);
}

static void
test_conditional_without_when_is_refused_on_add_only(void)
{
	gchar *add[] = {
		"clawtilla", "routine", "add", "gate",
		"--agent", "researcher",
		"--conditional",
		"--instructions", "Look",
		NULL
	};
	gchar *set[] = {
		"clawtilla", "routine", "set", "gate",
		"--conditional",
		NULL
	};
	g_autoptr(GError) error = NULL;
	JsonNode *node = NULL;
	const gchar *method = NULL;
	gint status;

	status = clawt_cli_routine_change_payload(G_N_ELEMENTS(add) - 1, add,
	                                          &node, &method, &error);
	g_assert_cmpint(status, ==, -1);
	g_assert_nonnull(strstr(error->message, "needs when"));

	g_clear_error(&error);
	status = clawt_cli_routine_change_payload(G_N_ELEMENTS(set) - 1, set,
	                                          &node, &method, &error);
	g_assert_cmpint(status, ==, CLAWT_CLI_ROUTINE_OK);
	g_assert_no_error(error);
	json_node_unref(node);
}

static void
test_history_limit_and_the_fixture_text(void)
{
	gchar *argv[] = {
		"clawtilla", "routine", "history", "gate", "--limit", "5", NULL
	};
	gchar *equals[] = {
		"clawtilla", "routine", "history", "gate", "--limit=5", NULL
	};
	gchar *bad[] = {
		"clawtilla", "routine", "history", "gate", "--limit", "-1", NULL
	};
	const gchar *fixture =
		"{\"id\":\"gate\",\"checks\":["
		"{\"at\":1764320400000000,\"result\":\"true\",\"fired\":true,"
		"\"leaves\":[{\"path\":\"when\",\"kind\":\"command\","
		"\"result\":\"true\",\"value\":{\"exit\":0,\"stdout\":\"ok\"}}]},"
		"{\"at\":1764321000000000,\"result\":\"true\",\"fired\":false,"
		"\"suppress\":\"edge\","
		"\"leaves\":[{\"path\":\"when\",\"kind\":\"command\","
		"\"result\":\"true\",\"value\":{\"exit\":0,\"stdout\":\"ok\"}}]}"
		"]}";
	const gchar *empty_json = "{\"id\":\"gate\",\"checks\":[]}";
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autoptr(JsonNode) payload_eq = NULL;
	g_autofree gchar *history = NULL;
	g_autofree gchar *listed = NULL;
	g_autofree gchar *empty_line = NULL;
	g_autofree gchar *tested = NULL;
	JsonObject *object;

	g_assert_true(clawt_cli_routine_history_payload(G_N_ELEMENTS(argv) - 1,
	                                                argv, &payload, &error));
	g_assert_no_error(error);
	object = json_node_get_object(payload);
	g_assert_cmpstr(json_object_get_string_member(object, "id"), ==, "gate");
	g_assert_cmpint(json_object_get_int_member(object, "limit"), ==, 5);

	g_assert_true(clawt_cli_routine_history_payload(G_N_ELEMENTS(equals) - 1,
	                                                equals, &payload_eq,
	                                                &error));
	g_assert_cmpint(json_object_get_int_member(json_node_get_object(payload_eq),
	                                           "limit"), ==, 5);

	g_assert_false(clawt_cli_routine_history_payload(G_N_ELEMENTS(bad) - 1,
	                                                 bad, &payload, &error));
	g_assert_nonnull(strstr(error->message, "negative"));
	g_clear_error(&error);

	g_assert_true(json_parser_load_from_data(parser, fixture, -1, &error));
	g_assert_no_error(error);
	history = clawt_cli_routine_format_history(
		json_node_get_object(json_parser_get_root(parser)));
	g_assert_nonnull(strstr(history, "fired"));
	g_assert_nonnull(strstr(history, "suppress: edge"));
	g_assert_nonnull(strstr(history, "command"));
	g_assert_nonnull(strstr(history, "exit=0"));
	g_assert_null(strstr(history, "fire never"));

	listed = clawt_cli_routine_format_list_check(
		json_node_get_object(json_parser_get_root(parser)));
	g_assert_nonnull(strstr(listed, "edge"));
	g_assert_null(strstr(listed, "fire never"));

	g_assert_true(json_parser_load_from_data(parser, empty_json, -1, &error));
	empty_line = clawt_cli_routine_format_list_check(
		json_node_get_object(json_parser_get_root(parser)));
	g_assert_nonnull(strstr(empty_line, "check never"));
	g_assert_nonnull(strstr(empty_line, "fire never"));

	g_assert_true(json_parser_load_from_data(
		parser,
		"{\"result\":\"true\",\"fired\":false,\"leaves\":["
		"{\"path\":\"when\",\"kind\":\"command\",\"result\":\"true\","
		"\"value\":{\"exit\":0}}]}",
		-1, &error));
	tested = clawt_cli_routine_format_test(
		json_node_get_object(json_parser_get_root(parser)));
	g_assert_nonnull(strstr(tested, "result: true"));
	g_assert_nonnull(strstr(tested, "fired: false"));
	g_assert_nonnull(strstr(tested, "woke nobody"));
	g_assert_nonnull(strstr(tested, "command"));
	g_assert_nonnull(strstr(tested, "exit=0"));
}

static void
test_help_names_the_conditional_flags(void)
{
	g_autofree gchar *help = clawt_cli_routine_change_help();

	g_assert_nonnull(strstr(help, "--conditional"));
	g_assert_nonnull(strstr(help, "--every"));
	g_assert_nonnull(strstr(help, "--when"));
	g_assert_nonnull(strstr(help, "--fire"));
	g_assert_nonnull(strstr(help, "--cooldown"));
	g_assert_nonnull(strstr(help, "--max-runs-per-day"));
	g_assert_nonnull(strstr(help, "--once"));
	g_assert_nonnull(strstr(help, "--expires"));
	g_assert_nonnull(strstr(help, "--file"));
	g_assert_nonnull(strstr(help, "routine test"));
	g_assert_nonnull(strstr(help, "routine history"));
}

/* A word that is neither yes nor no, or no number, is refused by name. */
static void
test_values_are_read_or_refused(void)
{
	gchar *good[] = {
		"clawtilla", "routine", "set", "daily",
		"enabled=on", "once=True", "jitter_seconds=30", NULL
	};
	gchar *flag[] = {
		"clawtilla", "routine", "set", "daily", "enabled=ye", NULL
	};
	gchar *number[] = {
		"clawtilla", "routine", "set", "daily", "jitter_seconds=abc", NULL
	};
	const gchar *method = NULL;
	g_autoptr(JsonNode) node = payload_of(G_N_ELEMENTS(good) - 1, good,
	                                      &method);
	g_autoptr(JsonNode) refused = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *payload = json_node_get_object(node);

	g_assert_true(json_object_get_boolean_member(payload, "enabled"));
	g_assert_true(json_object_get_boolean_member(payload, "once"));
	g_assert_cmpint(json_object_get_int_member(payload, "jitter_seconds"),
	                ==, 30);

	g_assert_cmpint(clawt_cli_routine_change_payload(
		G_N_ELEMENTS(flag) - 1, flag, &refused, &method, &error), ==, -1);
	g_assert_nonnull(strstr(error->message, "enabled is true or false"));
	g_clear_error(&error);

	g_assert_cmpint(clawt_cli_routine_change_payload(
		G_N_ELEMENTS(number) - 1, number, &refused, &method, &error), ==, -1);
	g_assert_nonnull(strstr(error->message,
	                        "jitter_seconds is a whole number"));
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/cli/routine/flags",
	                test_flags_become_the_conditional_payload);
	g_test_add_func("/cli/routine/json-and-legacy",
	                test_json_when_and_the_old_key_value_form);
	g_test_add_func("/cli/routine/bad-regex",
	                test_a_bad_regex_names_its_path);
	g_test_add_func("/cli/routine/file",
	                test_a_file_is_overridden_by_flags);
	g_test_add_func("/cli/routine/numeric-id-refused",
	                test_a_numeric_id_in_a_file_is_refused);
	g_test_add_func("/cli/routine/when-required-on-add",
	                test_conditional_without_when_is_refused_on_add_only);
	g_test_add_func("/cli/routine/history-text",
	                test_history_limit_and_the_fixture_text);
	g_test_add_func("/cli/routine/help",
	                test_help_names_the_conditional_flags);

	g_test_add_func("/cli/routine/values",
	                test_values_are_read_or_refused);

	return g_test_run();
}
