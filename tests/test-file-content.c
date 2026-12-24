/*
 * test-file-content.c - A file leaf that reads the file
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon reads the bytes.  These cases hand the leaf either those
 * bytes, through the same open a stat uses, or the text a fact would
 * carry, and check the comparison.  A miss is false.  A file that
 * cannot be judged -- not UTF-8, over 1 MiB, a link out of the
 * workspace -- is an error.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawt-test-util.h"

#include "wait/clawt-condition-private.h"
#include "wait/clawt-wait.h"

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

static gboolean
wants_content(
	JsonObject *fields
){
	return json_object_has_member(fields, "contains") ||
	       json_object_has_member(fields, "matches") ||
	       json_object_has_member(fields, "lines_matching") ||
	       json_object_has_member(fields, "table") ||
	       json_object_has_member(fields, "json_path") ||
	       json_object_has_member(fields, "yaml_path");
}

/* The daemon's file query, narrowed to the read this suite cares about. */
static JsonObject *
query_read(
	ClawtConditionContext *ctx,
	const gchar           *kind,
	JsonObject            *fields,
	gpointer               user_data,
	GError               **error
){
	const gchar *workspace = user_data;
	const gchar *path;
	gboolean exists = FALSE;
	gint64 size = 0;
	gint64 mtime = 0;
	JsonObject *fact;
	g_autofree gchar *text = NULL;

	(void)ctx;

	if (g_strcmp0(kind, "file") != 0 || fields == NULL ||
	    !json_object_has_member(fields, "path")) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "no file path");
		return NULL;
	}

	path = json_object_get_string_member(fields, "path");

	if (!clawt_wait_stat_in_workspace(workspace, path, &exists, &size,
	                                  &mtime, error))
		return NULL;

	fact = json_object_new();
	json_object_set_boolean_member(fact, "exists", exists);
	json_object_set_int_member(fact, "size", size);
	json_object_set_int_member(fact, "mtime", mtime);
	json_object_set_int_member(fact, "count", exists ? 1 : 0);

	if (wants_content(fields) && exists) {
		if (!clawt_wait_read_in_workspace(workspace, path, &text, error)) {
			json_object_unref(fact);
			return NULL;
		}

		if (text == NULL)
			json_object_set_boolean_member(fact, "exists", FALSE);
		else
			json_object_set_string_member(fact, "content", text);
	}

	return fact;
}

static JsonNode *
eval_yaml(
	const gchar *yaml,
	JsonObject  *facts,
	GError     **error
){
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(ClawtConditionContext) ctx = NULL;

	tree = clawt_condition_parse_yaml(yaml, error);

	if (tree == NULL || !clawt_condition_validate(tree, "when", error))
		return NULL;

	ctx = clawt_condition_context_new("hornbill");

	if (facts != NULL)
		clawt_condition_context_set_query(ctx, query_fact, facts);

	return clawt_condition_evaluate(tree, ctx, NULL, error);
}

static JsonNode *
eval_text(
	const gchar *yaml,
	const gchar *content,
	gboolean     exists,
	GError     **error
){
	g_autoptr(JsonObject) fact = json_object_new();
	g_autoptr(JsonObject) table = json_object_new();

	json_object_set_boolean_member(fact, "exists", exists);
	json_object_set_int_member(fact, "size",
	                           content != NULL ? (gint64)strlen(content) : 0);
	json_object_set_int_member(fact, "mtime", 1);
	json_object_set_int_member(fact, "count", exists ? 1 : 0);

	if (content != NULL)
		json_object_set_string_member(fact, "content", content);

	json_object_set_object_member(table, "file", g_steal_pointer(&fact));

	return eval_yaml(yaml, table, error);
}

