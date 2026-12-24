/*
 * lrg-condition-model.c - Rows of a conditional routine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-lrg-condition-model.h. No libregnum and no GTK: the GTK
 * client compiles this file too, and tests/test-lrg-models-condition.c
 * includes it.
 */

#include "clawt-lrg-condition-model.h"

#include <string.h>

/* ── Shapes and fields ───────────────────────────────────────────── */

static const gchar *const shape_ids[] = {
	"all", "any", "not",
	"command", "script_file", "url", "file", "time_window",
	"agent", "computer", "task", "decision", "mailbox", "event",
	"routine", "git", "crispy", "venture", "usage", "integration",
	"connector",
	NULL
};

static const gchar *const shape_labels[] = {
	"All of", "Any of", "Not",
	"Command", "Script file", "URL", "File", "Time window",
	"Agent", "Computer", "Task", "Decision", "Mailbox", "Event",
	"Routine", "Git", "Crispy", "Venture", "Usage", "Integration",
	"Connector",
	NULL
};

static const gchar *const OPS =
	"eq,ne,gt,gte,lt,lte,contains";

#define F(name, label, kind, choices, hint) \
	{ name, label, kind, choices, hint }

static const ClawtLrgCondField command_fields[] = {
	F("command", "Command", CLAWT_LRG_CF_MONO, NULL,
	  "An argv, not a shell. Quoted the way a shell would quote it."),
	F("timeout", "Timeout", CLAWT_LRG_CF_STRING, NULL, "30s, 5m. Empty is 30s."),
	F("expect_exit", "Expect exit", CLAWT_LRG_CF_INT, NULL,
	  "Empty means a non-zero exit is an error, not a false condition."),
	F("stdout_matches", "Stdout matches", CLAWT_LRG_CF_STRING, NULL,
	  "A regex."),
	F("stdout_json", "Stdout JSON", CLAWT_LRG_CF_STRING, NULL,
	  "path op value. op is eq, ne, gt, gte, lt, lte or contains."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField script_fields[] = {
	F("path", "Path", CLAWT_LRG_CF_STRING, NULL,
	  "A file in the agent's workspace. Relative, no .."),
	F("args", "Arguments", CLAWT_LRG_CF_LINES, NULL, "One argument a line."),
	F("timeout", "Timeout", CLAWT_LRG_CF_STRING, NULL, "30s, 5m. Empty is 30s."),
	F("expect_exit", "Expect exit", CLAWT_LRG_CF_INT, NULL, NULL),
	F("stdout_matches", "Stdout matches", CLAWT_LRG_CF_STRING, NULL,
	  "A regex."),
	F("stdout_json", "Stdout JSON", CLAWT_LRG_CF_STRING, NULL,
	  "path op value."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField url_fields[] = {
	F("url", "URL", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("status", "Status", CLAWT_LRG_CF_INT, NULL, "Empty means any 2xx."),
	F("contains", "Contains", CLAWT_LRG_CF_STRING, NULL,
	  "Case-folded."),
	F("json", "JSON", CLAWT_LRG_CF_STRING, NULL, "path op value."),
	F("timeout", "Timeout", CLAWT_LRG_CF_STRING, NULL, "30s, 5m. Empty is 30s."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField file_fields[] = {
	F("path", "Path", CLAWT_LRG_CF_STRING, NULL, "One of path or glob."),
	F("glob", "Glob", CLAWT_LRG_CF_STRING, NULL,
	  "Names in one directory. It does not walk into children."),
	F("exists", "Exists", CLAWT_LRG_CF_TRISTATE, NULL, NULL),
	F("changed", "Changed", CLAWT_LRG_CF_TRISTATE, NULL,
	  "The first look records the size and mtime and does not fire."),
	F("mtime_within", "Modified within", CLAWT_LRG_CF_STRING, NULL,
	  "A duration, such as 1h."),
	F("count", "Count", CLAWT_LRG_CF_INT, NULL,
	  "Files, or matching lines, or table rows."),
	F("count_op", "Count op", CLAWT_LRG_CF_CHOICE, OPS,
	  "Empty is gte."),
	F("contains", "Contains", CLAWT_LRG_CF_STRING, NULL,
	  "A line contains this text. Case-sensitive."),
	F("ignore_case", "Ignore case", CLAWT_LRG_CF_TRISTATE, NULL,
	  "Folds contains. Only with contains."),
	F("matches", "Matches", CLAWT_LRG_CF_STRING, NULL,
	  "A regex. At least one line."),
	F("lines_matching", "Lines matching", CLAWT_LRG_CF_STRING, NULL,
	  "A regex. Count and count op count the lines."),
	F("table", "Table", CLAWT_LRG_CF_CHOICE, "org,markdown,csv",
	  "Count and count op count data rows of the first table."),
	F("json_path", "JSON path", CLAWT_LRG_CF_STRING, NULL,
	  "path op value, as stdout_json. For example items.length >= 1."),
	F("yaml_path", "YAML path", CLAWT_LRG_CF_STRING, NULL,
	  "The same probe, read as YAML. Not with JSON path."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField time_fields[] = {
	F("days", "Days", CLAWT_LRG_CF_DAYS, NULL,
	  "weekdays, weekends, all, or mon,tue,wed."),
	F("start", "Start", CLAWT_LRG_CF_STRING, NULL, "HH:MM"),
	F("end", "End", CLAWT_LRG_CF_STRING, NULL,
	  "HH:MM. Earlier than start is overnight. The minute of end is excluded."),
	F("timezone", "Timezone", CLAWT_LRG_CF_STRING, NULL,
	  "An identifier, such as America/Detroit."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField agent_fields[] = {
	F("agent", "Agent", CLAWT_LRG_CF_STRING, NULL,
	  "Empty is the routine's own agent."),
	F("state", "State", CLAWT_LRG_CF_CHOICE,
	  "running,stopped,idle,busy,error", NULL),
	F("minutes", "Minutes", CLAWT_LRG_CF_INT, NULL,
	  "Only for idle or busy."),
	F("queue", "Queue at least", CLAWT_LRG_CF_INT, NULL, NULL),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField computer_fields[] = {
	F("agent", "Agent", CLAWT_LRG_CF_STRING, NULL,
	  "Empty is the routine's own agent."),
	F("reachable", "Reachable", CLAWT_LRG_CF_TRISTATE, NULL,
	  "Empty means reachable."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField task_fields[] = {
	F("assignee", "Assignee", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("state", "State", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("project", "Project", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("age", "Age", CLAWT_LRG_CF_STRING, NULL, "A duration. The row is at least this old."),
	F("count", "Count", CLAWT_LRG_CF_INT, NULL, NULL),
	F("op", "Op", CLAWT_LRG_CF_CHOICE, OPS, "Empty is gte."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField decision_fields[] = {
	F("pending_gt", "Pending more than", CLAWT_LRG_CF_INT, NULL,
	  "Strictly more than this many open decisions."),
	F("older_than", "Older than", CLAWT_LRG_CF_STRING, NULL,
	  "A duration. The oldest open decision."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField mail_fields[] = {
	F("agent", "Agent", CLAWT_LRG_CF_STRING, NULL,
	  "Empty is the routine's own agent."),
	F("depth", "Depth at least", CLAWT_LRG_CF_INT, NULL, NULL),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField event_fields[] = {
	F("event", "Event", CLAWT_LRG_CF_STRING, NULL,
	  "A daemon event kind since the previous check."),
	F("agent", "Agent", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("team", "Team", CLAWT_LRG_CF_STRING, NULL, NULL),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField routine_fields[] = {
	F("routine", "Routine", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("last", "Last run", CLAWT_LRG_CF_CHOICE, "succeeded,failed",
	  "Never-run is false for both."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField git_fields[] = {
	F("repo", "Repository", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("ref", "Ref", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("moved", "Moved", CLAWT_LRG_CF_TRISTATE, NULL,
	  "The ref's sha changed since the last check. The first look does not fire."),
	F("commits", "Commits", CLAWT_LRG_CF_TRISTATE, NULL,
	  "The same comparison as moved."),
	F("tag", "Tag", CLAWT_LRG_CF_STRING, NULL,
	  "Listed now and not listed on the last check."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField crispy_fields[] = {
	F("code", "Code", CLAWT_LRG_CF_MONO, NULL,
	  "Inline, as crispy -i. Not both code and path."),
	F("path", "Path", CLAWT_LRG_CF_STRING, NULL,
	  "A file in the workspace. Relative, no .."),
	F("args", "Arguments", CLAWT_LRG_CF_LINES, NULL, "One argument a line."),
	F("timeout", "Timeout", CLAWT_LRG_CF_STRING, NULL, "At most 300s."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField venture_fields[] = {
	F("type", "Type", CLAWT_LRG_CF_STRING, NULL,
	  "A record type, or confirmation."),
	F("filter", "Filter", CLAWT_LRG_CF_FILTER, NULL,
	  "One field a line: status: todo"),
	F("q", "Query", CLAWT_LRG_CF_TEXT, NULL, "An LQL filter."),
	F("older_than", "Older than", CLAWT_LRG_CF_STRING, NULL, "A duration."),
	F("count", "Count", CLAWT_LRG_CF_INT, NULL, NULL),
	F("op", "Op", CLAWT_LRG_CF_CHOICE, OPS, "Empty is gte."),
	F("connector", "Connector", CLAWT_LRG_CF_STRING, NULL,
	  "Empty is the agent's first venture connector."),
	F("timeout", "Timeout", CLAWT_LRG_CF_STRING, NULL, "At most 120s."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField usage_measure_fields[] = {
	F("measure", "Measure", CLAWT_LRG_CF_CHOICE, "plan,cost,project", NULL),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField usage_plan_fields[] = {
	F("measure", "Measure", CLAWT_LRG_CF_CHOICE, "plan,cost,project", NULL),
	F("left_below", "Left below", CLAWT_LRG_CF_NUMBER, NULL, "Percent."),
	F("provider", "Provider", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("login", "Login", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("window", "Window", CLAWT_LRG_CF_STRING, NULL, "A window's label."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField usage_cost_fields[] = {
	F("measure", "Measure", CLAWT_LRG_CF_CHOICE, "plan,cost,project", NULL),
	F("usd_above", "Dollars above", CLAWT_LRG_CF_NUMBER, NULL,
	  "Today's spend, the local day."),
	F("agent", "Agent", CLAWT_LRG_CF_STRING, NULL, "Empty is the fleet."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField usage_project_fields[] = {
	F("measure", "Measure", CLAWT_LRG_CF_CHOICE, "plan,cost,project", NULL),
	F("project", "Project", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("spent_above", "Spent above", CLAWT_LRG_CF_NUMBER, NULL,
	  "Percent of this month's budget."),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField integration_fields[] = {
	F("integration", "Integration", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("agent", "Agent", CLAWT_LRG_CF_STRING, NULL,
	  "Empty is the routine's own agent."),
	F("state", "State", CLAWT_LRG_CF_CHOICE, "active,inactive", NULL),
	{ NULL, NULL, 0, NULL, NULL }
};

static const ClawtLrgCondField connector_fields[] = {
	F("connector", "Connector", CLAWT_LRG_CF_STRING, NULL, NULL),
	F("agent", "Agent", CLAWT_LRG_CF_STRING, NULL,
	  "Empty is the routine's own agent."),
	F("state", "State", CLAWT_LRG_CF_CHOICE,
	  "connected,disconnected,expired", NULL),
	F("expires_within", "Expires within", CLAWT_LRG_CF_STRING, NULL,
	  "A duration."),
	{ NULL, NULL, 0, NULL, NULL }
};

#undef F

/* ── Small readers ───────────────────────────────────────────────── */

static gboolean
blank(const gchar *text)
{
	return text == NULL || *text == '\0';
}

static gboolean
is_shape(const gchar *shape, const gchar *which)
{
	return g_strcmp0(shape, which) == 0;
}

static gboolean
group_shape(const gchar *shape)
{
	return is_shape(shape, "all") || is_shape(shape, "any") ||
	       is_shape(shape, "not");
}

static const gchar *
string_member(JsonObject *object, const gchar *key)
{
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, key))
		return NULL;

	node = json_object_get_member(object, key);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return json_node_get_string(node);
}

static void
clear_children(ClawtLrgCondNode *node)
{
	if (node->children != NULL)
		g_ptr_array_set_size(node->children, 0);
}

static ClawtLrgCondNode *
steal_first(ClawtLrgCondNode *node)
{
	ClawtLrgCondNode *child;

	if (node->children == NULL || node->children->len == 0)
		return NULL;

	child = g_ptr_array_steal_index(node->children, 0);
	clear_children(node);

	return child;
}

/* ── Node life ───────────────────────────────────────────────────── */

static ClawtLrgCondNode *
node_alloc(const gchar *shape)
{
	ClawtLrgCondNode *node = g_new0(ClawtLrgCondNode, 1);

	node->shape = g_strdup(shape != NULL ? shape : "command");
	node->for_n = 1;
	node->fields = json_object_new();
	node->children = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_lrg_condition_node_free);

	return node;
}

void
clawt_lrg_condition_node_free(ClawtLrgCondNode *node)
{
	if (node == NULL)
		return;

	g_free(node->shape);
	g_free(node->path);
	g_free(node->error);
	g_clear_pointer(&node->fields, json_object_unref);
	g_clear_pointer(&node->children, g_ptr_array_unref);
	g_free(node);
}

void
clawt_lrg_condition_shapes(const gchar *const **ids,
			   const gchar *const **labels)
{
	if (ids != NULL)
		*ids = shape_ids;

	if (labels != NULL)
		*labels = shape_labels;
}

gboolean
clawt_lrg_condition_is_group(const ClawtLrgCondNode *node)
{
	return node != NULL && group_shape(node->shape);
}

ClawtLrgCondNode *
clawt_lrg_condition_new(const gchar *shape)
{
	ClawtLrgCondNode *node;

	if (!group_shape(shape) && shape != NULL) {
		guint i;
		gboolean known = FALSE;

		for (i = 0; shape_ids[i] != NULL; i++) {
			if (g_strcmp0(shape_ids[i], shape) == 0) {
				known = TRUE;
				break;
			}
		}

		if (!known)
			shape = "command";
	}

	node = node_alloc(shape);

	if (is_shape(node->shape, "command"))
		json_object_set_string_member(node->fields, "command", "true");

	return node;
}

void
clawt_lrg_condition_set_shape(ClawtLrgCondNode *node, const gchar *shape)
{
	gboolean was_group;
	gboolean now_group;
	ClawtLrgCondNode *kept;

	g_return_if_fail(node != NULL);

	if (blank(shape))
		shape = "command";

	if (g_strcmp0(node->shape, shape) == 0)
		return;

	was_group = group_shape(node->shape);
	now_group = group_shape(shape);
	g_free(node->shape);
	node->shape = g_strdup(shape);

	if (was_group && now_group) {
		if (is_shape(shape, "not") && node->children->len > 1) {
			kept = steal_first(node);
			clear_children(node);
			g_ptr_array_add(node->children, kept);
		} else if (node->children->len == 0 && is_shape(shape, "not")) {
			g_ptr_array_add(node->children,
					clawt_lrg_condition_new("command"));
		}

		return;
	}

	if (now_group) {
		json_object_unref(node->fields);
		node->fields = json_object_new();
		node->for_n = 1;

		if (is_shape(shape, "not") && node->children->len == 0)
			g_ptr_array_add(node->children,
					clawt_lrg_condition_new("command"));

		return;
	}

	clear_children(node);
	json_object_unref(node->fields);
	node->fields = json_object_new();
	node->for_n = 1;

	if (is_shape(shape, "command"))
		json_object_set_string_member(node->fields, "command", "true");
}

ClawtLrgCondNode *
clawt_lrg_condition_add_leaf(ClawtLrgCondNode *parent)
{
	ClawtLrgCondNode *child;

	g_return_val_if_fail(parent != NULL, NULL);

	if (!group_shape(parent->shape))
		return NULL;

	if (is_shape(parent->shape, "not") && parent->children->len > 0)
		return NULL;

	child = clawt_lrg_condition_new("command");
	g_ptr_array_add(parent->children, child);

	return child;
}

void
clawt_lrg_condition_add_alongside(ClawtLrgCondNode **root)
{
	ClawtLrgCondNode *all;
	ClawtLrgCondNode *old;

	g_return_if_fail(root != NULL && *root != NULL);

	if (is_shape((*root)->shape, "all") || is_shape((*root)->shape, "any")) {
		clawt_lrg_condition_add_leaf(*root);
		return;
	}

	old = *root;
	all = node_alloc("all");
	g_ptr_array_add(all->children, old);
	g_ptr_array_add(all->children, clawt_lrg_condition_new("command"));
	*root = all;
}

void
clawt_lrg_condition_remove_child(ClawtLrgCondNode *parent, guint index)
{
	g_return_if_fail(parent != NULL);

	if (parent->children == NULL || index >= parent->children->len)
		return;

	g_ptr_array_remove_index(parent->children, index);
}

void
clawt_lrg_condition_toggle_not(ClawtLrgCondNode **slot)
{
	ClawtLrgCondNode *node;
	ClawtLrgCondNode *wrap;
	ClawtLrgCondNode *child;

	g_return_if_fail(slot != NULL && *slot != NULL);

	node = *slot;

	if (is_shape(node->shape, "not") && node->children->len == 1) {
		child = g_ptr_array_steal_index(node->children, 0);
		*slot = child;
		clawt_lrg_condition_node_free(node);
		return;
	}

	wrap = node_alloc("not");
	g_ptr_array_add(wrap->children, node);
	*slot = wrap;
}

void
clawt_lrg_condition_toggle_child(ClawtLrgCondNode *parent, guint index)
{
	ClawtLrgCondNode *child;

	g_return_if_fail(parent != NULL);

	if (parent->children == NULL || index >= parent->children->len)
		return;

	child = g_ptr_array_steal_index(parent->children, index);
	clawt_lrg_condition_toggle_not(&child);
	g_ptr_array_insert(parent->children, index, child);
}

/* ── Fields ──────────────────────────────────────────────────────── */

static const ClawtLrgCondField *
table_of(const gchar *shape, JsonObject *fields)
{
	if (is_shape(shape, "command"))
		return command_fields;
	if (is_shape(shape, "script_file"))
		return script_fields;
	if (is_shape(shape, "url"))
		return url_fields;
	if (is_shape(shape, "file"))
		return file_fields;
	if (is_shape(shape, "time_window"))
		return time_fields;
	if (is_shape(shape, "agent"))
		return agent_fields;
	if (is_shape(shape, "computer"))
		return computer_fields;
	if (is_shape(shape, "task"))
		return task_fields;
	if (is_shape(shape, "decision"))
		return decision_fields;
	if (is_shape(shape, "mailbox"))
		return mail_fields;
	if (is_shape(shape, "event"))
		return event_fields;
	if (is_shape(shape, "routine"))
		return routine_fields;
	if (is_shape(shape, "git"))
		return git_fields;
	if (is_shape(shape, "crispy"))
		return crispy_fields;
	if (is_shape(shape, "venture"))
		return venture_fields;
	if (is_shape(shape, "integration"))
		return integration_fields;
	if (is_shape(shape, "connector"))
		return connector_fields;

	if (is_shape(shape, "usage")) {
		const gchar *measure = string_member(fields, "measure");

		if (g_strcmp0(measure, "plan") == 0)
			return usage_plan_fields;
		if (g_strcmp0(measure, "cost") == 0)
			return usage_cost_fields;
		if (g_strcmp0(measure, "project") == 0)
			return usage_project_fields;

		return usage_measure_fields;
	}

	return NULL;
}

const ClawtLrgCondField *
clawt_lrg_condition_fields(const ClawtLrgCondNode *node, guint *n_fields)
{
	const ClawtLrgCondField *table;
	guint n = 0;

	if (n_fields != NULL)
		*n_fields = 0;

	if (node == NULL || group_shape(node->shape))
		return NULL;

	table = table_of(node->shape, node->fields);

	if (table == NULL)
		return NULL;

	while (table[n].name != NULL)
		n++;

	if (n_fields != NULL)
		*n_fields = n;

	return table;
}

static gchar *
filter_text(JsonObject *filter)
{
	GString *text = g_string_new(NULL);
	g_autoptr(GList) members = json_object_get_members(filter);
	GList *link;

	for (link = members; link != NULL; link = link->next) {
		const gchar *key = link->data;
		JsonNode *value = json_object_get_member(filter, key);
		g_autofree gchar *rendered = NULL;

		if (text->len > 0)
			g_string_append_c(text, '\n');

		if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
		    json_node_get_value_type(value) == G_TYPE_BOOLEAN)
			rendered = g_strdup(json_node_get_boolean(value)
					    ? "true" : "false");
		else if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
			 json_node_get_value_type(value) == G_TYPE_INT64)
			rendered = g_strdup_printf("%" G_GINT64_FORMAT,
						   json_node_get_int(value));
		else if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
			 json_node_get_value_type(value) == G_TYPE_DOUBLE)
			rendered = clawt_number_to_text(json_node_get_double(value));
		else if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
			 json_node_get_value_type(value) == G_TYPE_STRING)
			rendered = g_strdup(json_node_get_string(value));
		else
			rendered = g_strdup("");

		g_string_append_printf(text, "%s: %s", key, rendered);
	}

	return g_string_free(text, FALSE);
}

static gchar *
days_text(JsonNode *node)
{
	GString *text;
	JsonArray *array;
	guint i;

	if (node == NULL)
		return g_strdup("");

	if (JSON_NODE_HOLDS_VALUE(node) &&
	    json_node_get_value_type(node) == G_TYPE_STRING)
		return g_strdup(json_node_get_string(node));

	if (!JSON_NODE_HOLDS_ARRAY(node))
		return g_strdup("");

	text = g_string_new(NULL);
	array = json_node_get_array(node);

	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *element = json_array_get_element(array, i);

		if (element == NULL || !JSON_NODE_HOLDS_VALUE(element) ||
		    json_node_get_value_type(element) != G_TYPE_STRING)
			continue;

		if (text->len > 0)
			g_string_append_c(text, ',');

		g_string_append(text, json_node_get_string(element));
	}

	return g_string_free(text, FALSE);
}

static gchar *
lines_text(JsonNode *node)
{
	GString *text;
	JsonArray *array;
	guint i;

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return g_strdup("");

	text = g_string_new(NULL);
	array = json_node_get_array(node);

	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *element = json_array_get_element(array, i);

		if (element == NULL || !JSON_NODE_HOLDS_VALUE(element) ||
		    json_node_get_value_type(element) != G_TYPE_STRING)
			continue;

		if (i > 0)
			g_string_append_c(text, '\n');

		g_string_append(text, json_node_get_string(element));
	}

	return g_string_free(text, FALSE);
}

/*
 * A JSON test written as a mapping, as the "path op value" its box takes.
 * It was drawn as an empty box, which reads as a check that has no test.
 */
static gchar *
probe_text(JsonObject *probe)
{
	JsonNode *value = json_object_get_member(probe, "value");
	g_autofree gchar *text = NULL;

	if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
	    json_node_get_value_type(value) == G_TYPE_STRING)
		text = json_node_dup_string(value);
	else if (value != NULL && !JSON_NODE_HOLDS_NULL(value))
		text = json_to_string(value, FALSE);

	return g_strdup_printf("%s %s %s",
			       string_member(probe, "path") != NULL
			       ? string_member(probe, "path") : "",
			       string_member(probe, "op") != NULL
			       ? string_member(probe, "op") : "",
			       text != NULL ? text : "");
}

gchar *
clawt_lrg_condition_field_text(const ClawtLrgCondNode  *node,
			       const ClawtLrgCondField *field)
{
	JsonNode *value;

	g_return_val_if_fail(field != NULL, g_strdup(""));

	if (node == NULL || node->fields == NULL ||
	    !json_object_has_member(node->fields, field->name))
		return g_strdup("");

	value = json_object_get_member(node->fields, field->name);

	switch (field->kind) {
	case CLAWT_LRG_CF_TRISTATE:
		if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
		    json_node_get_value_type(value) == G_TYPE_BOOLEAN)
			return g_strdup(json_node_get_boolean(value)
					? "true" : "false");
		return g_strdup("");

	case CLAWT_LRG_CF_INT:
		if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
		    json_node_get_value_type(value) == G_TYPE_INT64)
			return g_strdup_printf("%" G_GINT64_FORMAT,
					       json_node_get_int(value));
		return g_strdup("");

	case CLAWT_LRG_CF_NUMBER:
		if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
		    json_node_get_value_type(value) == G_TYPE_INT64)
			return g_strdup_printf("%" G_GINT64_FORMAT,
					       json_node_get_int(value));
		if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
		    json_node_get_value_type(value) == G_TYPE_DOUBLE)
			return clawt_number_to_text(json_node_get_double(value));
		return g_strdup("");

	case CLAWT_LRG_CF_LINES:
		return lines_text(value);

	case CLAWT_LRG_CF_DAYS:
		return days_text(value);

	case CLAWT_LRG_CF_FILTER:
		if (value != NULL && JSON_NODE_HOLDS_OBJECT(value))
			return filter_text(json_node_get_object(value));
		return g_strdup("");

	case CLAWT_LRG_CF_STRING:
	case CLAWT_LRG_CF_TEXT:
	case CLAWT_LRG_CF_MONO:
	case CLAWT_LRG_CF_CHOICE:
		if (string_member(node->fields, field->name) != NULL)
			return g_strdup(string_member(node->fields, field->name));
		if (value != NULL && JSON_NODE_HOLDS_OBJECT(value))
			return probe_text(json_node_get_object(value));
		return g_strdup("");
	}

	return g_strdup("");
}

static gboolean
choice_ok(const gchar *choices, const gchar *text)
{
	g_auto(GStrv) parts = NULL;
	guint i;

	if (choices == NULL)
		return TRUE;

	parts = g_strsplit(choices, ",", -1);

	for (i = 0; parts[i] != NULL; i++) {
		if (g_strcmp0(g_strstrip(parts[i]), text) == 0)
			return TRUE;
	}

	return FALSE;
}

static gboolean
set_filter(JsonObject *fields, const gchar *name, const gchar *text,
	   GError **error)
{
	g_autoptr(JsonObject) filter = json_object_new();
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++) {
		gchar *line = g_strstrip(lines[i]);
		gchar *colon;
		gchar *raw;
		gchar *end = NULL;
		gint64 whole;

		if (*line == '\0')
			continue;

		colon = strchr(line, ':');

		if (colon == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				    "%s: a filter line is key: value", name);
			return FALSE;
		}

		*colon = '\0';
		g_strstrip(line);
		raw = g_strstrip(colon + 1);

		if (*line == '\0') {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				    "%s: a filter line needs a key", name);
			return FALSE;
		}

		if (g_strcmp0(raw, "true") == 0 || g_strcmp0(raw, "false") == 0)
			json_object_set_boolean_member(filter, line,
						       g_strcmp0(raw, "true") == 0);
		else {
			whole = g_ascii_strtoll(raw, &end, 10);

			if (end != raw && end != NULL && *end == '\0')
				json_object_set_int_member(filter, line, whole);
			else
				json_object_set_string_member(filter, line, raw);
		}
	}

	json_object_set_object_member(fields, name, g_steal_pointer(&filter));

	return TRUE;
}

gboolean
clawt_lrg_condition_field_set(ClawtLrgCondNode	      *node,
			      const ClawtLrgCondField *field,
			      const gchar	      *text,
			      GError		     **error)
{
	gchar *end = NULL;
	g_autofree gchar *shown = NULL;

	g_return_val_if_fail(node != NULL, FALSE);
	g_return_val_if_fail(field != NULL, FALSE);

	if (node->fields == NULL)
		node->fields = json_object_new();

	/*
	 * What the box was showing already.  The text is a poorer copy of
	 * the value -- a boolean in a test is a word there, an argument with
	 * a line break is two -- so it is not read back over it.
	 */
	shown = clawt_lrg_condition_field_text(node, field);

	if (g_strcmp0(shown, text != NULL ? text : "") == 0 &&
	    (!blank(text) || !json_object_has_member(node->fields, field->name)))
		return TRUE;

	if (json_object_has_member(node->fields, field->name))
		json_object_remove_member(node->fields, field->name);

	if (blank(text))
		return TRUE;

	switch (field->kind) {
	case CLAWT_LRG_CF_TRISTATE:
		if (g_strcmp0(text, "true") != 0 && g_strcmp0(text, "false") != 0) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				    "%s is yes, no, or empty", field->label);
			return FALSE;
		}

		json_object_set_boolean_member(node->fields, field->name,
					       g_strcmp0(text, "true") == 0);
		return TRUE;

	case CLAWT_LRG_CF_INT: {
		gint64 value = g_ascii_strtoll(text, &end, 10);

		if (end == text || end == NULL || *end != '\0') {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				    "%s is a whole number", field->label);
			return FALSE;
		}

		json_object_set_int_member(node->fields, field->name, value);
		return TRUE;
	}

	case CLAWT_LRG_CF_NUMBER: {
		gdouble value = g_ascii_strtod(text, &end);

		if (end == text || end == NULL || *end != '\0') {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				    "%s is a number", field->label);
			return FALSE;
		}

		if (strchr(text, '.') == NULL && strchr(text, 'e') == NULL &&
		    strchr(text, 'E') == NULL)
			json_object_set_int_member(node->fields, field->name,
						   g_ascii_strtoll(text, NULL, 10));
		else
			json_object_set_double_member(node->fields, field->name,
						      value);

		return TRUE;
	}

	case CLAWT_LRG_CF_LINES: {
		g_auto(GStrv) parts = g_strsplit(text, "\n", -1);
		g_autoptr(JsonArray) array = json_array_new();
		guint i;

		/*
		 * One line, one argument, exactly: an empty one is an
		 * argument too (`-m ""`).  Only the end of the last line is
		 * not one more.
		 */
		for (i = 0; parts[i] != NULL; i++) {
			if (parts[i + 1] == NULL && parts[i][0] == '\0')
				break;

			json_array_add_string_element(array, parts[i]);
		}

		json_object_set_array_member(node->fields, field->name,
					     g_steal_pointer(&array));
		return TRUE;
	}

	case CLAWT_LRG_CF_DAYS:
		break;

	case CLAWT_LRG_CF_FILTER:
		return set_filter(node->fields, field->name, text, error);

	case CLAWT_LRG_CF_CHOICE:
		if (!choice_ok(field->choices, text)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				    "%s is one of %s", field->label,
				    field->choices != NULL ? field->choices
							   : "the listed values");
			return FALSE;
		}

		json_object_set_string_member(node->fields, field->name, text);
		return TRUE;

	case CLAWT_LRG_CF_STRING:
	case CLAWT_LRG_CF_TEXT:
	case CLAWT_LRG_CF_MONO:
		json_object_set_string_member(node->fields, field->name, text);
		return TRUE;
	}

	if (field->kind == CLAWT_LRG_CF_DAYS) {
		g_autofree gchar *copy = g_strdup(text);
		g_auto(GStrv) parts = NULL;
		g_autoptr(JsonArray) array = NULL;
		guint i;

		g_strstrip(copy);

		if (strchr(copy, ',') == NULL) {
			json_object_set_string_member(node->fields, field->name,
						      copy);
			return TRUE;
		}

		parts = g_strsplit(copy, ",", -1);
		array = json_array_new();

		for (i = 0; parts[i] != NULL; i++) {
			g_strstrip(parts[i]);

			if (parts[i][0] == '\0')
				continue;

			json_array_add_string_element(array, parts[i]);
		}

		json_object_set_array_member(node->fields, field->name,
					     g_steal_pointer(&array));
		return TRUE;
	}

	return TRUE;
}

/* ── Tree ────────────────────────────────────────────────────────── */

static void
copy_field(JsonObject *object, const gchar *name, JsonNode *member,
	   gpointer user_data)
{
	JsonNode *copy;

	if (g_strcmp0(name, "kind") == 0 || g_strcmp0(name, "for") == 0 ||
	    g_strcmp0(name, "all") == 0 || g_strcmp0(name, "any") == 0 ||
	    g_strcmp0(name, "not") == 0)
		return;

	copy = json_node_copy(member);
	json_object_set_member(user_data, name, copy);
}

static gint
member_int(JsonObject *object, const gchar *key, gint fallback)
{
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, key))
		return fallback;

	node = json_object_get_member(object, key);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_INT64)
		return fallback;

	return (gint)json_node_get_int(node);
}

static void
read_children(ClawtLrgCondNode *node, JsonArray *array)
{
	guint i;

	if (array == NULL)
		return;

	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *element = json_array_get_element(array, i);

		g_ptr_array_add(node->children,
				clawt_lrg_condition_from_json(element));
	}
}

ClawtLrgCondNode *
clawt_lrg_condition_from_json(JsonNode *node)
{
	JsonObject *object;
	ClawtLrgCondNode *row;
	const gchar *kind;
	gint for_n;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return clawt_lrg_condition_new("command");

	object = json_node_get_object(node);

	if (json_object_has_member(object, "all") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, "all"))) {
		row = node_alloc("all");
		read_children(row, json_object_get_array_member(object, "all"));
		return row;
	}

	if (json_object_has_member(object, "any") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, "any"))) {
		row = node_alloc("any");
		read_children(row, json_object_get_array_member(object, "any"));
		return row;
	}

	if (json_object_has_member(object, "not")) {
		row = node_alloc("not");
		g_ptr_array_add(row->children, clawt_lrg_condition_from_json(
			json_object_get_member(object, "not")));
		return row;
	}

	kind = string_member(object, "kind");

	if (blank(kind))
		kind = "command";

	row = clawt_lrg_condition_new(kind);
	json_object_unref(row->fields);
	row->fields = json_object_new();
	json_object_foreach_member(object, copy_field, row->fields);
	for_n = member_int(object, "for", 1);
	row->for_n = for_n >= 1 ? for_n : 1;

	return row;
}

static JsonNode *
node_to_json(const ClawtLrgCondNode *node)
{
	JsonObject *object = json_object_new();
	JsonNode *out;
	guint i;

	if (node == NULL) {
		json_object_set_string_member(object, "kind", "command");
		json_object_set_string_member(object, "command", "true");
	} else if (is_shape(node->shape, "all") || is_shape(node->shape, "any")) {
		JsonArray *children = json_array_new();

		for (i = 0; node->children != NULL && i < node->children->len;
		     i++) {
			json_array_add_element(
				children, node_to_json(
					g_ptr_array_index(node->children, i)));
		}

		json_object_set_array_member(object, node->shape, children);
	} else if (is_shape(node->shape, "not")) {
		JsonNode *child = node_to_json(
			(node->children != NULL && node->children->len > 0)
				? g_ptr_array_index(node->children, 0) : NULL);

		json_object_set_member(object, "not", child);
	} else {
		json_object_set_string_member(object, "kind",
					      node->shape != NULL ? node->shape
								  : "command");

		if (node->fields != NULL)
			json_object_foreach_member(node->fields, copy_field,
						   object);

		if (node->for_n > 1)
			json_object_set_int_member(object, "for", node->for_n);
	}

	out = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(out, object);

	return out;
}

JsonNode *
clawt_lrg_condition_to_json(const ClawtLrgCondNode *node)
{
	return node_to_json(node);
}

static void
assign_at(ClawtLrgCondNode *node, const gchar *path)
{
	guint i;

	if (node == NULL)
		return;

	g_free(node->path);
	node->path = g_strdup(path);

	if (is_shape(node->shape, "all") || is_shape(node->shape, "any")) {
		for (i = 0; node->children != NULL && i < node->children->len;
		     i++) {
			g_autofree gchar *child = g_strdup_printf(
				"%s.%s[%u]", path, node->shape, i);

			assign_at(g_ptr_array_index(node->children, i), child);
		}

		return;
	}

	if (is_shape(node->shape, "not") && node->children != NULL &&
	    node->children->len > 0) {
		g_autofree gchar *child = g_strdup_printf("%s.not", path);

		assign_at(g_ptr_array_index(node->children, 0), child);
	}
}

void
clawt_lrg_condition_assign_paths(ClawtLrgCondNode *node)
{
	assign_at(node, "when");
}

static void
clear_errors(ClawtLrgCondNode *node)
{
	guint i;

	if (node == NULL)
		return;

	g_clear_pointer(&node->error, g_free);

	for (i = 0; node->children != NULL && i < node->children->len; i++)
		clear_errors(g_ptr_array_index(node->children, i));
}

static gboolean
path_names(const gchar *message, const gchar *path, gsize *length)
{
	gsize n;

	if (message == NULL || path == NULL)
		return FALSE;

	n = strlen(path);

	if (strncmp(message, path, n) != 0)
		return FALSE;

	if (message[n] != '\0' && message[n] != '.' && message[n] != ':')
		return FALSE;

	if (length != NULL)
		*length = n;

	return TRUE;
}

static void
place_error(ClawtLrgCondNode *node, const gchar *message,
	    ClawtLrgCondNode **best, gsize *best_len)
{
	gsize n = 0;
	guint i;

	if (node == NULL)
		return;

	if (path_names(message, node->path, &n) && n >= *best_len) {
		*best = node;
		*best_len = n;
	}

	for (i = 0; node->children != NULL && i < node->children->len; i++)
		place_error(g_ptr_array_index(node->children, i), message,
			    best, best_len);
}

void
clawt_lrg_condition_apply_error(ClawtLrgCondNode *node, const gchar *message)
{
	ClawtLrgCondNode *best = NULL;
	gsize best_len = 0;

	clear_errors(node);

	if (blank(message) || node == NULL)
		return;

	place_error(node, message, &best, &best_len);

	if (best == NULL)
		best = node;

	best->error = g_strdup(message);
}

static gchar *
first_error(const ClawtLrgCondNode *node)
{
	guint i;

	if (node == NULL)
		return NULL;

	if (node->error != NULL)
		return g_strdup(node->error);

	for (i = 0; node->children != NULL && i < node->children->len; i++) {
		gchar *child = first_error(g_ptr_array_index(node->children, i));

		if (child != NULL)
			return child;
	}

	return NULL;
}

gchar *
clawt_lrg_condition_error_text(const ClawtLrgCondNode *node)
{
	return first_error(node);
}

/* ── Payload and YAML ────────────────────────────────────────────── */

static void
add_string(JsonObject *object, const gchar *key, const gchar *value)
{
	json_object_set_string_member(object, key, value != NULL ? value : "");
}

static gboolean
duration_ok(const gchar *text, const gchar *label, GError **error)
{
	gint64 seconds = 0;

	if (blank(text))
		return TRUE;

	if (clawt_condition_parse_duration(text, &seconds, error))
		return TRUE;

	if (error != NULL && *error != NULL)
		g_prefix_error(error, "%s: ", label);

	return FALSE;
}

static JsonNode *
canonical_when(ClawtLrgCondNode *rows, GError **error)
{
	g_autoptr(JsonNode) raw = NULL;
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(GError) local = NULL;

	clawt_lrg_condition_assign_paths(rows);
	raw = clawt_lrg_condition_to_json(rows);
	tree = clawt_condition_parse_json(raw, "when", &local);

	if (tree == NULL ||
	    !clawt_condition_validate(tree, "when", &local)) {
		clawt_lrg_condition_apply_error(rows,
						local != NULL ? local->message
							      : "when");
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	clawt_lrg_condition_apply_error(rows, NULL);

	return clawt_condition_to_json(tree);
}

JsonNode *
clawt_lrg_condition_payload(const ClawtLrgCondForm *form, GError **error)
{
	g_autoptr(JsonObject) object = NULL;
	g_autoptr(JsonNode) when = NULL;
	g_autoptr(GError) cron_error = NULL;
	g_autofree gchar *expression = NULL;
	gchar *end = NULL;
	gint64 jitter;
	gint year = 0;
	gint month = 0;
	gint day = 0;
	JsonNode *out;

	g_return_val_if_fail(form != NULL, NULL);

	if (blank(form->id)) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "It needs a name.");
		return NULL;
	}

	if (blank(form->instructions) && !form->proactive) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "It needs instructions -- that is the "
				    "whole of what the agent is asked.");
		return NULL;
	}

	if (blank(form->agent)) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "There is no agent to run it.");
		return NULL;
	}

	jitter = g_ascii_strtoll(form->jitter != NULL ? form->jitter : "0",
				 &end, 10);

	if (end == NULL || *end != '\0' || jitter < 0 ||
	    (form->jitter != NULL && *form->jitter == '\0')) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "Jitter is a whole number of seconds, "
				    "zero or more.");
		return NULL;
	}

	if (form->max_failures < 0) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "Turn off after failed starts is a whole "
				    "number, 0 or more.");
		return NULL;
	}

	if (!blank(form->every)) {
		if (!duration_ok(form->every, "every", error))
			return NULL;
	} else {
		expression = clawt_cron_from_preset(form->schedule, form->at,
						    form->weekday, form->cron,
						    &cron_error);

		if (expression == NULL && cron_error != NULL) {
			g_set_error(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "That schedule would be refused: %s",
				    cron_error->message);
			return NULL;
		}

		if (expression == NULL) {
			g_set_error_literal(error, CLAWT_ERROR,
					    CLAWT_ERROR_INVALID_ARGUMENT,
					    "A conditional routine needs a "
					    "check cadence: a schedule, or "
					    "every.");
			return NULL;
		}
	}

	if (!duration_ok(form->cooldown, "cooldown", error))
		return NULL;

	if (!blank(form->expires) &&
	    !clawt_condition_parse_date(form->expires, &year, &month, &day,
					error))
		return NULL;

	if (g_strcmp0(form->fire, "on_change") != 0 &&
	    g_strcmp0(form->fire, "while_true") != 0) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "fire is on_change or while_true");
		return NULL;
	}

	if (form->max_runs < -1 || form->error_limit < -1) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "The daily cap and the error limit are "
				    "whole numbers, 0 or more.");
		return NULL;
	}

	if (form->when == NULL) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "when: a conditional routine needs a "
				    "condition");
		return NULL;
	}

	when = canonical_when(form->when, error);

	if (when == NULL)
		return NULL;

	object = json_object_new();
	add_string(object, "id", form->id);
	add_string(object, "agent", form->agent);
	add_string(object, "description", form->description);
	add_string(object, "instructions", form->instructions);
	add_string(object, "schedule", form->schedule);
	add_string(object, "at", form->at);
	add_string(object, "weekday", form->weekday);
	add_string(object, "cron", form->cron);
	add_string(object, "directory", form->directory);
	add_string(object, "model", form->model);
	add_string(object, "every", form->every);
	add_string(object, "fire", form->fire);
	add_string(object, "cooldown", form->cooldown);
	add_string(object, "expires", form->expires);
	add_string(object, "kind", "conditional");
	json_object_set_int_member(object, "jitter_seconds", jitter);
	json_object_set_int_member(object, "max_start_failures",
				   form->max_failures);
	json_object_set_boolean_member(object, "worktree", form->worktree);
	json_object_set_boolean_member(object, "enabled", form->enabled);
	json_object_set_boolean_member(object, "catch_up", form->catch_up);
	json_object_set_boolean_member(object, "read_only", form->read_only);
	json_object_set_boolean_member(object, "proactive", form->proactive);
	json_object_set_boolean_member(object, "locked", form->locked);
	json_object_set_boolean_member(object, "once", form->once);

	if (form->max_runs >= 0)
		json_object_set_int_member(object, "max_runs_per_day",
					   form->max_runs);

	if (form->error_limit >= 0)
		json_object_set_int_member(object, "error_limit",
					   form->error_limit);

	json_object_set_member(object, "when", g_steal_pointer(&when));

	out = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(out, g_steal_pointer(&object));

	return out;
}

