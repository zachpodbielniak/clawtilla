/*
 * test-condition-leaves.c - The service leaves of a condition tree
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * crispy, venture, usage, integration and connector, judged against
 * injected facts and an injected command runner, the way
 * test-condition.c judges the builtin leaves.  The crispy cases that
 * matter most -- a looping snippet is killed at its timeout and is
 * ERROR -- also run the real crispy through a real host computer, the
 * same clawt_computer_exec() the daemon uses; they skip, saying so,
 * where crispy or timeout is not installed.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#include "clawt-test-util.h"

/* ── A command runner and a fact table ───────────────────────────── */

typedef struct {
	gint          exit_code;
	gchar        *stdout_text;
	gboolean      fail;          /* answer "did not run" */
	GPtrArray    *argv;          /* the last argv, copied */
	guint         timeout;       /* the last timeout */
	ClawtComputer *computer;     /* run for real here, when set */
	gchar        *workspace;
} Runner;

static gboolean
run_fake(
	const gchar         *agent_id,
	const gchar *const  *argv,
	guint                timeout_seconds,
	GCancellable        *cancellable,
	gint                *out_exit,
	gchar              **out_stdout,
	gpointer             user_data,
	GError             **error
){
	Runner *runner = user_data;
	guint i;

	g_assert_cmpstr(agent_id, ==, "researcher");

	g_clear_pointer(&runner->argv, g_ptr_array_unref);
	runner->argv = g_ptr_array_new_with_free_func(g_free);

	for (i = 0; argv[i] != NULL; i++)
		g_ptr_array_add(runner->argv, g_strdup(argv[i]));

	runner->timeout = timeout_seconds;

	if (runner->computer != NULL) {
		g_autoptr(ClawtExecResult) result = NULL;

		result = clawt_computer_exec(runner->computer, argv,
		                             runner->workspace, timeout_seconds,
		                             cancellable, error);

		if (result == NULL)
			return FALSE;

		*out_exit = clawt_exec_result_get_exit_status(result);
		*out_stdout = g_strdup(clawt_exec_result_get_stdout(result));
		return TRUE;
	}

	if (runner->fail) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
		                    "'timeout' did not finish within 12 seconds and "
		                    "was stopped");
		return FALSE;
	}

	*out_exit = runner->exit_code;
	*out_stdout = g_strdup(runner->stdout_text != NULL ? runner->stdout_text
	                                                   : "");
	return TRUE;
}

static JsonObject *
query_fact(
	ClawtConditionContext *ctx,
	const gchar           *kind,
	JsonObject            *fields,
	gpointer               user_data,
	GError               **error
){
	JsonObject *table = user_data;

	(void)ctx;
	(void)fields;

	if (table == NULL || !json_object_has_member(table, kind)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "no %s fact", kind);
		return NULL;
	}

	return json_object_ref(json_object_get_object_member(table, kind));
}

static JsonObject *
facts_from(
	const gchar *json
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;

	g_assert_true(json_parser_load_from_data(parser, json, -1, &error));
	g_assert_no_error(error);

	return json_object_ref(json_node_get_object(
		json_parser_get_root(parser)));
}

/*
 * Parses, validates and evaluates @yaml as the agent `researcher`.  A
 * validation failure returns %NULL with @error, so a case can assert the
 * path the refusal names.
 */
static JsonNode *
eval_leaf(
	const gchar  *yaml,
	Runner       *runner,
	JsonObject   *facts,
	gboolean      fleet,
	GError      **error
){
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(ClawtConditionContext) ctx = NULL;

	tree = clawt_condition_parse_yaml(yaml, error);

	if (tree == NULL || !clawt_condition_validate(tree, "when", error))
		return NULL;

	ctx = clawt_condition_context_new("researcher");
	clawt_condition_context_set_allow_fleet(ctx, fleet);

	if (runner != NULL)
		clawt_condition_context_set_command(ctx, run_fake, runner);

	if (facts != NULL)
		clawt_condition_context_set_query(ctx, query_fact, facts);

	return clawt_condition_evaluate(tree, ctx, NULL, error);
}

static const gchar *
result_of(
	JsonNode *node
){
	return json_object_get_string_member(json_node_get_object(node),
	                                     "result");
}