static JsonNode *
eval_disk(
	const gchar *yaml,
	const gchar *workspace,
	GError     **error
){
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(ClawtConditionContext) ctx = NULL;

	tree = clawt_condition_parse_yaml(yaml, error);

	if (tree == NULL || !clawt_condition_validate(tree, "when", error))
		return NULL;

	ctx = clawt_condition_context_new("hornbill");
	clawt_condition_context_set_query(ctx, query_read, (gpointer)workspace);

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
value_of(
	JsonNode *node
){
	JsonArray *leaves;
	JsonObject *leaf;

	leaves = json_object_get_array_member(json_node_get_object(node),
	                                      "leaves");
	leaf = json_array_get_object_element(leaves, 0);

	return json_object_get_object_member(leaf, "value");
}

static const gchar *
error_of(
	JsonNode *node
){
	JsonArray *leaves;
	JsonObject *leaf;

	leaves = json_object_get_array_member(json_node_get_object(node),
	                                      "leaves");
	leaf = json_array_get_object_element(leaves, 0);

	if (!json_object_has_member(leaf, "error"))
		return "";

	return json_object_get_string_member(leaf, "error");
}

static gint64
content_count_of(
	JsonNode *node
){
	JsonObject *value = value_of(node);

	g_assert_nonnull(value);

	return json_object_get_int_member(value, "content_count");
}

static void
test_contains(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	const gchar *text = "Beef\nBacon\n";

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"contains: beef\n",
		text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
	g_clear_pointer(&node, json_node_unref);

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"contains: beef\n"
		"ignore_case: true\n",
		text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(content_count_of(node), ==, 1);
	g_clear_pointer(&node, json_node_unref);

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"contains: Bacon\n",
		text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_nonnull(strstr(json_object_get_string_member(value_of(node),
	                                                      "lines"),
	                        "Bacon"));
	g_clear_pointer(&node, json_node_unref);

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"contains: beef\n"
		"ignore_case: true\n",
		NULL, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
}

static void
test_matches(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	const gchar *text = "Beef\nBacon\n";

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"matches: \"^Bacon\"\n",
		text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(content_count_of(node), ==, 1);
	g_clear_pointer(&node, json_node_unref);

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"matches: \"^beef\"\n",
		text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
}

static void
test_lines_matching(void)
{
	static const struct {
		const gchar *op;
		gint64       count;
		const gchar *result;
	} cases[] = {
		{ "eq", 3, "true" },
		{ "eq", 2, "false" },
		{ "ne", 2, "true" },
		{ "ne", 3, "false" },
		{ "gt", 2, "true" },
		{ "gt", 3, "false" },
		{ "gte", 3, "true" },
		{ "gte", 4, "false" },
		{ "lt", 4, "true" },
		{ "lt", 3, "false" },
		{ "lte", 3, "true" },
		{ "lte", 2, "false" },
		{ ">=", 3, "true" },
		{ ">", 2, "true" },
		{ "==", 3, "true" },
		{ "<=", 3, "true" },
		{ "<", 4, "true" },
		{ "!=", 3, "false" },
		{ "!=", 0, "true" }
	};
	const gchar *text = "row a\nskip\nrow b\nrow c\n";
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GError) error = NULL;
		g_autoptr(JsonNode) node = NULL;
		g_autofree gchar *yaml = g_strdup_printf(
			"kind: file\n"
			"path: watchlist.org\n"
			"lines_matching: \"^row\"\n"
			"count: %" G_GINT64_FORMAT "\n"
			"count_op: \"%s\"\n",
			cases[i].count, cases[i].op);

		node = eval_text(yaml, text, TRUE, &error);

		if (error != NULL || node == NULL ||
		    g_strcmp0(result_of(node), cases[i].result) != 0)
			g_error("lines_matching %s %" G_GINT64_FORMAT
			        " wanted %s got %s (%s)",
			        cases[i].op, cases[i].count, cases[i].result,
			        node != NULL ? result_of(node) : "none",
			        error != NULL ? error->message : "ok");
	}
}

static void
assert_rows(
	const gchar *text,
	gint64       count,
	const gchar *result
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *yaml = g_strdup_printf(
		"kind: file\n"
		"path: watchlist.org\n"
		"table: org\n"
		"count: %" G_GINT64_FORMAT "\n"
		"count_op: \"==\"\n",
		count);

	node = eval_text(yaml, text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, result);
	g_assert_cmpint(content_count_of(node), ==, count);
}

