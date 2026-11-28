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
#include "integration/clawt-venture-query.h"

#include <libsoup/soup.h>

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
	gboolean             already_wrapped,
	GCancellable        *cancellable,
	gint                *out_exit,
	gchar              **out_stdout,
	gpointer             user_data,
	GError             **error
){
	Runner *runner = user_data;
	guint i;

	(void)already_wrapped;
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
	g_assert_cmpuint(runner.argv->len, ==, 13);
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 0), ==, "timeout");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 1), ==, "--kill-after=2");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 2), ==, "5");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 3), ==, "bash");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 4), ==, "-c");
	g_assert_nonnull(strstr(g_ptr_array_index(runner.argv, 5), "prctl"));
	g_assert_nonnull(strstr(g_ptr_array_index(runner.argv, 5), "KILL"));
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 6), ==, "bash");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 7), ==, "crispy");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 8), ==, "--no-config");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 9), ==,
	                "--inline=g_print(\"true\\n\"); return 0;");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 10), ==, "--");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 11), ==, "-n");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 12), ==, "two");
	/* the daemon waits past the kill; the kill is the computer's */
	g_assert_cmpuint(runner.timeout, ==, 5 + 2 + 10);
	json_node_unref(node);

	/* a file: -- before the path, so a path is never one of crispy's flags */
	node = eval_leaf("kind: crispy\npath: checks/gate.c\n",
	                 &runner, facts, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 2), ==, "30");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 7), ==, "crispy");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 9), ==, "--");
	g_assert_cmpstr(g_ptr_array_index(runner.argv, 10), ==, "checks/gate.c");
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
 * A host computer with no confinement.  The daemon would refuse crispy
 * on it (it is not bwrap), so the isolation fact is injected; what
 * these cases test is crispy's answer and the kill.  A workspace
 * sandbox cannot be the stand-in: the supervisor script names /proc,
 * and that sandbox treats an argument containing "/" as a path and
 * refuses it.  Production crispy runs under bwrap, which does not scan
 * arguments, or in a container.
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
	sandbox = clawt_sandbox_new(CLAWT_CONFINE_NONE, runner->workspace);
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


/* ── venture ─────────────────────────────────────────────────────── */

static void
test_venture_validates(void)
{
	static const gchar *const refused[][2] = {
		{ "kind: venture\ncount: 1\n", "when.type" },
		{ "kind: venture\ntype: \"../x\"\ncount: 1\n", "record type" },
		{ "kind: venture\ntype: ticket\n", "when.count: is required" },
		{ "kind: venture\ntype: ticket\ncount: -1\n", "0 or more" },
		{ "kind: venture\ntype: ticket\ncount: 1\nfilter: {limit: 5}\n",
		  "when.filter.limit" },
		{ "kind: venture\ntype: ticket\ncount: 1\nfilter: {a__b__c: 5}\n",
		  "when.filter.a__b__c" },
		{ "kind: venture\ntype: ticket\ncount: 1\nfilter: {status: [a]}\n",
		  "when.filter.status" },
		{ "kind: venture\ntype: confirmation\ncount: 1\nq: \"x\"\n",
		  "does not apply" },
		{ "kind: venture\ntype: ticket\ncount: 1\nop: contains\n",
		  "when.op" },
		{ "kind: venture\ntype: ticket\ncount: 1\nolder_than: soon\n",
		  "when.older_than" },
		{ "kind: venture\ntype: ticket\ncount: 1\ntimeout: 121\n",
		  "at most 120" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		GError *error = NULL;
		JsonNode *node = eval_leaf(refused[i][0], NULL, NULL, FALSE, &error);

		g_assert_null(node);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);

		if (strstr(error->message, refused[i][1]) == NULL)
			g_error("case %u: \"%s\" does not mention \"%s\"", i,
			        error->message, refused[i][1]);

		g_clear_error(&error);
	}
}

