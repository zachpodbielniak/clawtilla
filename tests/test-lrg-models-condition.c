/*
 * test-lrg-models-condition.c - Rows of a conditional routine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Hermetic: no daemon, no display.  The builder's rows, the engine's
 * YAML and the validation path are the same tree.
 */

#include <clawtilla.h>

#include "../clients/lrg/lrg-condition-model.c"

static const gchar *NESTED =
	"all:\n"
	"- kind: command\n"
	"  command: \"true\"\n"
	"  for: 2\n"
	"- not:\n"
	"    kind: url\n"
	"    url: https://example.com\n"
	"    status: 200\n";

static gchar *
yaml_of(JsonNode *node)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtCondition) tree = NULL;
	gchar *yaml;

	g_assert_nonnull(node);
	tree = clawt_condition_parse_json(node, "when", &error);
	g_assert_no_error(error);
	g_assert_true(clawt_condition_validate(tree, "when", &error));
	yaml = clawt_condition_to_yaml(tree, &error);
	g_assert_no_error(error);
	g_assert_nonnull(yaml);

	return yaml;
}

static void
test_nested_matches_engine(void)
{
	g_autoptr(ClawtCondition) parsed = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) from_engine = NULL;
	g_autoptr(ClawtLrgCondNode) rows = NULL;
	g_autoptr(JsonNode) from_rows = NULL;
	g_autofree gchar *engine_yaml = NULL;
	g_autofree gchar *row_yaml = NULL;

	parsed = clawt_condition_parse_yaml(NESTED, &error);
	g_assert_no_error(error);
	g_assert_true(clawt_condition_validate(parsed, "when", &error));
	from_engine = clawt_condition_to_json(parsed);
	engine_yaml = yaml_of(from_engine);

	rows = clawt_lrg_condition_new("all");
	{
		ClawtLrgCondNode *command = clawt_lrg_condition_add_leaf(rows);
		ClawtLrgCondNode *wrapped;
		const ClawtLrgCondField *fields;
		guint n = 0;
		guint i;

		command->for_n = 2;
		wrapped = clawt_lrg_condition_new("url");
		clawt_lrg_condition_toggle_not(&wrapped);
		fields = clawt_lrg_condition_fields(
			g_ptr_array_index(wrapped->children, 0), &n);

		for (i = 0; i < n; i++) {
			if (g_strcmp0(fields[i].name, "url") == 0)
				g_assert_true(clawt_lrg_condition_field_set(
					g_ptr_array_index(wrapped->children, 0),
					&fields[i], "https://example.com", &error));
			if (g_strcmp0(fields[i].name, "status") == 0)
				g_assert_true(clawt_lrg_condition_field_set(
					g_ptr_array_index(wrapped->children, 0),
					&fields[i], "200", &error));
		}

		g_assert_no_error(error);
		g_ptr_array_add(rows->children, wrapped);
	}

	from_rows = clawt_lrg_condition_to_json(rows);
	row_yaml = yaml_of(from_rows);
	g_assert_cmpstr(row_yaml, ==, engine_yaml);
}

static ClawtLrgCondForm
sample_form(ClawtLrgCondNode *when)
{
	ClawtLrgCondForm form;

	memset(&form, 0, sizeof(form));
	form.creating = TRUE;
	form.id = "gate";
	form.description = "When the check holds";
	form.instructions = "Say what changed.";
	form.agent = "serval";
	form.directory = "";
	form.model = "";
	form.schedule = "daily";
	form.at = "09:00";
	form.weekday = "monday";
	form.cron = "";
	form.every = "10m";
	form.fire = "on_change";
	form.cooldown = "1h";
	form.expires = "2026-12-31";
	form.jitter = "0";
	form.enabled = TRUE;
	form.max_failures = 3;
	form.max_runs = 4;
	form.error_limit = -1;
	form.when = when;

	return form;
}

static void
test_yaml_round_trip(void)
{
	g_autoptr(ClawtLrgCondNode) when = clawt_lrg_condition_new("command");
	ClawtLrgCondForm form = sample_form(when);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autoptr(JsonNode) again = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *left = NULL;
	g_autofree gchar *right = NULL;
	JsonNode *tree;

	payload = clawt_lrg_condition_payload(&form, &error);
	g_assert_no_error(error);
	g_assert_nonnull(payload);
	yaml = clawt_lrg_condition_document_to_yaml(
		json_node_get_object(payload), &error);
	g_assert_no_error(error);
	again = clawt_lrg_condition_document_from_yaml(yaml, &error);
	g_assert_no_error(error);
	tree = json_object_get_member(json_node_get_object(again), "when");
	left = yaml_of(json_object_get_member(json_node_get_object(payload),
					      "when"));
	right = yaml_of(tree);
	g_assert_cmpstr(left, ==, right);
	g_assert_cmpstr(json_object_get_string_member(
				json_node_get_object(again), "kind"),
			==, "conditional");
	g_assert_cmpstr(json_object_get_string_member(
				json_node_get_object(again), "every"),
			==, "10m");
}