static JsonNode *
object_node(JsonObject *object)
{
	JsonNode *node = json_node_new(JSON_NODE_OBJECT);

	json_node_take_object(node, object);

	return node;
}

gchar *
clawt_lrg_condition_document_to_yaml(JsonObject *document, GError **error)
{
	g_autoptr(JsonNode) node = NULL;

	if (document == NULL) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "there is no routine to write");
		return NULL;
	}

	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, document);

	return clawt_condition_mapping_to_yaml(node, error);
}

static gboolean
looks_like_tree(JsonObject *object)
{
	return json_object_has_member(object, "all") ||
	       json_object_has_member(object, "any") ||
	       json_object_has_member(object, "not") ||
	       json_object_has_member(object, "kind");
}

JsonNode *
clawt_lrg_condition_document_from_yaml(const gchar *yaml, GError **error)
{
	g_autoptr(JsonNode) node = NULL;
	JsonObject *object;
	JsonObject *wrapped;

	node = clawt_condition_mapping_from_yaml(yaml, error);

	if (node == NULL)
		return NULL;

	object = json_node_get_object(node);

	if (json_object_has_member(object, "when") || !looks_like_tree(object))
		return g_steal_pointer(&node);

	wrapped = json_object_new();
	json_object_set_member(wrapped, "when", g_steal_pointer(&node));

	return object_node(wrapped);
}