static void
test_venture_compares_the_count(void)
{
	g_autoptr(JsonObject) three = facts_from("{\"venture\": {\"count\": 3}}");
	g_autoptr(JsonObject) none = facts_from("{\"venture\": {\"count\": 0}}");
	GError *error = NULL;
	JsonNode *node;

	/* op defaults to gte */
	node = eval_leaf("kind: venture\ntype: ticket\ncount: 1\n"
	                 "filter: {status: todo, assignee: researcher}\n",
	                 NULL, three, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(json_object_get_int_member(leaf_value(node), "count"),
	                ==, 3);
	json_node_unref(node);

	node = eval_leaf("kind: venture\ntype: ticket\ncount: 0\nop: gt\n",
	                 NULL, none, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "false");
	json_node_unref(node);

	node = eval_leaf("kind: venture\ntype: confirmation\ncount: 1\n"
	                 "older_than: 1h\nop: lt\n",
	                 NULL, none, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	/* no fact (no connector, no token, VENTURE down) is ERROR */
	node = eval_leaf("kind: venture\ntype: ticket\ncount: 1\n",
	                 NULL, NULL, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);
}

static void
test_venture_url(void)
{
	g_autoptr(JsonObject) filter = facts_from(
		"{\"status\": \"todo\", \"assignee\": \"wild build\", "
		"\"priority__in\": \"high,urgent\", \"estimate__gt\": 2, "
		"\"blocked\": false}");
	g_autofree gchar *url = NULL;

	url = clawt_venture_query_url("http://books.test:8747/", "ticket", filter,
	                              "assignee == me()",
	                              "2026-11-28T10:00:00Z");
	/* sorted keys, every value escaped, the q last */
	g_assert_cmpstr(url, ==,
	                "http://books.test:8747/api/v1/ticket?limit=1"
	                "&assignee=wild%20build&blocked=false&estimate__gt=2"
	                "&priority__in=high%2Curgent&status=todo"
	                "&created_at__lt=2026-11-28T10%3A00%3A00Z"
	                "&q=assignee%20%3D%3D%20me%28%29");
	g_clear_pointer(&url, g_free);

	url = clawt_venture_query_url("http://books.test", "confirmation", filter,
	                              "x", "y");
	g_assert_cmpstr(url, ==, "http://books.test/api/v1/confirmations");

	g_assert_true(clawt_venture_query_type_is_valid("ticket_comment"));
	g_assert_false(clawt_venture_query_type_is_valid("ticket/1"));
	g_assert_false(clawt_venture_query_type_is_valid("Ticket"));
	g_assert_false(clawt_venture_query_type_is_valid(""));
	g_assert_true(clawt_venture_query_filter_key_is_valid("due_at__lt"));
	g_assert_false(clawt_venture_query_filter_key_is_valid("stage"));
	g_assert_false(clawt_venture_query_filter_key_is_valid("a&b"));
}

/*
 * The list answer the leaf reads is the one VENTURE's API contract
 * fixture describes: `total` is there, and it is an integer.  A rename
 * on VENTURE's side breaks this before it breaks a routine.
 */
static void
test_venture_contract_has_a_total(void)
{
	g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES, "venture",
	                                          "ticket-list.json", NULL);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GError) error = NULL;
	JsonObject *shape;

	g_assert_true(json_parser_load_from_file(parser, path, &error));
	g_assert_no_error(error);
	shape = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(shape, "total"), ==, "int");
}

/* A fake VENTURE: records what it was asked, answers what it is told. */
typedef struct {
	SoupServer *server;
	gchar      *base;
	gchar      *path;
	gchar      *query;
	gchar      *authorization;
	guint       status;
	gchar      *body;
	guint       requests;
} FakeVenture;

static void
fake_venture_handler(
	SoupServer        *server,
	SoupServerMessage *message,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	FakeVenture *fake = user_data;
	GUri *uri = soup_server_message_get_uri(message);
	const gchar *bearer;

	(void)server;
	(void)query;

	fake->requests++;
	g_free(fake->path);
	fake->path = g_strdup(path);
	g_free(fake->query);
	fake->query = g_strdup(g_uri_get_query(uri));
	bearer = soup_message_headers_get_one(
		soup_server_message_get_request_headers(message), "Authorization");
	g_free(fake->authorization);
	fake->authorization = g_strdup(bearer);

	soup_server_message_set_status(message, fake->status, NULL);
	soup_server_message_set_response(message, "application/json",
	                                 SOUP_MEMORY_COPY, fake->body,
	                                 strlen(fake->body));
}