/* A quoted command "true" must come back as text, not a boolean. */
static void
test_command_true_stays_a_string(void)
{
	g_autoptr(ClawtLrgCondNode) when = clawt_lrg_condition_new("command");
	ClawtLrgCondForm form = sample_form(when);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;
	g_autoptr(JsonNode) again = NULL;
	g_autofree gchar *yaml = NULL;
	JsonObject *tree;
	JsonNode *command;

	payload = clawt_lrg_condition_payload(&form, &error);
	g_assert_no_error(error);
	yaml = clawt_lrg_condition_document_to_yaml(
		json_node_get_object(payload), &error);
	g_assert_no_error(error);
	g_assert_nonnull(yaml);
	g_assert_nonnull(strstr(yaml, "command: 'true'"));
	again = clawt_lrg_condition_document_from_yaml(yaml, &error);
	g_assert_no_error(error);
	tree = json_node_get_object(json_object_get_member(
		json_node_get_object(again), "when"));
	command = json_object_get_member(tree, "command");
	g_assert_true(JSON_NODE_HOLDS_VALUE(command));
	g_assert_cmpstr(json_node_get_string(command), ==, "true");
}

static void
test_bad_regex_lands_on_its_row(void)
{
	g_autoptr(ClawtLrgCondNode) root = clawt_lrg_condition_new("all");
	ClawtLrgCondNode *good;
	ClawtLrgCondNode *bad;
	const ClawtLrgCondField *fields;
	guint n = 0;
	guint i;
	ClawtLrgCondForm form;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) payload = NULL;

	good = clawt_lrg_condition_add_leaf(root);
	bad = clawt_lrg_condition_add_leaf(root);
	(void)good;
	fields = clawt_lrg_condition_fields(bad, &n);

	for (i = 0; i < n; i++) {
		if (g_strcmp0(fields[i].name, "stdout_matches") == 0)
			g_assert_true(clawt_lrg_condition_field_set(
				bad, &fields[i], "[", &error));
	}

	g_assert_no_error(error);
	form = sample_form(root);
	payload = clawt_lrg_condition_payload(&form, &error);
	g_assert_null(payload);
	g_assert_nonnull(error);
	g_assert_null(good->error);
	g_assert_nonnull(bad->error);
	g_assert_nonnull(strstr(bad->error, "when.all[1].stdout_matches"));
	g_assert_cmpstr(bad->path, ==, "when.all[1]");
	g_assert_cmpstr(good->path, ==, "when.all[0]");
}

static void
test_marks_detroit(void)
{
	g_autoptr(GDateTime) utc = g_date_time_new_utc(2026, 11, 24, 14, 0, 0);
	g_autoptr(GDateTime) fired_at = g_date_time_new_utc(2026, 11, 24, 14, 4,
							   0);
	g_autoptr(JsonObject) history = json_object_new();
	JsonArray *checks = json_array_new();
	JsonObject *check;
	JsonObject *leaf;
	JsonObject *value;
	JsonNode *node;
	g_autoptr(GPtrArray) marks = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *list = NULL;
	ClawtLrgCondMark *mark;

	check = json_object_new();
	json_object_set_int_member(check, "at",
				   g_date_time_to_unix(utc) * G_USEC_PER_SEC);
	json_object_set_string_member(check, "result", "false");
	json_object_set_boolean_member(check, "fired", FALSE);
	leaf = json_object_new();
	json_object_set_string_member(leaf, "kind", "command");
	json_object_set_string_member(leaf, "result", "false");
	value = json_object_new();
	json_object_set_int_member(value, "exit", 0);
	json_object_set_member(leaf, "value",
			       json_node_init_object(json_node_alloc(), value));
	json_object_unref(value);
	{
		JsonArray *leaves = json_array_new();
		JsonNode *leaf_node = json_node_alloc();

		json_array_add_element(leaves,
				       json_node_init_object(leaf_node, leaf));
		json_object_unref(leaf);
		json_object_set_array_member(check, "leaves", leaves);
	}
	json_array_add_element(checks,
			       json_node_init_object(json_node_alloc(), check));
	json_object_unref(check);

	check = json_object_new();
	json_object_set_int_member(check, "at",
				   g_date_time_to_unix(fired_at) *
				   G_USEC_PER_SEC);
	json_object_set_string_member(check, "result", "true");
	json_object_set_boolean_member(check, "fired", TRUE);
	json_array_add_element(checks,
			       json_node_init_object(json_node_alloc(), check));
	json_object_unref(check);
	json_object_set_array_member(history, "checks", checks);

	node = json_node_alloc();
	json_node_init_object(node, history);
	marks = clawt_lrg_condition_marks(node, "America/Detroit", "gate");
	g_assert_cmpuint(marks->len, ==, 2);
	mark = g_ptr_array_index(marks, 0);
	g_assert_cmpstr(mark->day, ==, "2026-11-24");
	g_assert_cmpstr(mark->label, ==, "gate \302\267 09:00 false");
	g_assert_false(mark->fired);
	mark = g_ptr_array_index(marks, 1);
	g_assert_cmpstr(mark->label, ==, "gate \342\226\262 09:04 fire");
	g_assert_true(mark->fired);
	line = clawt_lrg_condition_marks_line(marks, "2026-11-24");
	g_assert_nonnull(strstr(line, "09:00"));
	g_assert_nonnull(strstr(line, "09:04"));
	g_assert_null(clawt_lrg_condition_marks_line(marks, "2026-11-25"));
	list = clawt_lrg_condition_list_line(node);
	g_assert_nonnull(strstr(list, "true"));
	g_assert_nonnull(strstr(list, "fire"));
	g_assert_nonnull(strstr(list, "2026-11-24 14:04Z"));
	json_node_unref(node);
}