static void
test_org_table(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;

	/* No table at all: 0 data rows. */
	assert_rows("nothing here\n", 0, "true");

	/*
	 * No separator, so the only row is data.  There is no header to
	 * drop when the table never drew a line under one.
	 */
	assert_rows("| Item | Target |\n", 1, "true");

	assert_rows("| Item | Target |\n|------+--------|\n", 0, "true");

	assert_rows("| Item | Target |\n"
	            "|------+--------|\n"
	            "| beef | 12 |\n"
	            "| bacon | 8 |\n",
	            2, "true");

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"table: org\n"
		"count: 1\n"
		"count_op: \">=\"\n",
		"| Item | Target |\n|------+--------|\n",
		TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
	g_assert_cmpint(content_count_of(node), ==, 0);
}

static void
test_markdown_and_csv(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;

	node = eval_text(
		"kind: file\n"
		"path: watchlist.md\n"
		"table: markdown\n"
		"count: 1\n"
		"count_op: \"==\"\n",
		"| item | target |\n| --- | --- |\n| beef | 12 |\n",
		TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(content_count_of(node), ==, 1);
	g_assert_nonnull(strstr(json_object_get_string_member(value_of(node),
	                                                      "lines"),
	                        "beef"));
	g_clear_pointer(&node, json_node_unref);

	node = eval_text(
		"kind: file\n"
		"path: watchlist.csv\n"
		"table: csv\n"
		"count: 2\n"
		"count_op: \"==\"\n",
		"item,target\nbeef,12\nbacon,8\n",
		TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(content_count_of(node), ==, 2);
	g_clear_pointer(&node, json_node_unref);

	node = eval_text(
		"kind: file\n"
		"path: watchlist.csv\n"
		"table: csv\n"
		"count: 0\n"
		"count_op: \"==\"\n",
		"item,target\n",
		TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(content_count_of(node), ==, 0);
}

static void
test_bad_regex_and_combinations(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtCondition) tree = NULL;

	tree = clawt_condition_parse_yaml(
		"kind: file\n"
		"path: watchlist.org\n"
		"matches: \"(\"\n",
		&error);
	g_assert_no_error(error);
	g_assert_false(clawt_condition_validate(tree, "when", &error));
	g_assert_nonnull(strstr(error->message, "matches"));
	g_assert_nonnull(strstr(error->message, "bad regex"));
	g_clear_error(&error);
	g_clear_pointer(&tree, clawt_condition_unref);

	tree = clawt_condition_parse_yaml(
		"kind: file\n"
		"path: watchlist.org\n"
		"lines_matching: \"[\"\n",
		&error);
	g_assert_no_error(error);
	g_assert_false(clawt_condition_validate(tree, "when", &error));
	g_assert_nonnull(strstr(error->message, "lines_matching"));
	g_clear_error(&error);
	g_clear_pointer(&tree, clawt_condition_unref);

	tree = clawt_condition_parse_yaml(
		"kind: file\n"
		"path: watchlist.org\n"
		"ignore_case: true\n",
		&error);
	g_assert_no_error(error);
	g_assert_false(clawt_condition_validate(tree, "when", &error));
	g_assert_nonnull(strstr(error->message, "ignore_case"));
	g_clear_error(&error);
	g_clear_pointer(&tree, clawt_condition_unref);

	tree = clawt_condition_parse_yaml(
		"kind: file\n"
		"glob: \"*.org\"\n"
		"contains: beef\n",
		&error);
	g_assert_no_error(error);
	g_assert_false(clawt_condition_validate(tree, "when", &error));
	g_assert_nonnull(strstr(error->message, "glob"));
	g_clear_error(&error);
	g_clear_pointer(&tree, clawt_condition_unref);

	tree = clawt_condition_parse_yaml(
		"kind: file\n"
		"path: watchlist.org\n"
		"exists: false\n"
		"contains: beef\n",
		&error);
	g_assert_no_error(error);
	g_assert_false(clawt_condition_validate(tree, "when", &error));
	g_assert_nonnull(strstr(error->message, "exists"));
	g_clear_error(&error);
	g_clear_pointer(&tree, clawt_condition_unref);

	tree = clawt_condition_parse_yaml(
		"kind: file\n"
		"path: watchlist.org\n"
		"table: html\n",
		&error);
	g_assert_no_error(error);
	g_assert_false(clawt_condition_validate(tree, "when", &error));
	g_assert_nonnull(strstr(error->message, "table"));
}

static void
test_a_long_line_is_an_error(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *text = g_strnfill(2049, 'a');

	/*
	 * The bound lives in the evaluator.  The fact is already text;
	 * the match is what is refused, not the read.
	 */
	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"matches: a\n",
		text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "2048"));
}