static void
fake_venture_start(
	FakeVenture *fake
){
	g_autoptr(GError) error = NULL;
	GSList *uris;

	memset(fake, 0, sizeof(*fake));
	fake->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fake->server, NULL, fake_venture_handler, fake,
	                        NULL);
	g_assert_true(soup_server_listen_local(fake->server, 0,
	                                       SOUP_SERVER_LISTEN_IPV4_ONLY,
	                                       &error));
	g_assert_no_error(error);
	uris = soup_server_get_uris(fake->server);
	fake->base = g_uri_to_string(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
}

static void
fake_venture_stop(
	FakeVenture *fake
){
	g_clear_object(&fake->server);
	g_free(fake->base);
	g_free(fake->path);
	g_free(fake->query);
	g_free(fake->authorization);
	g_free(fake->body);
}

/* The count runs on a thread, as a check does; the server is on this one. */
typedef struct {
	FakeVenture *fake;
	const gchar *token;
	const gchar *type;
	JsonObject  *filter;
	const gchar *q;
	gint64       older;
	gint64       now;
	gint64       count;
	gboolean     ok;
	GError      *error;
	gint         done;
} CountRun;

static gpointer
count_thread(
	gpointer data
){
	CountRun *run = data;

	run->ok = clawt_venture_query_count(run->fake->base, run->token,
	                                    run->type, run->filter, run->q,
	                                    run->older, run->now, 10, NULL,
	                                    &run->count, &run->error);
	g_atomic_int_set(&run->done, 1);
	g_main_context_wakeup(NULL);

	return NULL;
}

static void
count_now(
	CountRun *run
){
	GThread *thread = g_thread_new("count", count_thread, run);

	while (!g_atomic_int_get(&run->done))
		g_main_context_iteration(NULL, TRUE);

	g_thread_join(thread);
}