static JsonObject *
first_leaf(
	JsonNode *node
){
	JsonArray *leaves = json_object_get_array_member(
		json_node_get_object(node), "leaves");

	return json_array_get_object_element(leaves, 0);
}

static const gchar *
leaf_error(
	JsonNode *node
){
	JsonObject *leaf = first_leaf(node);

	return json_object_has_member(leaf, "error")
	       ? json_object_get_string_member(leaf, "error") : NULL;
}

static JsonObject *
leaf_value(
	JsonNode *node
){
	return json_object_get_object_member(first_leaf(node), "value");
}

static void
runner_clear(
	Runner *runner
){
	g_clear_pointer(&runner->argv, g_ptr_array_unref);
	g_clear_pointer(&runner->stdout_text, g_free);
	g_clear_object(&runner->computer);
	g_clear_pointer(&runner->workspace, g_free);
}

static const gchar ISOLATED[] = "{\"crispy_host\": {\"isolated\": true}}";

/* ── crispy, against a fake runner ───────────────────────────────── */

static void
test_crispy_validates(void)
{
	static const gchar *const refused[][2] = {
		{ "kind: crispy\n", "give exactly one of code and path" },
		{ "kind: crispy\ncode: \"x\"\npath: a.c\n",
		  "give exactly one of code and path" },
		{ "kind: crispy\npath: ../a.c\n", "when.path" },
		{ "kind: crispy\npath: /etc/a.c\n", "when.path" },
		{ "kind: crispy\ncode: \"x\"\ntimeout: 301\n", "at most 300" },
		{ "kind: crispy\ncode: \"x\"\nargs: [1]\n", "list of strings" },
		{ "kind: crispy\ncode: \"x\"\nshell: true\n", "unknown field" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		GError *error = NULL;
		JsonNode *node = eval_leaf(refused[i][0], NULL, NULL, FALSE, &error);

		g_assert_null(node);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);
		g_assert_nonnull(strstr(error->message, refused[i][1]));
		g_clear_error(&error);
	}
}

static void
test_crispy_argv_and_answers(void)
{
	Runner runner = { 0 };
	g_autoptr(JsonObject) facts = facts_from(ISOLATED);
	GError *error = NULL;
	JsonNode *node;

	/* inline: one --inline= argument, then --, then the snippet's args */
	runner.stdout_text = g_strdup("warming up\ntrue\n");
	node = eval_leaf("kind: crispy\n"
	                 "code: 'g_print(\"true\\n\"); return 0;'\n"
	                 "args: [\"-n\", two]\n"
	                 "timeout: 5\n",
	                 &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpuint(runner.argv->len, ==, 9);
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 0), ==, "timeout");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 1), ==, "--kill-after=2");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 2), ==, "5");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 3), ==, "crispy");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 4), ==, "--no-config");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 5), ==,
	                "--inline=g_print(\"true\\n\"); return 0;");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 6), ==, "--");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 7), ==, "-n");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 8), ==, "two");
	/* the daemon waits past the kill; the kill is the computer's */
	g_assert_cmpuint(runner.timeout, ==, 5 + 2 + 10);
	json_node_unref(node);

	/* a file: -- before the path, so a path is never one of crispy's flags */
	node = eval_leaf("kind: crispy\npath: checks/gate.c\n",
	                 &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 2), ==, "30");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 5), ==, "--");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 6), ==, "checks/gate.c");
	json_node_unref(node);

	/* false, and a message after the word */
	g_free(runner.stdout_text);
	runner.stdout_text = g_strdup("false: 3 tickets, none urgent\n\n");
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
	g_assert_cmpstr(json_object_get_string_member(leaf_value(node),
	                                              "message"), ==,
	                "3 tickets, none urgent");
	json_node_unref(node);

	g_free(runner.stdout_text);
	runner.stdout_text = g_strdup("true the gate is open");
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpstr(json_object_get_string_member(leaf_value(node),
	                                              "message"), ==,
	                "the gate is open");
	json_node_unref(node);

	/* not an answer: neither word, or a longer word that starts with one */
	g_free(runner.stdout_text);
	runner.stdout_text = g_strdup("trueish\n");
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "true or false"));
	json_node_unref(node);

	g_free(runner.stdout_text);
	runner.stdout_text = g_strdup("");
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);

	/* crispy's own failure (a compile error) and the snippet's are ERROR */
	runner.exit_code = 1;
	g_free(runner.stdout_text);
	runner.stdout_text = g_strdup("true\n");
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "did not compile"));
	json_node_unref(node);

	/* timeout's 124, and 137 after its KILL */
	runner.exit_code = 124;
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "was killed"));
	json_node_unref(node);

	runner.exit_code = 137;
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "was killed"));
	json_node_unref(node);

	runner.exit_code = 127;
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "not installed"));
	json_node_unref(node);

	/* the computer never answered */
	runner.fail = TRUE;
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, facts, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);

	runner_clear(&runner);
}