/*
 * On a2502861 this was FALSE.  g_regex_match() drops the GError, and
 * PCRE2 reports its match limit (catastrophic backtracking) as FALSE
 * plus that error.  A line of a's that does match `(a+)+$` does not
 * hit the limit; the trailing byte that makes it fail does.
 *
 * The deadline is not injectable from a test.  It is the monotonic
 * clock at the start of the match plus the leaf timeout, and a timeout
 * under one second is read back as the 30-second default.  ctx->now_us
 * is the condition's "now" and does not move while the match runs.
 * The cancellable is the stop the runner sets, so that is the case
 * beside this one.
 */
static void
test_a_match_limit_is_an_error(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *text = g_strnfill(2048, 'a');

	text[2047] = 'b';

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"matches: \"(a+)+$\"\n",
		text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "regex match aborted"));
	g_assert_nonnull(strstr(error_of(node), "match limit"));
	g_clear_pointer(&node, json_node_unref);

	node = eval_text(
		"kind: file\n"
		"path: watchlist.org\n"
		"lines_matching: \"(a+)+$\"\n"
		"count: 1\n"
		"count_op: \">=\"\n",
		text, TRUE, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "regex match aborted"));
}

/*
 * A cancellable already tripped.  The match also rechecks it every
 * 256 lines; that is the same predicate, and a test cannot cancel
 * between two lines without a seam.  The pre-check is what fires here.
 */
static void
test_a_cancelled_match_is_an_error(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(ClawtConditionContext) ctx = NULL;
	g_autoptr(GCancellable) cancel = NULL;
	g_autoptr(JsonObject) fact = json_object_new();
	g_autoptr(JsonObject) table = json_object_new();
	g_autofree gchar *text = NULL;
	GString *body = g_string_new("");
	guint i;

	for (i = 0; i < 256; i++)
		g_string_append(body, "a\n");

	text = g_string_free(body, FALSE);
	json_object_set_boolean_member(fact, "exists", TRUE);
	json_object_set_int_member(fact, "size", (gint64)strlen(text));
	json_object_set_int_member(fact, "mtime", 1);
	json_object_set_int_member(fact, "count", 1);
	json_object_set_string_member(fact, "content", text);
	json_object_set_object_member(table, "file", g_steal_pointer(&fact));

	tree = clawt_condition_parse_yaml(
		"kind: file\n"
		"path: watchlist.org\n"
		"matches: \"^a$\"\n",
		&error);
	g_assert_no_error(error);
	g_assert_true(clawt_condition_validate(tree, "when", &error));
	g_assert_no_error(error);

	ctx = clawt_condition_context_new("hornbill");
	clawt_condition_context_set_query(ctx, query_fact, table);
	cancel = g_cancellable_new();
	g_cancellable_cancel(cancel);
	clawt_condition_context_set_cancellable(ctx, cancel);

	node = clawt_condition_evaluate(tree, ctx, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "cancelled"));
}

static gchar *
make_workspace(void)
{
	gchar *dir = g_dir_make_tmp("clawt-file-content-XXXXXX", NULL);

	g_assert_nonnull(dir);

	return dir;
}