JsonNode *
clawt_lrg_condition_document_from_form(const ClawtLrgCondForm *form)
{
	g_autoptr(JsonNode) raw = NULL;
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(GError) error = NULL;
	JsonObject *object;
	JsonNode *when;

	g_return_val_if_fail(form != NULL, NULL);

	object = json_object_new();
	add_string(object, "id", form->id);
	add_string(object, "agent", form->agent);
	add_string(object, "description", form->description);
	add_string(object, "instructions", form->instructions);
	add_string(object, "schedule", form->schedule);
	add_string(object, "at", form->at);
	add_string(object, "weekday", form->weekday);
	add_string(object, "cron", form->cron);
	add_string(object, "directory", form->directory);
	add_string(object, "model", form->model);
	add_string(object, "every", form->every);
	add_string(object, "fire", form->fire != NULL ? form->fire
						      : "on_change");
	add_string(object, "cooldown", form->cooldown);
	add_string(object, "expires", form->expires);
	add_string(object, "kind", "conditional");
	json_object_set_int_member(object, "jitter_seconds",
				   g_ascii_strtoll(form->jitter != NULL
						       ? form->jitter : "0",
						   NULL, 10));
	json_object_set_int_member(object, "max_start_failures",
				   form->max_failures);
	json_object_set_boolean_member(object, "worktree", form->worktree);
	json_object_set_boolean_member(object, "enabled", form->enabled);
	json_object_set_boolean_member(object, "catch_up", form->catch_up);
	json_object_set_boolean_member(object, "read_only", form->read_only);
	json_object_set_boolean_member(object, "proactive", form->proactive);
	json_object_set_boolean_member(object, "locked", form->locked);
	json_object_set_boolean_member(object, "once", form->once);

	if (form->max_runs >= 0)
		json_object_set_int_member(object, "max_runs_per_day",
					   form->max_runs);

	if (form->error_limit >= 0)
		json_object_set_int_member(object, "error_limit",
					   form->error_limit);

	raw = clawt_lrg_condition_to_json(form->when);
	tree = (raw != NULL) ? clawt_condition_parse_json(raw, "when", &error)
			     : NULL;

	if (tree != NULL && clawt_condition_validate(tree, "when", &error))
		when = clawt_condition_to_json(tree);
	else
		when = raw != NULL ? json_node_ref(raw)
				   : clawt_lrg_condition_to_json(NULL);

	json_object_set_member(object, "when", when);

	return object_node(object);
}