static void
test_crispy_needs_an_isolated_computer(void)
{
	Runner runner = { 0 };
	g_autoptr(JsonObject) shared = facts_from(
		"{\"crispy_host\": {\"isolated\": false, "
		"\"reason\": \"crispy on a host computer needs confine: bwrap\"}}");
	GError *error = NULL;
	JsonNode *node;

	runner.stdout_text = g_strdup("true\n");

	node = eval_leaf("kind: crispy\ncode: x\n", &runner, shared, FALSE,
	                 &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "bwrap"));
	/* refused before anything ran */
	g_assert_null(runner.argv);
	json_node_unref(node);

	/* a daemon that cannot say is no as well */
	node = eval_leaf("kind: crispy\ncode: x\n", &runner, NULL, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_null(runner.argv);
	json_node_unref(node);

	runner_clear(&runner);
}

/* ── crispy, for real ────────────────────────────────────────────── */

/*
 * A host computer confined to a temporary workspace.  The daemon would
 * refuse crispy on it (it is not bwrap), so the isolation fact is
 * injected; what these cases test is crispy's answer and the kill.
 */
static gboolean
real_runner(
	Runner *runner
){
	g_autofree gchar *crispy = g_find_program_in_path("crispy");
	g_autofree gchar *timeout = g_find_program_in_path("timeout");
	g_autoptr(ClawtSandbox) sandbox = NULL;

	if (crispy == NULL || timeout == NULL) {
		g_test_skip("crispy or timeout is not installed here");
		return FALSE;
	}

	memset(runner, 0, sizeof(*runner));
	runner->workspace = g_dir_make_tmp("clawt-crispy-XXXXXX", NULL);
	sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, runner->workspace);
	runner->computer = clawt_host_computer_new("researcher", sandbox);

	return TRUE;
}

static void
real_runner_clear(
	Runner *runner
){
	if (runner->workspace != NULL)
		clawt_test_remove_tree(runner->workspace);

	runner_clear(runner);
}