static void
test_disk_reads(void)
{
	g_autofree gchar *workspace = make_workspace();
	g_autofree gchar *path = g_build_filename(workspace, "watchlist.org",
	                                         NULL);
	g_autofree gchar *link = g_build_filename(workspace, "escape", NULL);
	g_autofree gchar *big = g_build_filename(workspace, "big.txt", NULL);
	g_autofree gchar *bad = g_build_filename(workspace, "bad.txt", NULL);
	g_autofree gchar *exact = g_build_filename(workspace, "exact.txt", NULL);
	g_autofree gchar *buf = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	const gchar *row = "| Item | Target |\r\n|------+--------|\r\n"
	                   "| beef | 12 |\r\n";

	g_assert_true(g_file_set_contents(path, row, -1, &error));
	g_assert_no_error(error);
	g_assert_true(clawt_wait_read_in_workspace(workspace, "watchlist.org",
	                                           &text, &error));
	g_assert_no_error(error);
	g_assert_nonnull(text);
	g_assert_null(strchr(text, '\r'));
	g_assert_nonnull(strstr(text, "| beef | 12 |\n"));
	g_clear_pointer(&text, g_free);

	node = eval_disk(
		"kind: file\n"
		"path: watchlist.org\n"
		"table: org\n"
		"count: 1\n"
		"count_op: \">=\"\n",
		workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_assert_cmpint(content_count_of(node), ==, 1);
	g_clear_pointer(&node, json_node_unref);

	g_assert_true(g_file_set_contents(
		path, "| Item | Target |\n|------+--------|\n", -1, &error));
	node = eval_disk(
		"kind: file\n"
		"path: watchlist.org\n"
		"table: org\n"
		"count: 1\n"
		"count_op: \">=\"\n",
		workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
	g_assert_cmpint(content_count_of(node), ==, 0);
	g_clear_pointer(&node, json_node_unref);

	node = eval_disk(
		"kind: file\n"
		"path: missing.org\n"
		"contains: beef\n",
		workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
	g_clear_pointer(&node, json_node_unref);

	g_assert_true(g_file_set_contents(bad, "ok\xff\n", 4, &error));
	node = eval_disk(
		"kind: file\n"
		"path: bad.txt\n"
		"contains: ok\n",
		workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "UTF-8"));
	g_clear_pointer(&node, json_node_unref);

	buf = g_malloc(2 * 1024 * 1024);
	memset(buf, 'a', 2 * 1024 * 1024);
	g_assert_true(g_file_set_contents(big, buf, 2 * 1024 * 1024, &error));
	node = eval_disk(
		"kind: file\n"
		"path: big.txt\n"
		"contains: a\n",
		workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "1 MiB"));
	g_clear_pointer(&node, json_node_unref);
	g_free(buf);
	buf = NULL;

	buf = g_malloc(CLAWT_FILE_CONTENT_MAX);
	memset(buf, 'b', CLAWT_FILE_CONTENT_MAX);
	g_assert_true(g_file_set_contents(exact, buf, (gssize)CLAWT_FILE_CONTENT_MAX,
	                                  &error));
	node = eval_disk(
		"kind: file\n"
		"path: exact.txt\n"
		"contains: b\n",
		workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_clear_pointer(&node, json_node_unref);

	g_assert_cmpint(symlink("/etc/passwd", link), ==, 0);
	node = eval_disk(
		"kind: file\n"
		"path: escape\n"
		"contains: root\n",
		workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "symbolic link"));

	g_unlink(path);
	g_unlink(link);
	g_unlink(big);
	g_unlink(bad);
	g_unlink(exact);
	g_rmdir(workspace);
}

/*
 * A FIFO in a workspace is refused, not opened for a read that waits
 * for a writer (VENTURE #743).  open() of a FIFO for reading blocks
 * until somebody opens it for writing, and the probe runs on the
 * daemon's main loop, so `mkfifo out.log` hung the whole daemon.  The
 * looks run in a subprocess with a timeout, so a regression fails
 * here rather than hanging the suite.
 */
static void
test_a_fifo_is_refused(void)
{
	if (g_test_subprocess()) {
		g_autofree gchar *workspace = make_workspace();
		g_autofree gchar *fifo = g_build_filename(workspace, "out.log",
		                                         NULL);
		g_autofree gchar *sub = g_build_filename(workspace, "sub", NULL);
		g_autofree gchar *text = NULL;
		g_autoptr(GError) error = NULL;
		gboolean exists = TRUE;
		gint64 size = -1;
		gint64 mtime = -1;
		gboolean missing = FALSE;
		int fd;

		g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);

		g_assert_false(clawt_wait_stat_in_workspace(
			workspace, "out.log", &exists, &size, &mtime, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
		g_assert_nonnull(strstr(error->message, "not a regular file"));
		g_clear_error(&error);

		g_assert_false(clawt_wait_read_in_workspace(workspace, "out.log",
		                                            &text, &error));
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
		g_assert_null(text);
		g_clear_error(&error);

		fd = clawt_wait_open_in_workspace(workspace, "out.log", FALSE,
		                                  &missing, &error);
		g_assert_cmpint(fd, ==, -1);
		g_assert_false(missing);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
		g_clear_error(&error);

		/* A directory is still something a stat can answer about. */
		g_assert_cmpint(g_mkdir(sub, 0700), ==, 0);
		g_assert_true(clawt_wait_stat_in_workspace(
			workspace, "sub", &exists, &size, &mtime, &error));
		g_assert_no_error(error);
		g_assert_true(exists);

		clawt_test_remove_tree(workspace);
		return;
	}

	g_test_trap_subprocess(NULL, 10 * G_USEC_PER_SEC,
	                       G_TEST_SUBPROCESS_DEFAULT);
	g_test_trap_assert_passed();
}

/*
 * json_path and yaml_path are the stdout_json probe.  The file is a
 * temp file.  A hit is true, a missing name is false, a step through
 * a string is an error, and a file that does not parse is an error.
 * The size bound is the same 1 MiB read the other content checks use.
 */
static void
test_structured_probe(const gchar *field, const gchar *suffix)
{
	g_autofree gchar *workspace = make_workspace();
	g_autofree gchar *name = g_strdup_printf("items.%s", suffix);
	g_autofree gchar *path = g_build_filename(workspace, name, NULL);
	g_autofree gchar *bad_name = g_strdup_printf("bad.%s", suffix);
	g_autofree gchar *bad_path = g_build_filename(workspace, bad_name, NULL);
	g_autofree gchar *big_name = g_strdup_printf("big.%s", suffix);
	g_autofree gchar *big_path = g_build_filename(workspace, big_name, NULL);
	g_autofree gchar *buf = NULL;
	g_autofree gchar *yaml = NULL;
	const gchar *good;
	const gchar *malformed;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(ClawtCondition) tree = NULL;

	if (g_strcmp0(suffix, "json") == 0) {
		good = "{\"items\":{\"length\":3},\"name\":\"x\"}\n";
		malformed = "{\n";
	} else {
		good = "items:\n  length: 3\nname: x\n";
		malformed = "items:\n\tlength: 1\n";
	}

	g_assert_true(g_file_set_contents(path, good, -1, &error));
	g_assert_no_error(error);

	yaml = g_strdup_printf(
		"kind: file\n"
		"path: %s\n"
		"%s: \"items.length >= 1\"\n",
		name, field);
	node = eval_disk(yaml, workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "true");
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&yaml, g_free);

	/* `length` of a list is how many it holds (#1001) */
	{
		static const struct {
			const gchar *probe;
			const gchar *result;
		} probes[] = {
			{ "list.length eq 2", "true" }, { "list.length > 2", "false" },
			{ "none.length eq 0", "true" }, { "list[0].length eq 1", "true" },
			{ "list.length.x eq 1", "error" }
		};
		g_autofree gchar *list_name = g_strdup_printf("list.%s", suffix);
		g_autofree gchar *list_path = g_build_filename(workspace, list_name,
		                                               NULL);
		guint i;

		g_assert_true(g_file_set_contents(
			list_path, "{\"list\": [[1], 2], \"none\": []}\n", -1, &error));
		g_assert_no_error(error);

		for (i = 0; i < G_N_ELEMENTS(probes); i++) {
			yaml = g_strdup_printf("kind: file\npath: %s\n%s: \"%s\"\n",
			                       list_name, field, probes[i].probe);
			node = eval_disk(yaml, workspace, &error);
			g_assert_no_error(error);
			g_test_message("%s", probes[i].probe);
			g_assert_cmpstr(result_of(node), ==, probes[i].result);
			g_clear_pointer(&node, json_node_unref);
			g_clear_pointer(&yaml, g_free);
		}
	}

	yaml = g_strdup_printf(
		"kind: file\n"
		"path: %s\n"
		"%s: \"items.missing eq 1\"\n",
		name, field);
	node = eval_disk(yaml, workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "false");
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&yaml, g_free);

	yaml = g_strdup_printf(
		"kind: file\n"
		"path: %s\n"
		"%s: \"name.extra eq 1\"\n",
		name, field);
	node = eval_disk(yaml, workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "wrong type"));
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&yaml, g_free);

	g_assert_true(g_file_set_contents(bad_path, malformed, -1, &error));
	g_assert_no_error(error);
	yaml = g_strdup_printf(
		"kind: file\n"
		"path: %s\n"
		"%s: \"items.length >= 1\"\n",
		bad_name, field);
	node = eval_disk(yaml, workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_cmpstr(error_of(node), !=, "");
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&yaml, g_free);

	buf = g_malloc(CLAWT_FILE_CONTENT_MAX + 1);
	memset(buf, 'a', CLAWT_FILE_CONTENT_MAX + 1);
	g_assert_true(g_file_set_contents(
		big_path, buf, (gssize)(CLAWT_FILE_CONTENT_MAX + 1), &error));
	g_assert_no_error(error);
	yaml = g_strdup_printf(
		"kind: file\n"
		"path: %s\n"
		"%s: \"items.length >= 1\"\n",
		big_name, field);
	node = eval_disk(yaml, workspace, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(result_of(node), ==, "error");
	g_assert_nonnull(strstr(error_of(node), "1 MiB"));
	g_clear_pointer(&node, json_node_unref);
	g_clear_pointer(&yaml, g_free);

	yaml = g_strdup_printf(
		"kind: file\n"
		"path: %s\n"
		"%s: \"items[ eq 1\"\n",
		name, field);
	tree = clawt_condition_parse_yaml(yaml, &error);
	g_assert_no_error(error);
	g_assert_false(clawt_condition_validate(tree, "when", &error));
	g_assert_nonnull(strstr(error->message, field));
	g_assert_nonnull(strstr(error->message, "dotted path"));
	g_clear_error(&error);
	g_clear_pointer(&tree, clawt_condition_unref);
	g_clear_pointer(&yaml, g_free);

	if (g_strcmp0(field, "json_path") == 0) {
		yaml = g_strdup(
			"kind: file\n"
			"path: items.json\n"
			"json_path:\n"
			"  path: items.length\n"
			"  op: \">=\"\n"
			"  value: 1\n");
		node = eval_disk(yaml, workspace, &error);
		g_assert_no_error(error);
		g_assert_cmpstr(result_of(node), ==, "true");
		g_clear_pointer(&node, json_node_unref);
		g_clear_pointer(&yaml, g_free);

		yaml = g_strdup(
			"kind: file\n"
			"path: items.json\n"
			"json_path: \"items.length >= 1\"\n"
			"yaml_path: \"items.length >= 1\"\n");
		tree = clawt_condition_parse_yaml(yaml, &error);
		g_assert_no_error(error);
		g_assert_false(clawt_condition_validate(tree, "when", &error));
		g_assert_nonnull(strstr(error->message, "yaml_path"));
		g_clear_error(&error);
		g_clear_pointer(&tree, clawt_condition_unref);
	}

	clawt_test_remove_tree(workspace);
}

static void
test_json_path(void)
{
	test_structured_probe("json_path", "json");
}

static void
test_yaml_path(void)
{
	test_structured_probe("yaml_path", "yaml");
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/file-content/contains", test_contains);
	g_test_add_func("/file-content/matches", test_matches);
	g_test_add_func("/file-content/lines-matching", test_lines_matching);
	g_test_add_func("/file-content/table-org", test_org_table);
	g_test_add_func("/file-content/table-markdown-csv", test_markdown_and_csv);
	g_test_add_func("/file-content/bad-regex", test_bad_regex_and_combinations);
	g_test_add_func("/file-content/long-line", test_a_long_line_is_an_error);
	g_test_add_func("/file-content/match-limit", test_a_match_limit_is_an_error);
	g_test_add_func("/file-content/cancelled", test_a_cancelled_match_is_an_error);
	g_test_add_func("/file-content/disk", test_disk_reads);
	g_test_add_func("/file-content/fifo-refused", test_a_fifo_is_refused);
	g_test_add_func("/file-content/json-path", test_json_path);
	g_test_add_func("/file-content/yaml-path", test_yaml_path);

	return g_test_run();
}