/* ── List, test, marks ───────────────────────────────────────────── */

static JsonObject *
as_object(JsonNode *node)
{
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return NULL;

	return json_node_get_object(node);
}

static JsonArray *
member_array(JsonObject *object, const gchar *key)
{
	if (object == NULL || !json_object_has_member(object, key))
		return NULL;

	if (!JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, key)))
		return NULL;

	return json_object_get_array_member(object, key);
}

static gchar *
format_us(JsonObject *object, const gchar *key)
{
	JsonNode *node;
	g_autoptr(GDateTime) utc = NULL;

	if (object == NULL || !json_object_has_member(object, key))
		return g_strdup("?");

	node = json_object_get_member(object, key);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_INT64)
		return g_strdup("?");

	utc = g_date_time_new_from_unix_utc(json_node_get_int(node) /
					    G_USEC_PER_SEC);

	if (utc == NULL)
		return g_strdup("?");

	return g_date_time_format(utc, "%Y-%m-%d %H:%MZ");
}

/*
 * A file content check's value is an object. Test now shows the count
 * of matching lines or table rows, then those lines. exists, size,
 * mtime and the file count stay off this text: they are not the check.
 */
static gchar *
content_brief(JsonObject *object)
{
	JsonNode *count_node;
	JsonNode *lines_node;
	const gchar *lines = NULL;
	gboolean have_count = FALSE;
	gint64 count = 0;
	GString *text;

	if (!json_object_has_member(object, "content_count") &&
	    !json_object_has_member(object, "lines"))
		return NULL;

	count_node = json_object_has_member(object, "content_count")
		? json_object_get_member(object, "content_count") : NULL;

	if (count_node != NULL && JSON_NODE_HOLDS_VALUE(count_node) &&
	    json_node_get_value_type(count_node) == G_TYPE_INT64) {
		have_count = TRUE;
		count = json_node_get_int(count_node);
	}

	lines_node = json_object_has_member(object, "lines")
		? json_object_get_member(object, "lines") : NULL;

	if (lines_node != NULL && JSON_NODE_HOLDS_VALUE(lines_node) &&
	    json_node_get_value_type(lines_node) == G_TYPE_STRING)
		lines = json_node_get_string(lines_node);

	text = g_string_new(NULL);

	if (have_count)
		g_string_append_printf(text, "%" G_GINT64_FORMAT, count);

	if (lines != NULL && lines[0] != '\0') {
		if (text->len > 0)
			g_string_append_c(text, '\n');

		g_string_append(text, lines);
	}

	return g_string_free(text, FALSE);
}