static void
test_list_never_and_test_lines(void)
{
	g_autofree gchar *never = clawt_lrg_condition_list_line(NULL);
	g_autoptr(JsonObject) reply = json_object_new();
	JsonArray *leaves = json_array_new();
	JsonObject *leaf = json_object_new();
	JsonNode *node;
	g_autofree gchar *lines = NULL;

	g_assert_cmpstr(never, ==, "check never, fire never");
	json_object_set_string_member(leaf, "kind", "url");
	json_object_set_string_member(leaf, "result", "true");
	json_object_set_string_member(leaf, "value", "200");
	json_array_add_element(leaves,
			       json_node_init_object(json_node_alloc(), leaf));
	json_object_unref(leaf);
	json_object_set_array_member(reply, "leaves", leaves);
	json_object_set_boolean_member(reply, "fired", FALSE);
	node = json_node_alloc();
	json_node_init_object(node, reply);
	lines = clawt_lrg_condition_test_lines(node);
	g_assert_cmpstr(lines, ==, "url true 200");
	json_node_unref(node);
}

static void
test_days_and_tristate(void)
{
	g_autoptr(ClawtLrgCondNode) node = clawt_lrg_condition_new("file");
	const ClawtLrgCondField *fields;
	guint n = 0;
	guint i;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	JsonNode *value;

	fields = clawt_lrg_condition_fields(node, &n);

	for (i = 0; i < n; i++) {
		if (g_strcmp0(fields[i].name, "exists") == 0) {
			g_assert_true(clawt_lrg_condition_field_set(
				node, &fields[i], "false", &error));
			text = clawt_lrg_condition_field_text(node, &fields[i]);
			g_assert_cmpstr(text, ==, "false");
		}

		if (g_strcmp0(fields[i].name, "path") == 0)
			g_assert_true(clawt_lrg_condition_field_set(
				node, &fields[i], "/tmp/x", &error));
	}

	g_assert_no_error(error);
	g_clear_pointer(&node, clawt_lrg_condition_node_free);
	node = clawt_lrg_condition_new("time_window");
	fields = clawt_lrg_condition_fields(node, &n);

	for (i = 0; i < n; i++) {
		if (g_strcmp0(fields[i].name, "days") != 0)
			continue;

		g_assert_true(clawt_lrg_condition_field_set(
			node, &fields[i], "mon, tue", &error));
		value = json_object_get_member(node->fields, "days");
		g_assert_true(JSON_NODE_HOLDS_ARRAY(value));
		g_assert_cmpuint(json_array_get_length(
					 json_node_get_array(value)),
				 ==, 2);
	}
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/condition/nested", test_nested_matches_engine);
	g_test_add_func("/condition/yaml", test_yaml_round_trip);
	g_test_add_func("/condition/true-string",
			test_command_true_stays_a_string);
	g_test_add_func("/condition/regex", test_bad_regex_lands_on_its_row);
	g_test_add_func("/condition/marks", test_marks_detroit);
	g_test_add_func("/condition/lines", test_list_never_and_test_lines);
	g_test_add_func("/condition/fields", test_days_and_tristate);

	return g_test_run();
}