static void
test_crispy_real_answers(void)
{
	Runner runner;
	g_autoptr(JsonObject) facts = facts_from(ISOLATED);
	GError *error = NULL;
	JsonNode *node;
	g_autofree gchar *file = NULL;

	if (!real_runner(&runner))
		return;

	node = eval_leaf("kind: crispy\n"
	                 "code: 'g_print(\"true\\n\"); return 0;'\n"
	                 "timeout: 60\n",
	                 &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	node = eval_leaf("kind: crispy\n"
	                 "code: 'g_print(\"false: %d waiting\\n\", 2 + 1); "
	                 "return 0;'\n"
	                 "timeout: 60\n",
	                 &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
	g_assert_cmpstr(json_object_get_string_member(leaf_value(node),
	                                              "message"), ==,
	                "3 waiting");
	json_node_unref(node);

	/*
	 * The snippet's argv, after --.  Inline, crispy hands main() the
	 * arguments alone: argv[0] is the first of them, not a program name.
	 */
	node = eval_leaf("kind: crispy\n"
	                 "code: 'g_print(\"%s %s\\n\", argc == 2 && "
	                 "g_strcmp0(argv[0], \"-n\") == 0 ? \"true\" : \"false\", "
	                 "argv[argc - 1]); return 0;'\n"
	                 "args: [\"-n\", \"last\"]\n"
	                 "timeout: 60\n",
	                 &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpstr(json_object_get_string_member(leaf_value(node),
	                                              "message"), ==, "last");
	json_node_unref(node);

	/* a file in the workspace */
	file = g_build_filename(runner.workspace, "gate.c", NULL);
	g_assert_true(g_file_set_contents(
		file,
		"#include <glib.h>\n"
		"int\n"
		"main(int argc, char **argv)\n"
		"{\n"
		"\tg_print(\"true from a file\\n\");\n"
		"\treturn 0;\n"
		"}\n", -1, NULL));
	node = eval_leaf("kind: crispy\npath: gate.c\ntimeout: 60\n",
	                 &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpstr(json_object_get_string_member(leaf_value(node),
	                                              "message"), ==, "from a file");
	json_node_unref(node);

	/* a syntax error is crispy failing, which is ERROR */
	node = eval_leaf("kind: crispy\n"
	                 "code: 'this is not C at all ((('\n"
	                 "timeout: 60\n",
	                 &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "did not compile"));
	json_node_unref(node);

	real_runner_clear(&runner);
}

/* Whether any process on this machine has @marker in its command line. */
static gboolean
process_with(
	const gchar *marker
){
	g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
	const gchar *name;

	if (proc == NULL)
		return FALSE;

	while ((name = g_dir_read_name(proc)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *cmdline = NULL;
		gsize length = 0;
		gsize i;

		if (!g_ascii_isdigit(name[0]))
			continue;

		path = g_build_filename("/proc", name, "cmdline", NULL);

		if (!g_file_get_contents(path, &cmdline, &length, NULL))
			continue;

		/* the arguments are NUL-separated; read them as one string */
		for (i = 0; i + 1 < length; i++) {
			if (cmdline[i] == '\0')
				cmdline[i] = ' ';
		}

		if (strstr(cmdline, marker) != NULL)
			return TRUE;
	}

	return FALSE;
}

/*
 * A snippet that never returns is killed at its timeout, on the
 * computer, and the leaf is ERROR: well inside the daemon's own
 * backstop, and with nothing of the snippet left running.
 */
static void
test_crispy_real_loop_is_killed(void)
{
	Runner runner;
	g_autoptr(JsonObject) facts = facts_from(ISOLATED);
	g_autofree gchar *marker = NULL;
	g_autofree gchar *yaml = NULL;
	GError *error = NULL;
	JsonNode *node;
	gint64 started;
	gint64 elapsed_ms;

	if (!real_runner(&runner))
		return;

	/*
	 * Compiled first with a loop that ends, so the timeout below is not
	 * spent on gcc: crispy caches the object by source, and the marker
	 * makes this source new to the cache every run.
	 */
	marker = g_strdup_printf("clawt-crispy-loop-%d-%" G_GINT64_FORMAT,
	                         (gint)getpid(), g_get_real_time());
	yaml = g_strdup_printf(
		"kind: crispy\n"
		"code: 'const char *m = \"%s\"; volatile int spin = argc > 0; "
		"while (spin) { } g_print(\"false %%s\\n\", m); return 0;'\n"
		"timeout: 60\n", marker);
	node = eval_leaf(yaml, &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
	json_node_unref(node);

	g_free(yaml);
	yaml = g_strdup_printf(
		"kind: crispy\n"
		"code: 'const char *m = \"%s\"; volatile int spin = argc > 0; "
		"while (spin) { } g_print(\"false %%s\\n\", m); return 0;'\n"
		"args: [spin]\n"
		"timeout: 2\n", marker);

	started = g_get_monotonic_time();
	node = eval_leaf(yaml, &runner, facts, FALSE, &error);
	elapsed_ms = (g_get_monotonic_time() - started) / 1000;
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "was killed"));

	/*
	 * At 2 s (TERM) or 4 s (KILL), never the daemon's 14 s backstop.
	 * The upper bound has load slack in it; the backstop is what it
	 * must stay under.
	 */
	g_assert_cmpint(elapsed_ms, >=, 1900);
	g_assert_cmpint(elapsed_ms, <, 12000);
	g_assert_false(process_with(marker));
	json_node_unref(node);

	real_runner_clear(&runner);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/condition-leaves/crispy/validates",
	                test_crispy_validates);
	g_test_add_func("/condition-leaves/crispy/answers",
	                test_crispy_argv_and_answers);
	g_test_add_func("/condition-leaves/crispy/isolated",
	                test_crispy_needs_an_isolated_computer);
	g_test_add_func("/condition-leaves/crispy/real-answers",
	                test_crispy_real_answers);
	g_test_add_func("/condition-leaves/crispy/real-loop",
	                test_crispy_real_loop_is_killed);

	return g_test_run();
}