static gchar *
value_brief(JsonNode *node)
{
	g_autofree gchar *text = NULL;
	gchar *cursor;
	gchar *content;

	if (node == NULL)
		return g_strdup("");

	if (JSON_NODE_HOLDS_OBJECT(node)) {
		content = content_brief(json_node_get_object(node));

		if (content != NULL)
			return content;
	}

	if (JSON_NODE_HOLDS_VALUE(node)) {
		if (json_node_get_value_type(node) == G_TYPE_STRING)
			return g_strdup(json_node_get_string(node));

		if (json_node_get_value_type(node) == G_TYPE_BOOLEAN)
			return g_strdup(json_node_get_boolean(node) ? "true"
								   : "false");

		if (json_node_get_value_type(node) == G_TYPE_INT64)
			return g_strdup_printf("%" G_GINT64_FORMAT,
					       json_node_get_int(node));

		if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
			return clawt_number_to_text(json_node_get_double(node));
	}

	text = json_to_string(node, FALSE);

	if (text == NULL)
		return g_strdup("");

	for (cursor = text; *cursor != '\0'; cursor++) {
		if (*cursor == '\n' || *cursor == '\t')
			*cursor = ' ';
	}

	return clawt_utf8_cap(text, 80);
}

static JsonObject *
newest_check(JsonObject *history, JsonObject **last_fire)
{
	JsonArray *checks = member_array(history, "checks");
	JsonObject *newest = NULL;
	guint i;
	guint n;

	if (last_fire != NULL)
		*last_fire = NULL;

	n = (checks != NULL) ? json_array_get_length(checks) : 0;

	for (i = n; i > 0; i--) {
		JsonObject *check;
		JsonNode *element = json_array_get_element(checks, i - 1);

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;

		check = json_node_get_object(element);

		if (newest == NULL)
			newest = check;

		if (last_fire != NULL && *last_fire == NULL &&
		    json_object_has_member(check, "fired") &&
		    JSON_NODE_HOLDS_VALUE(json_object_get_member(check,
								 "fired")) &&
		    json_object_get_boolean_member(check, "fired"))
			*last_fire = check;
	}

	return newest;
}