static void
test_venture_counts_over_http(void)
{
	FakeVenture fake;
	g_autoptr(JsonObject) filter = facts_from(
		"{\"status\": \"todo\", \"assignee\": \"researcher\"}");
	CountRun run;
	g_autoptr(GDateTime) now = g_date_time_new_utc(2026, 11, 28, 12, 0, 0);

	fake_venture_start(&fake);

	/* a record count: one row over the wire, the total read */
	fake.status = 200;
	fake.body = g_strdup("{\"total\": 7, \"count\": 1, \"records\": [{}]}");
	memset(&run, 0, sizeof(run));
	run.fake = &fake;
	run.token = "vt_agent_own";
	run.type = "ticket";
	run.filter = filter;
	run.q = "priority == \"high\"";
	run.older = 2 * 3600;
	run.now = g_date_time_to_unix(now);
	count_now(&run);
	g_assert_no_error(run.error);
	g_assert_true(run.ok);
	g_assert_cmpint(run.count, ==, 7);
	g_assert_cmpstr(fake.path, ==, "/api/v1/ticket");
	g_assert_cmpstr(fake.authorization, ==, "Bearer vt_agent_own");
	g_assert_nonnull(strstr(fake.query, "limit=1"));
	g_assert_nonnull(strstr(fake.query, "status=todo"));
	g_assert_nonnull(strstr(fake.query, "assignee=researcher"));
	g_assert_nonnull(strstr(fake.query,
	                        "created_at__lt=2026-11-28T10%3A00%3A00Z"));
	g_assert_nonnull(strstr(fake.query, "q=priority"));

	/* an answer with no total is not zero */
	g_free(fake.body);
	fake.body = g_strdup("{\"records\": []}");
	memset(&run.done, 0, sizeof(run.done));
	run.ok = TRUE;
	count_now(&run);
	g_assert_false(run.ok);
	g_assert_error(run.error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
	g_assert_nonnull(strstr(run.error->message, "no total"));
	g_clear_error(&run.error);

	/* a refusal says so, in VENTURE's words */
	fake.status = 403;
	g_free(fake.body);
	fake.body = g_strdup("{\"error\": \"forbidden\", "
	                     "\"message\": \"viewer role required\"}");
	run.done = 0;
	count_now(&run);
	g_assert_false(run.ok);
	g_assert_error(run.error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_nonnull(strstr(run.error->message, "viewer role required"));
	g_clear_error(&run.error);

	/* the change queue: pending cards at least an hour old */
	fake.status = 200;
	g_free(fake.body);
	fake.body = g_strdup(
		"[{\"id\": \"a\", \"state\": \"pending\", "
		"\"created_at\": \"2026-11-28T09:00:00Z\"},"
		" {\"id\": \"b\", \"state\": \"pending\", "
		"\"created_at\": \"2026-11-28T11:30:00Z\"},"
		" {\"id\": \"c\", \"state\": \"approved\", "
		"\"created_at\": \"2026-11-27T09:00:00Z\"},"
		" {\"id\": \"d\", \"state\": \"pending\", "
		"\"created_at\": \"not a time\"},"
		" {\"id\": \"e\", \"state\": \"pending\", "
		"\"created_at\": \"2026-11-28T10:59:00Z\"}]");
	run.type = CLAWT_VENTURE_QUERY_CONFIRMATIONS;
	run.filter = NULL;
	run.q = NULL;
	run.older = 3600;
	run.done = 0;
	count_now(&run);
	g_assert_no_error(run.error);
	g_assert_true(run.ok);
	g_assert_cmpstr(fake.path, ==, "/api/v1/confirmations");
	g_assert_null(fake.query);
	/* a and e: b is too new, c is answered, d's age cannot be read */
	g_assert_cmpint(run.count, ==, 2);

	/* and every pending one when no age is asked */
	run.older = 0;
	run.done = 0;
	count_now(&run);
	g_assert_cmpint(run.count, ==, 4);

	fake_venture_stop(&fake);
}

static gchar *
write_token(
	const gchar *dir,
	const gchar *name,
	const gchar *token
){
	gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *json = g_strdup_printf("{\"access_token\": \"%s\"}",
	                                         token);

	g_assert_true(g_file_set_contents(path, json, -1, NULL));
	g_chmod(path, 0600);

	return path;
}

/*
 * Whose token: the routine agent's own connector's, never the
 * operator's service_token_file and never another agent's.
 */
static void
test_venture_reads_as_the_agent(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-vq-XXXXXX", NULL);
	g_autofree gchar *mine = write_token(dir, "mine.json", "vt_mine");
	g_autofree gchar *theirs = write_token(dir, "theirs.json", "vt_theirs");
	g_autofree gchar *operator_token = write_token(dir, "operator.json",
	                                               "vt_operator");
	g_autofree gchar *missing = g_build_filename(dir, "missing.json", NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	gchar *base = NULL;
	gchar *token = NULL;

	yaml = g_strdup_printf(
		"daemon:\n"
		"  state_dir: \"%s/state\"\n"
		"integrations:\n"
		"  - name: books-mine\n"
		"    type: connector\n"
		"    provider: venture\n"
		"    instance: \"http://books.test:8747\"\n"
		"    scope: selected\n"
		"    agents: [researcher]\n"
		"    token_file: \"%s\"\n"
		"    service_token_file: \"%s\"\n"
		"  - name: books-theirs\n"
		"    type: connector\n"
		"    provider: venture\n"
		"    instance: \"http://books.test:8747\"\n"
		"    scope: selected\n"
		"    agents: [other]\n"
		"    token_file: \"%s\"\n"
		"  - name: books-unsigned\n"
		"    type: connector\n"
		"    provider: venture\n"
		"    instance: \"http://books.test:8747\"\n"
		"    scope: selected\n"
		"    agents: [unsigned]\n"
		"    token_file: \"%s\"\n"
		"    service_token_file: \"%s\"\n"
		"agents:\n"
		"  - id: researcher\n"
		"  - id: other\n"
		"  - id: unsigned\n"
		"  - id: nobody\n",
		dir, mine, operator_token, theirs, missing, operator_token);
	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);

	g_assert_true(clawt_venture_query_account(config, "researcher", NULL,
	                                          &base, &token, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(token, ==, "vt_mine");
	g_assert_nonnull(strstr(base, "books.test:8747"));
	g_clear_pointer(&base, g_free);
	g_clear_pointer(&token, g_free);

	g_assert_true(clawt_venture_query_account(config, "other", NULL,
	                                          &base, &token, &error));
	g_assert_cmpstr(token, ==, "vt_theirs");
	g_clear_pointer(&base, g_free);
	g_clear_pointer(&token, g_free);

	/* naming somebody else's connector finds nothing */
	g_assert_false(clawt_venture_query_account(config, "researcher",
	                                           "books-theirs", &base, &token,
	                                           &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
	g_assert_null(token);
	g_clear_error(&error);

	/* no token of its own: refused, though the operator's file is there */
	g_assert_false(clawt_venture_query_account(config, "unsigned", NULL,
	                                           &base, &token, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_null(token);
	g_clear_error(&error);

	g_assert_false(clawt_venture_query_account(config, "nobody", NULL,
	                                           &base, &token, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
	g_clear_error(&error);

	clawt_test_remove_tree(dir);
}


/* ── usage ───────────────────────────────────────────────────────── */

static void
test_usage_validates(void)
{
	static const gchar *const refused[][2] = {
		{ "kind: usage\nleft_below: 5\n", "when.measure" },
		{ "kind: usage\nmeasure: tokens\n", "plan, cost or project" },
		{ "kind: usage\nmeasure: plan\n", "when.left_below: is required" },
		{ "kind: usage\nmeasure: plan\nleft_below: 101\n", "0 to 100" },
		{ "kind: usage\nmeasure: plan\nleft_below: 5\nusd_above: 1\n",
		  "when.usd_above: does not apply to measure plan" },
		{ "kind: usage\nmeasure: cost\nusd_above: -1\n", "0 or more" },
		{ "kind: usage\nmeasure: cost\nusd_above: \"lots\"\n",
		  "is a number" },
		{ "kind: usage\nmeasure: cost\nusd_above: 5\nproject: x\n",
		  "does not apply" },
		{ "kind: usage\nmeasure: project\nspent_above: 80\n",
		  "when.project: is required" },
		{ "kind: usage\nmeasure: project\nproject: 7\nspent_above: 80\n",
		  "when.project: must be a string" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		GError *error = NULL;
		JsonNode *node = eval_leaf(refused[i][0], NULL, NULL, TRUE, &error);

		g_assert_null(node);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);

		if (strstr(error->message, refused[i][1]) == NULL)
			g_error("case %u: \"%s\" does not mention \"%s\"", i,
			        error->message, refused[i][1]);

		g_clear_error(&error);
	}
}

/*
 * The shape usage.providers answers (one login per CLI account), with a
 * window that says how much is left and one that gives a number with no
 * direction.
 */
static const gchar PLAN_FACT[] =
	"{\"usage\": {\"now\": 1, \"logins\": ["
	" {\"id\": \"claude-max\", \"provider\": \"claude-code\", \"state\": \"ok\","
	"  \"windows\": [{\"label\": \"5h\", \"remaining_percent\": 12.5},"
	"               {\"label\": \"Weekly\", \"remaining_percent\": 64}]},"
	" {\"id\": \"codex-pro\", \"provider\": \"codex\", \"state\": \"ok\","
	"  \"windows\": [{\"label\": \"5h\", \"percent\": 40}]},"
	" {\"id\": \"never-read\", \"provider\": \"gemini\", \"state\": \"idle\","
	"  \"windows\": []}]}}";

static void
test_usage_measures(void)
{
	g_autoptr(JsonObject) plan = facts_from(PLAN_FACT);
	g_autoptr(JsonObject) cost = facts_from(
		"{\"usage\": {\"micros\": 30500000}}");
	g_autoptr(JsonObject) project = facts_from(
		"{\"usage\": {\"spent_micros\": 80000000, "
		"\"budget_micros\": 100000000}}");
	g_autoptr(JsonObject) unbudgeted = facts_from(
		"{\"usage\": {\"spent_micros\": 5, \"budget_micros\": 0}}");
	GError *error = NULL;
	JsonNode *node;

	/* the lowest selected window is what counts */
	node = eval_leaf("kind: usage\nmeasure: plan\nleft_below: 20\n",
	                 NULL, plan, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpstr(json_object_get_string_member(leaf_value(node), "login"),
	                ==, "claude-max");
	g_assert_cmpstr(json_object_get_string_member(leaf_value(node),
	                                              "window"), ==, "5h");
	json_node_unref(node);

	node = eval_leaf("kind: usage\nmeasure: plan\nleft_below: 20\n"
	                 "window: weekly\n",
	                 NULL, plan, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "false");
	json_node_unref(node);

	/* a number with no direction, or nothing read yet, is not "fine" */
	node = eval_leaf("kind: usage\nmeasure: plan\nleft_below: 20\n"
	                 "provider: codex\n",
	                 NULL, plan, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);

	node = eval_leaf("kind: usage\nmeasure: plan\nleft_below: 20\n"
	                 "login: never-read\n",
	                 NULL, plan, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);

	node = eval_leaf("kind: usage\nmeasure: cost\nusd_above: 25\n",
	                 NULL, cost, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(json_object_get_int_member(leaf_value(node), "micros"),
	                ==, 30500000);
	json_node_unref(node);

	node = eval_leaf("kind: usage\nmeasure: cost\nusd_above: 30.5\n",
	                 NULL, cost, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "false");
	json_node_unref(node);

	node = eval_leaf("kind: usage\nmeasure: project\nproject: site\n"
	                 "spent_above: 80\n",
	                 NULL, project, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	node = eval_leaf("kind: usage\nmeasure: project\nproject: site\n"
	                 "spent_above: 90\n",
	                 NULL, project, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "false");
	json_node_unref(node);

	node = eval_leaf("kind: usage\nmeasure: project\nproject: site\n"
	                 "spent_above: 1\n",
	                 NULL, unbudgeted, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "no monthly budget"));
	json_node_unref(node);
}

/* Every usage leaf is a fleet read, refused before anything is asked. */
static void
test_usage_is_a_fleet_read(void)
{
	g_autoptr(JsonObject) cost = facts_from(
		"{\"usage\": {\"micros\": 30500000}}");
	GError *error = NULL;
	JsonNode *node;

	node = eval_leaf("kind: usage\nmeasure: cost\nusd_above: 1\n",
	                 NULL, cost, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "condition.fleet=allow"));
	json_node_unref(node);
}

/* A real usage database, as test-daily-budgets.c writes one. */
static void
add_cost(
	ClawtConfig *config,
	const gchar *agent,
	const gchar *session,
	gint64       cost,
	gint64       time
){
	g_autofree gchar *state = clawt_config_agent_state_dir(config, agent);
	g_autofree gchar *dir = g_build_filename(state, session, NULL);
	g_autofree gchar *path = g_build_filename(dir, "libreclaw.db", NULL);
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(lc_database_open(db, path, &error));
	g_assert_true(lc_database_add_token_usage(db, "s", "clawtilla", "r",
	                                          "test", "test", 1, 1, cost,
	                                          time, &error));
	g_assert_no_error(error);
	lc_database_close(db);
}

/*
 * The cost the usage leaf reads is the daily cap's: turns since the
 * moment asked for, a reset conversation's archive included.
 */
static void
test_usage_spend_is_the_caps_figure(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-usage-XXXXXX", NULL);
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: '%s'\n"
		"defaults:\n  workspace_root: '%s/work'\n"
		"agents:\n  - id: alice\n  - id: bob\n", dir, dir);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtConfig) config = clawt_config_load_from_string(yaml,
	                                                              &error);
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	gint64 micros = -1;

	g_assert_no_error(error);
	add_cost(config, "alice", "sessions", 1200000, now);
	add_cost(config, "alice", "sessions.reset-1", 300000, now);
	add_cost(config, "alice", "sessions", 9000000, now - 3 * 86400);
	add_cost(config, "bob", "sessions", 50, now);

	g_assert_true(clawt_mailbox_router_spend_since(config, "alice",
	                                               now - 3600, &micros,
	                                               &error));
	g_assert_no_error(error);
	g_assert_cmpint(micros, ==, 1500000);

	g_assert_true(clawt_mailbox_router_spend_since(config, "bob", now - 3600,
	                                               &micros, &error));
	g_assert_cmpint(micros, ==, 50);

	clawt_test_remove_tree(dir);
}


/* ── integration and connector ───────────────────────────────────── */

static void
test_integration_validates(void)
{
	static const gchar *const refused[][2] = {
		{ "kind: integration\nstate: active\n", "when.integration" },
		{ "kind: integration\nintegration: phone\n", "when.state: is required" },
		{ "kind: integration\nintegration: phone\nstate: running\n",
		  "active or inactive" },
		{ "kind: connector\nconnector: books\n",
		  "give state, expires_within, or both" },
		{ "kind: connector\nconnector: books\nstate: ready\n",
		  "connected, disconnected or expired" },
		{ "kind: connector\nconnector: books\nexpires_within: soon\n",
		  "when.expires_within" },
		{ "kind: connector\nconnector: books\nstate: connected\n"
		  "token: x\n", "unknown field" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(refused); i++) {
		GError *error = NULL;
		JsonNode *node = eval_leaf(refused[i][0], NULL, NULL, TRUE, &error);

		g_assert_null(node);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);

		if (strstr(error->message, refused[i][1]) == NULL)
			g_error("case %u: \"%s\" does not mention \"%s\"", i,
			        error->message, refused[i][1]);

		g_clear_error(&error);
	}
}

static void
test_integration_states(void)
{
	g_autoptr(JsonObject) on = facts_from(
		"{\"integration\": {\"exists\": true, \"bound\": true, "
		"\"enabled\": true}}");
	g_autoptr(JsonObject) off = facts_from(
		"{\"integration\": {\"exists\": true, \"bound\": true, "
		"\"enabled\": false}}");
	g_autoptr(JsonObject) elsewhere = facts_from(
		"{\"integration\": {\"exists\": true, \"bound\": false, "
		"\"enabled\": true}}");
	g_autoptr(JsonObject) nowhere = facts_from(
		"{\"integration\": {\"exists\": false}}");
	GError *error = NULL;
	JsonNode *node;

	node = eval_leaf("kind: integration\nintegration: phone\nstate: active\n",
	                 NULL, on, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	node = eval_leaf("kind: integration\nintegration: phone\n"
	                 "state: inactive\n",
	                 NULL, on, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "false");
	json_node_unref(node);

	node = eval_leaf("kind: integration\nintegration: phone\n"
	                 "state: inactive\n",
	                 NULL, off, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	node = eval_leaf("kind: integration\nintegration: phone\n"
	                 "state: inactive\n",
	                 NULL, elsewhere, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	/* a name nobody has is not "inactive" */
	node = eval_leaf("kind: integration\nintegration: phnoe\n"
	                 "state: inactive\n",
	                 NULL, nowhere, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);

	/* your own is yours; somebody else's is a fleet read */
	node = eval_leaf("kind: integration\nintegration: phone\n"
	                 "agent: researcher\nstate: active\n",
	                 NULL, on, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);

	node = eval_leaf("kind: integration\nintegration: phone\n"
	                 "agent: other\nstate: active\n",
	                 NULL, on, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(leaf_error(node), "condition.fleet=allow"));
	json_node_unref(node);

	node = eval_leaf("kind: integration\nintegration: phone\n"
	                 "agent: other\nstate: active\n",
	                 NULL, on, TRUE, &error);
	g_assert_cmpstr(result_of(node), ==, "true");
	json_node_unref(node);
}

/* A connector fact whose token expires @in_seconds from now (0: never). */
static JsonObject *
connector_fact(
	gboolean connected,
	gboolean enabled,
	gint64   in_seconds,
	gboolean renewable
){
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	g_autofree gchar *json = g_strdup_printf(
		"{\"connector\": {\"exists\": true, \"bound\": true, "
		"\"enabled\": %s, \"connected\": %s, \"expires_at\": %"
		G_GINT64_FORMAT ", \"renewable\": %s}}",
		enabled ? "true" : "false", connected ? "true" : "false",
		in_seconds != 0 ? now + in_seconds : (gint64)0,
		renewable ? "true" : "false");

	return facts_from(json);
}

static const gchar *
connector_state(
	JsonObject  *facts,
	const gchar *yaml
){
	GError *error = NULL;
	JsonNode *node = eval_leaf(yaml, NULL, facts, FALSE, &error);
	static gchar answer[64];

	g_assert_no_error(error);
	g_snprintf(answer, sizeof(answer), "%s/%s", result_of(node),
	           json_object_get_string_member(leaf_value(node), "state"));
	json_node_unref(node);

	return answer;
}

static void
test_connector_states(void)
{
	static const gchar connected[] =
		"kind: connector\nconnector: books\nstate: connected\n";
	static const gchar week[] =
		"kind: connector\nconnector: books\nexpires_within: 7d\n";
	g_autoptr(JsonObject) forever = connector_fact(TRUE, TRUE, 0, FALSE);
	g_autoptr(JsonObject) soon = connector_fact(TRUE, TRUE, 3 * 86400, FALSE);
	g_autoptr(JsonObject) later = connector_fact(TRUE, TRUE, 30 * 86400,
	                                             FALSE);
	g_autoptr(JsonObject) renews = connector_fact(TRUE, TRUE, 3 * 86400,
	                                              TRUE);
	g_autoptr(JsonObject) gone = connector_fact(TRUE, TRUE, -3600, FALSE);
	g_autoptr(JsonObject) unsigned_in = connector_fact(FALSE, TRUE, 0, FALSE);
	g_autoptr(JsonObject) switched_off = connector_fact(TRUE, FALSE, 0, FALSE);
	g_autoptr(JsonObject) nowhere = facts_from(
		"{\"connector\": {\"exists\": false}}");
	GError *error = NULL;
	JsonNode *node;

	g_assert_cmpstr(connector_state(forever, connected), ==, "true/connected");
	g_assert_cmpstr(connector_state(forever, week), ==, "false/connected");
	g_assert_cmpstr(connector_state(soon, connected), ==, "true/connected");
	g_assert_cmpstr(connector_state(soon, week), ==, "true/connected");
	g_assert_cmpstr(connector_state(later, week), ==, "false/connected");
	/* a token that renews itself is not about to stop */
	g_assert_cmpstr(connector_state(renews, week), ==, "false/connected");
	g_assert_cmpstr(connector_state(gone, connected), ==, "false/expired");
	g_assert_cmpstr(connector_state(gone, week), ==, "true/expired");
	g_assert_cmpstr(connector_state(gone,
	                                "kind: connector\nconnector: books\n"
	                                "state: expired\n"),
	                ==, "true/expired");
	g_assert_cmpstr(connector_state(unsigned_in,
	                                "kind: connector\nconnector: books\n"
	                                "state: disconnected\n"),
	                ==, "true/disconnected");
	g_assert_cmpstr(connector_state(unsigned_in, week), ==,
	                "false/disconnected");
	g_assert_cmpstr(connector_state(switched_off, connected), ==,
	                "false/disconnected");
	/* both: both must hold */
	g_assert_cmpstr(connector_state(soon,
	                                "kind: connector\nconnector: books\n"
	                                "state: connected\nexpires_within: 1d\n"),
	                ==, "false/connected");

	node = eval_leaf(connected, NULL, nowhere, FALSE, &error);
	g_assert_cmpstr(result_of(node), ==, "error");
	json_node_unref(node);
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
	g_test_add_func("/condition-leaves/venture/validates",
	                test_venture_validates);
	g_test_add_func("/condition-leaves/venture/compares",
	                test_venture_compares_the_count);
	g_test_add_func("/condition-leaves/venture/url", test_venture_url);
	g_test_add_func("/condition-leaves/venture/contract",
	                test_venture_contract_has_a_total);
	g_test_add_func("/condition-leaves/venture/http",
	                test_venture_counts_over_http);
	g_test_add_func("/condition-leaves/venture/own-token",
	                test_venture_reads_as_the_agent);
	g_test_add_func("/condition-leaves/usage/validates",
	                test_usage_validates);
	g_test_add_func("/condition-leaves/usage/measures", test_usage_measures);
	g_test_add_func("/condition-leaves/usage/fleet-read",
	                test_usage_is_a_fleet_read);
	g_test_add_func("/condition-leaves/usage/spend",
	                test_usage_spend_is_the_caps_figure);
	g_test_add_func("/condition-leaves/integration/validates",
	                test_integration_validates);
	g_test_add_func("/condition-leaves/integration/states",
	                test_integration_states);
	g_test_add_func("/condition-leaves/connector/states",
	                test_connector_states);

	return g_test_run();
}