gchar *
clawt_lrg_condition_list_line(JsonNode *history)
{
	JsonObject *object = as_object(history);
	JsonObject *fire = NULL;
	JsonObject *newest;
	JsonArray *leaves;
	g_autofree gchar *when = NULL;
	g_autofree gchar *fired = NULL;
	g_autofree gchar *value = NULL;
	const gchar *result;
	const gchar *suppress;

	if (object != NULL && member_array(object, "checks") == NULL &&
	    json_object_has_member(object, "payload"))
		object = as_object(json_object_get_member(object, "payload"));

	newest = newest_check(object, &fire);

	if (newest == NULL)
		return g_strdup("check never, fire never");

	when = format_us(newest, "at");
	result = string_member(newest, "result");
	suppress = string_member(newest, "suppress");
	leaves = member_array(newest, "leaves");

	if (leaves != NULL && json_array_get_length(leaves) > 0 &&
	    JSON_NODE_HOLDS_OBJECT(json_array_get_element(leaves, 0))) {
		JsonObject *leaf = json_array_get_object_element(leaves, 0);

		if (json_object_has_member(leaf, "value"))
			value = value_brief(json_object_get_member(leaf,
								   "value"));
	}

	if (fire != NULL)
		fired = format_us(fire, "at");

	return g_strdup_printf("check %s %s%s%s%s%s, fire %s",
			       when, result != NULL ? result : "?",
			       suppress != NULL ? " " : "",
			       suppress != NULL ? suppress : "",
			       (value != NULL && *value != '\0') ? " " : "",
			       (value != NULL && *value != '\0') ? value : "",
			       fired != NULL ? fired : "never");
}

gchar *
clawt_lrg_condition_history_lines(JsonNode *history)
{
	JsonObject *object = as_object(history);
	JsonArray *checks;
	GString *text;
	guint i;
	guint n;

	if (object != NULL && member_array(object, "checks") == NULL &&
	    json_object_has_member(object, "payload"))
		object = as_object(json_object_get_member(object, "payload"));

	checks = member_array(object, "checks");
	n = (checks != NULL) ? json_array_get_length(checks) : 0;
	text = g_string_new(NULL);

	for (i = 0; i < n; i++) {
		JsonNode *element = json_array_get_element(checks, i);
		JsonObject *check;
		JsonNode *flag;
		g_autofree gchar *when = NULL;
		const gchar *result;
		const gchar *suppress;
		gboolean fired = FALSE;

		if (!JSON_NODE_HOLDS_OBJECT(element))
			continue;

		check = json_node_get_object(element);
		when = format_us(check, "at");
		result = string_member(check, "result");
		suppress = string_member(check, "suppress");
		flag = json_object_has_member(check, "fired")
			? json_object_get_member(check, "fired") : NULL;

		if (flag != NULL && JSON_NODE_HOLDS_VALUE(flag) &&
		    json_node_get_value_type(flag) == G_TYPE_BOOLEAN)
			fired = json_node_get_boolean(flag);

		g_string_append_printf(text, "%s %s%s%s%s\n",
				       when,
				       result != NULL ? result : "?",
				       fired ? " fire" : "",
				       suppress != NULL ? " " : "",
				       suppress != NULL ? suppress : "");
	}

	if (text->len == 0) {
		g_string_free(text, TRUE);
		return g_strdup("No checks yet.");
	}

	return g_string_free(text, FALSE);
}

gchar *
clawt_lrg_condition_test_lines(JsonNode *reply)
{
	JsonObject *object = as_object(reply);
	JsonArray *leaves;
	GString *text;
	const gchar *error;
	guint i;

	if (object != NULL && member_array(object, "leaves") == NULL &&
	    json_object_has_member(object, "payload"))
		object = as_object(json_object_get_member(object, "payload"));

	leaves = member_array(object, "leaves");
	error = string_member(object, "error");
	text = g_string_new(NULL);

	if (leaves == NULL || json_array_get_length(leaves) == 0) {
		g_string_append(text, error != NULL ? error
						    : "No leaves were checked.");
		return g_string_free(text, FALSE);
	}

	for (i = 0; i < json_array_get_length(leaves); i++) {
		JsonObject *leaf;
		g_autofree gchar *value = NULL;
		const gchar *kind;
		const gchar *result;

		if (!JSON_NODE_HOLDS_OBJECT(json_array_get_element(leaves, i)))
			continue;

		leaf = json_array_get_object_element(leaves, i);
		kind = string_member(leaf, "kind");
		result = string_member(leaf, "result");
		value = json_object_has_member(leaf, "value")
			    ? value_brief(json_object_get_member(leaf, "value"))
			    : g_strdup("");

		if (text->len > 0)
			g_string_append_c(text, '\n');

		g_string_append_printf(text, "%s %s %s",
				       kind != NULL ? kind : "?",
				       result != NULL ? result : "?",
				       value);
	}

	return g_string_free(text, FALSE);
}

void
clawt_lrg_condition_mark_free(ClawtLrgCondMark *mark)
{
	if (mark == NULL)
		return;

	g_free(mark->routine);
	g_free(mark->day);
	g_free(mark->label);
	g_free(mark->result);
	g_free(mark);
}

GPtrArray *
clawt_lrg_condition_marks(JsonNode *history, const gchar *zone,
			  const gchar *routine)
{
	GPtrArray *marks = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_lrg_condition_mark_free);
	JsonObject *object = as_object(history);
	JsonArray *checks;
	g_autoptr(GTimeZone) tz = NULL;
	guint i;

	if (object != NULL && member_array(object, "checks") == NULL &&
	    json_object_has_member(object, "payload"))
		object = as_object(json_object_get_member(object, "payload"));

	checks = member_array(object, "checks");
	tz = (zone != NULL && *zone != '\0') ? g_time_zone_new_identifier(zone)
					     : NULL;

	if (tz == NULL)
		tz = g_time_zone_new_local();

	for (i = 0; checks != NULL && i < json_array_get_length(checks); i++) {
		JsonObject *check;
		JsonNode *at_node;
		ClawtLrgCondMark *mark;
		g_autoptr(GDateTime) utc = NULL;
		g_autoptr(GDateTime) local = NULL;
		gboolean fired;

		if (!JSON_NODE_HOLDS_OBJECT(json_array_get_element(checks, i)))
			continue;

		check = json_array_get_object_element(checks, i);
		at_node = json_object_has_member(check, "at")
			      ? json_object_get_member(check, "at") : NULL;

		if (at_node == NULL || !JSON_NODE_HOLDS_VALUE(at_node) ||
		    json_node_get_value_type(at_node) != G_TYPE_INT64)
			continue;

		utc = g_date_time_new_from_unix_utc(json_node_get_int(at_node) /
						    G_USEC_PER_SEC);

		if (utc == NULL)
			continue;

		local = g_date_time_to_timezone(utc, tz);

		if (local == NULL)
			continue;

		fired = json_object_has_member(check, "fired") &&
			JSON_NODE_HOLDS_VALUE(json_object_get_member(check,
								     "fired")) &&
			json_object_get_boolean_member(check, "fired");
		mark = g_new0(ClawtLrgCondMark, 1);
		mark->routine = g_strdup(routine != NULL ? routine : "");
		mark->day = g_date_time_format(local, "%Y-%m-%d");
		mark->fired = fired;
		mark->result = g_strdup(string_member(check, "result") != NULL
					    ? string_member(check, "result")
					    : "?");
		{
			g_autofree gchar *clock = g_date_time_format(local,
								     "%H:%M");

			mark->at_us = json_node_get_int(at_node);
			mark->label = g_strdup_printf(
				"%s %s %s %s", mark->routine,
				fired ? "\342\226\262" : "\302\267",
				clock != NULL ? clock : "?",
				fired ? "fire" : mark->result);
		}

		g_ptr_array_add(marks, mark);
	}

	return marks;
}

gchar *
clawt_lrg_condition_marks_line(GPtrArray *marks, const gchar *day)
{
	GString *text = g_string_new(NULL);
	guint i;

	for (i = 0; marks != NULL && i < marks->len; i++) {
		ClawtLrgCondMark *mark = g_ptr_array_index(marks, i);

		if (g_strcmp0(mark->day, day) != 0)
			continue;

		if (text->len > 0)
			g_string_append(text, "  ");

		g_string_append(text, mark->label);
	}

	if (text->len == 0) {
		g_string_free(text, TRUE);
		return NULL;
	}

	return g_string_free(text, FALSE);
}

gboolean
clawt_lrg_condition_is_conditional(JsonObject *routine)
{
	return routine != NULL &&
	       g_strcmp0(string_member(routine, "kind"), "conditional") == 0;
}
