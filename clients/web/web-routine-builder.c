/*
 * web-routine-builder.c - The conditional routine builder, without script
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A conditional routine is checked by code and wakes its agent only when
 * a condition tree holds (docs/routines.org, "Conditional routines").
 * This builds that tree in a browser.
 *
 * Nothing here needs JavaScript.  The page is one ordinary POST form.
 * Every row, group and remove control is a submit button named `action`;
 * the server reads the whole posted form into a model, applies the one
 * action, and draws the form again from the model.  A script could only
 * make that quicker, and none is written, so there is nothing for it to
 * get out of step with.
 *
 * A validation error names a path (`when.all[0].matches: ...`); it is
 * drawn at the top of the page and again on the row that owns the path.
 * Test now shows a file content check's count and first matching lines.
 *
 * Field names are a path.  The root is `w`; its children are `w.0`,
 * `w.1`; a leaf's own fields are `w.0.f.timeout`.  Rows are re-numbered
 * on every draw, so a removed row leaves no gap to remember.
 *
 * Everything an operator types, and everything a check printed, is
 * untrusted: commands, regexes, URLs and outputs.  Text goes into the
 * page as text content, which htmx-glib escapes, and into attributes only
 * through the node's setters, which quote and escape them (this library's
 * escape_attr does `"` and `&`, and every attribute here is quoted).  No
 * such value is ever placed in a script.
 *
 * The POST routes sit behind the same-origin middleware in main.c like
 * every other write, which is the CSRF protection the other forms have.
 */

#include "web-pages.h"

#include <string.h>

/* -- What a leaf holds ------------------------------------------- */

typedef enum {
	RB_STR,
	RB_TEXT,	/* a string kept as typed: spaces are part of it */
	RB_INT,
	RB_NUM,
	RB_BOOL,
	RB_LIST,
	RB_ENUM,
	RB_MAP,
	RB_CODE,
	RB_DAYS
} RbFieldType;

typedef struct {
	const gchar  *name;
	const gchar  *label;
	RbFieldType   type;
	const gchar  *choices;	/* RB_ENUM: the nicks, space separated */
	const gchar  *hint;
} RbField;

typedef struct {
	const gchar  *kind;
	const gchar  *label;
	const RbField *fields;
} RbKind;

#define RB_END { NULL, NULL, RB_STR, NULL, NULL }

static const RbField RB_F_COMMAND[] = {
	{ "command", "Command", RB_STR, NULL,
	  "One command line, run without a shell: git status --porcelain" },
	{ "timeout", "Timeout, in seconds", RB_INT, NULL, "30 when empty" },
	{ "expect_exit", "Expected exit status", RB_INT, NULL, NULL },
	{ "stdout_matches", "Output matches (regex)", RB_STR, NULL, NULL },
	{ "stdout_json", "Output JSON test", RB_STR, NULL,
	  "path op value, for example items[0].n gt 3" },
	RB_END
};

static const RbField RB_F_SCRIPT[] = {
	{ "path", "Script, in the agent's workspace", RB_STR, NULL, NULL },
	{ "args", "Arguments", RB_LIST, NULL, "One per line" },
	{ "timeout", "Timeout, in seconds", RB_INT, NULL, "30 when empty" },
	{ "expect_exit", "Expected exit status", RB_INT, NULL, NULL },
	{ "stdout_matches", "Output matches (regex)", RB_STR, NULL, NULL },
	{ "stdout_json", "Output JSON test", RB_STR, NULL,
	  "path op value, for example items[0].n gt 3" },
	RB_END
};

static const RbField RB_F_URL[] = {
	{ "url", "URL", RB_STR, NULL, NULL },
	{ "status", "Status", RB_INT, NULL, "Any 2xx when empty" },
	{ "contains", "Body contains", RB_STR, NULL, "Case is ignored" },
	{ "json", "Body JSON test", RB_STR, NULL,
	  "path op value, for example state eq ok" },
	{ "timeout", "Timeout, in seconds", RB_INT, NULL, "30 when empty" },
	RB_END
};

static const RbField RB_F_FILE[] = {
	{ "path", "Path", RB_STR, NULL, "Or a glob, not both" },
	{ "glob", "Glob", RB_STR, NULL, "Names in one directory" },
	{ "exists", "Exists", RB_BOOL, NULL, NULL },
	{ "changed", "Changed since the last look", RB_BOOL, NULL, NULL },
	{ "mtime_within", "Changed within", RB_STR, NULL, "5m, 1h, 2d" },
	{ "count", "Count", RB_INT, NULL,
	  "Files, or matching lines, or table rows" },
	{ "count_op", "Count test", RB_ENUM, "eq ne gt gte lt lte",
	  "Empty is gte" },
	{ "contains", "Contains", RB_TEXT, NULL,
	  "A line contains this text. Case-sensitive. Content needs Path" },
	{ "ignore_case", "Ignore case", RB_BOOL, NULL, "Only with Contains" },
	{ "matches", "Matches", RB_TEXT, NULL,
	  "A regex. At least one line" },
	{ "lines_matching", "Lines matching", RB_TEXT, NULL,
	  "A regex. Count and Count test count the lines" },
	{ "table", "Table", RB_ENUM, "org markdown csv",
	  "Count and Count test count data rows of the first table" },
	{ "json_path", "JSON path", RB_TEXT, NULL,
	  "path op value, as a command's output JSON test. items.length >= 1" },
	{ "yaml_path", "YAML path", RB_TEXT, NULL,
	  "The same probe, read as YAML. Not with JSON path" },
	RB_END
};

static const RbField RB_F_TIME[] = {
	{ "days", "Days", RB_DAYS, NULL,
	  "weekdays, weekends, all, or a list: mon, tue" },
	{ "start", "From", RB_STR, NULL, "HH:MM" },
	{ "end", "To", RB_STR, NULL, "HH:MM; earlier than From is overnight" },
	{ "timezone", "Time zone", RB_STR, NULL, "America/Detroit" },
	RB_END
};

static const RbField RB_F_AGENT[] = {
	{ "agent", "Agent", RB_STR, NULL, NULL },
	{ "state", "State", RB_ENUM, "running stopped idle busy error", NULL },
	{ "minutes", "For minutes", RB_INT, NULL, "Only for idle or busy" },
	{ "queue", "Queue at least", RB_INT, NULL, NULL },
	RB_END
};

static const RbField RB_F_COMPUTER[] = {
	{ "agent", "Agent", RB_STR, NULL, NULL },
	{ "reachable", "Reachable", RB_BOOL, NULL, NULL },
	RB_END
};

static const RbField RB_F_TASK[] = {
	{ "assignee", "Assignee", RB_STR, NULL, NULL },
	{ "state", "State", RB_STR, NULL, NULL },
	{ "project", "Project", RB_STR, NULL, NULL },
	{ "age", "At least this old", RB_STR, NULL, "5m, 1h, 2d" },
	{ "count", "Count", RB_INT, NULL, NULL },
	{ "op", "Count test", RB_ENUM, "gte gt eq ne lt lte", NULL },
	RB_END
};

static const RbField RB_F_DECISION[] = {
	{ "pending_gt", "More than this many open", RB_INT, NULL, NULL },
	{ "older_than", "Oldest is at least", RB_STR, NULL, "5m, 1h, 2d" },
	RB_END
};

static const RbField RB_F_MAILBOX[] = {
	{ "agent", "Agent", RB_STR, NULL, NULL },
	{ "depth", "At least this deep", RB_INT, NULL, NULL },
	RB_END
};

static const RbField RB_F_EVENT[] = {
	{ "event", "Event kind", RB_STR, NULL, NULL },
	{ "agent", "Agent", RB_STR, NULL, NULL },
	{ "team", "Team", RB_STR, NULL, NULL },
	RB_END
};

static const RbField RB_F_ROUTINE[] = {
	{ "routine", "Routine", RB_STR, NULL, NULL },
	{ "last", "Its last run", RB_ENUM, "succeeded failed", NULL },
	RB_END
};

static const RbField RB_F_GIT[] = {
	{ "repo", "Repository", RB_STR, NULL, NULL },
	{ "ref", "Ref", RB_STR, NULL, NULL },
	{ "moved", "The ref moved", RB_BOOL, NULL, NULL },
	{ "commits", "There are new commits", RB_BOOL, NULL, NULL },
	{ "tag", "A new tag", RB_STR, NULL, NULL },
	RB_END
};

static const RbField RB_F_CRISPY[] = {
	{ "code", "Snippet", RB_CODE, NULL,
	  "Its last line starts with true or false" },
	{ "path", "Or a file in the workspace", RB_STR, NULL, "Not both" },
	{ "args", "Arguments", RB_LIST, NULL, "One per line" },
	{ "timeout", "Timeout, in seconds", RB_INT, NULL, "At most 300" },
	RB_END
};

static const RbField RB_F_VENTURE[] = {
	{ "type", "Record type", RB_STR, NULL, "Or confirmation" },
	{ "filter", "Filter", RB_MAP, NULL, "key=value, one per line" },
	{ "q", "Query", RB_STR, NULL, NULL },
	{ "older_than", "At least this old", RB_STR, NULL, "5m, 1h, 2d" },
	{ "count", "Count", RB_INT, NULL, NULL },
	{ "op", "Count test", RB_ENUM, "gte gt eq ne lt lte", NULL },
	{ "connector", "Connector", RB_STR, NULL, NULL },
	{ "timeout", "Timeout, in seconds", RB_INT, NULL, "At most 120" },
	RB_END
};

static const RbField RB_F_USAGE[] = {
	{ "measure", "Measure", RB_ENUM, "plan cost project", NULL },
	{ "provider", "Provider", RB_STR, NULL, "plan only" },
	{ "login", "Login", RB_STR, NULL, "plan only" },
	{ "window", "Window", RB_STR, NULL, "plan only" },
	{ "left_below", "Less than this percent left", RB_NUM, NULL, "plan" },
	{ "agent", "Agent", RB_STR, NULL, "cost only" },
	{ "usd_above", "Spent more than, in dollars", RB_NUM, NULL, "cost" },
	{ "project", "Project", RB_STR, NULL, "project only" },
	{ "spent_above", "Percent of the month's budget", RB_NUM, NULL,
	  "project" },
	RB_END
};

static const RbField RB_F_INTEGRATION[] = {
	{ "integration", "Integration", RB_STR, NULL, NULL },
	{ "agent", "Agent", RB_STR, NULL, NULL },
	{ "state", "State", RB_ENUM, "active inactive", NULL },
	RB_END
};

static const RbField RB_F_CONNECTOR[] = {
	{ "connector", "Connector", RB_STR, NULL, NULL },
	{ "agent", "Agent", RB_STR, NULL, NULL },
	{ "state", "State", RB_ENUM, "connected disconnected expired", NULL },
	{ "expires_within", "Token expires within", RB_STR, NULL,
	  "5m, 1h, 2d" },
	RB_END
};

static const RbKind RB_KINDS[] = {
	{ "command", "A command", RB_F_COMMAND },
	{ "script_file", "A script in the workspace", RB_F_SCRIPT },
	{ "url", "A URL", RB_F_URL },
	{ "file", "A file or a glob", RB_F_FILE },
	{ "time_window", "A time window", RB_F_TIME },
	{ "agent", "An agent's state", RB_F_AGENT },
	{ "computer", "An agent's computer", RB_F_COMPUTER },
	{ "task", "Tasks", RB_F_TASK },
	{ "decision", "Open decisions", RB_F_DECISION },
	{ "mailbox", "A mailbox", RB_F_MAILBOX },
	{ "event", "An event", RB_F_EVENT },
	{ "routine", "Another routine's last run", RB_F_ROUTINE },
	{ "git", "A git repository", RB_F_GIT },
	{ "crispy", "A crispy snippet", RB_F_CRISPY },
	{ "venture", "VENTURE records", RB_F_VENTURE },
	{ "usage", "Usage and spend", RB_F_USAGE },
	{ "integration", "An integration", RB_F_INTEGRATION },
	{ "connector", "A connector", RB_F_CONNECTOR }
};

#define RB_DEFAULT_KIND ("command")
#define RB_ROOT ("w")
#define RB_OPS ("eq ne gt gte lt lte contains")

static const RbKind *
rb_kind_find(const gchar *kind)
{
	guint i;

	for (i = 0; kind != NULL && i < G_N_ELEMENTS(RB_KINDS); i++)
		if (g_strcmp0(RB_KINDS[i].kind, kind) == 0)
			return &RB_KINDS[i];

	return NULL;
}

/* -- The model: a tree held as text ------------------------------ */

typedef enum {
	RB_LEAF,
	RB_ALL,
	RB_ANY
} RbType;

typedef struct _RbNode RbNode;

struct _RbNode {
	RbType      type;
	guint       nots;		/* how many `not`s wrap this node */
	gchar      *kind;		/* a leaf's kind */
	gchar      *for_text;	/* a leaf's `for`, as typed */
	gchar      *extra;		/* members this form has no field for, as JSON */
	JsonNode   *orig;		/* the leaf as it was read, or NULL */
	gchar      *error;		/* a validation error that names this row */
	GHashTable *fields;		/* a leaf's fields: name -> text */
	GPtrArray  *children;	/* a group's nodes */
};

static void
rb_node_free(RbNode *node)
{
	if (node == NULL)
		return;

	g_free(node->kind);
	g_free(node->for_text);
	g_free(node->extra);
	g_clear_pointer(&node->orig, json_node_unref);
	g_free(node->error);
	g_clear_pointer(&node->fields, g_hash_table_unref);
	g_clear_pointer(&node->children, g_ptr_array_unref);
	g_free(node);
}

static RbNode *
rb_node_new(RbType type)
{
	RbNode *node = g_new0(RbNode, 1);

	node->type = type;

	if (type == RB_LEAF) {
		node->kind = g_strdup(RB_DEFAULT_KIND);
		node->fields = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                     g_free, g_free);
	} else {
		node->children = g_ptr_array_new_with_free_func(
			(GDestroyNotify)rb_node_free);
	}

	return node;
}

static const gchar *
rb_type_nick(RbType type)
{
	switch (type) {
	case RB_ALL:
		return "all";
	case RB_ANY:
		return "any";
	default:
		return "leaf";
	}
}

/* -- Reading a posted form --------------------------------------- */

/*
 * Where a name's value comes from.  The route reads the request; a test
 * reads a table.  NULL is "not posted", which is not the same as "".
 */
typedef const gchar *(*RbLookup)(gpointer data, const gchar *name);

static const gchar *
rb_get(RbLookup lookup, gpointer data, const gchar *prefix, const gchar *tail)
{
	g_autofree gchar *name = g_strdup_printf("%s.%s", prefix, tail);

	return lookup(data, name);
}

static RbNode *
rb_node_from_lookup(RbLookup lookup, gpointer data, const gchar *prefix,
                    guint depth)
{
	const gchar *type_text = rb_get(lookup, data, prefix, "t");
	const gchar *nots_text = rb_get(lookup, data, prefix, "nots");
	g_autofree gchar *marker = g_strdup_printf("%s.not__present", prefix);
	const gchar *flag = rb_get(lookup, data, prefix, "not");
	RbNode *node;
	guint nots = 0;

	if (type_text == NULL || depth > 12)
		return NULL;

	if (g_strcmp0(type_text, "all") == 0)
		node = rb_node_new(RB_ALL);
	else if (g_strcmp0(type_text, "any") == 0)
		node = rb_node_new(RB_ANY);
	else
		node = rb_node_new(RB_LEAF);

	if (nots_text != NULL)
		nots = (guint)g_ascii_strtoull(nots_text, NULL, 10);

	/* The box was on the page: ticked is at least one, unticked is none. */
	if (lookup(data, marker) != NULL) {
		if (g_strcmp0(flag, "true") == 0)
			nots = MAX(nots, 1);
		else
			nots = 0;
	}

	node->nots = MIN(nots, 8);

	if (node->type == RB_LEAF) {
		const gchar *kind = rb_get(lookup, data, prefix, "k");
		const gchar *for_text = rb_get(lookup, data, prefix, "for");
		const gchar *extra = rb_get(lookup, data, prefix, "x");
		const gchar *orig = rb_get(lookup, data, prefix, "orig");
		const RbKind *spec;
		guint i;

		if (kind != NULL && *kind != '\0') {
			g_free(node->kind);
			node->kind = g_strdup(kind);
		}

		node->for_text = g_strdup(for_text != NULL ? for_text : "");

		if (extra != NULL && *extra != '\0')
			node->extra = g_strdup(extra);

		if (orig != NULL && *orig != '\0')
			node->orig = json_from_string(orig, NULL);

		spec = rb_kind_find(node->kind);

		for (i = 0; spec != NULL && spec->fields[i].name != NULL; i++) {
			g_autofree gchar *tail = g_strdup_printf(
				"f.%s", spec->fields[i].name);
			const gchar *value = rb_get(lookup, data, prefix, tail);

			if (value != NULL)
				g_hash_table_insert(node->fields,
				                    g_strdup(spec->fields[i].name),
				                    g_strdup(value));
		}

		return node;
	}

	for (;;) {
		g_autofree gchar *child_prefix = g_strdup_printf(
			"%s.%u", prefix, node->children->len);
		RbNode *child = rb_node_from_lookup(lookup, data, child_prefix,
		                                    depth + 1);

		if (child == NULL)
			break;

		g_ptr_array_add(node->children, child);
	}

	return node;
}

/* -- The model and JSON ------------------------------------------ */

static gchar *
rb_text_of_node(JsonNode *node, RbFieldType type)
{
	if (node == NULL || JSON_NODE_HOLDS_NULL(node))
		return g_strdup("");

	if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);
		g_autoptr(GString) text = g_string_new(NULL);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++) {
			g_autofree gchar *item = rb_text_of_node(
				json_array_get_element(array, i), RB_STR);

			if (i > 0)
				g_string_append(text, type == RB_DAYS ? ", " : "\n");

			g_string_append(text, item);
		}

		return g_string_free(g_steal_pointer(&text), FALSE);
	}

	if (JSON_NODE_HOLDS_OBJECT(node)) {
		JsonObject *object = json_node_get_object(node);

		/* The JSON test, written as a mapping: path op value. */
		if (json_object_has_member(object, "path") &&
		    json_object_has_member(object, "op")) {
			g_autofree gchar *value = rb_text_of_node(
				json_object_get_member(object, "value"), RB_STR);

			return g_strdup_printf(
				"%s %s %s",
				json_object_get_string_member(object, "path"),
				json_object_get_string_member(object, "op"), value);
		} else {
			g_autoptr(GString) text = g_string_new(NULL);
			g_autoptr(GList) names = json_object_get_members(object);
			GList *entry;

			for (entry = names; entry != NULL; entry = entry->next) {
				g_autofree gchar *value = rb_text_of_node(
					json_object_get_member(object, entry->data), RB_STR);

				g_string_append_printf(text, "%s=%s\n",
				                       (const gchar *)entry->data, value);
			}

			return g_string_free(g_steal_pointer(&text), FALSE);
		}
	}

	if (JSON_NODE_HOLDS_VALUE(node)) {
		GType value_type = json_node_get_value_type(node);

		if (value_type == G_TYPE_STRING)
			return g_strdup(json_node_get_string(node));

		if (value_type == G_TYPE_BOOLEAN)
			return g_strdup(json_node_get_boolean(node) ? "true" : "false");

		if (value_type == G_TYPE_INT64)
			return g_strdup_printf("%" G_GINT64_FORMAT,
			                       json_node_get_int(node));

		if (value_type == G_TYPE_DOUBLE) {
			gchar buffer[G_ASCII_DTOSTR_BUF_SIZE];

			g_ascii_dtostr(buffer, sizeof(buffer),
			               json_node_get_double(node));

			return g_strdup(buffer);
		}
	}

	return g_strdup("");
}

static RbNode *
rb_node_from_json(JsonNode *json, guint depth)
{
	JsonObject *object;
	RbNode *node;

	if (json == NULL || !JSON_NODE_HOLDS_OBJECT(json) || depth > 12)
		return NULL;

	object = json_node_get_object(json);

	if (json_object_has_member(object, "not")) {
		node = rb_node_from_json(json_object_get_member(object, "not"),
		                         depth + 1);

		if (node != NULL)
			node->nots++;

		return node;
	}

	if (json_object_has_member(object, "all") ||
	    json_object_has_member(object, "any")) {
		gboolean all = json_object_has_member(object, "all");
		JsonNode *list = json_object_get_member(object,
		                                        all ? "all" : "any");
		guint i;

		node = rb_node_new(all ? RB_ALL : RB_ANY);

		for (i = 0; list != NULL && JSON_NODE_HOLDS_ARRAY(list) &&
		            i < json_array_get_length(json_node_get_array(list));
		     i++) {
			RbNode *child = rb_node_from_json(
				json_array_get_element(json_node_get_array(list), i),
				depth + 1);

			if (child != NULL)
				g_ptr_array_add(node->children, child);
		}

		return node;
	}

	{
		const RbKind *spec;
		guint i;

		node = rb_node_new(RB_LEAF);
		g_free(node->kind);
		node->kind = g_strdup(json_object_has_member(object, "kind")
		                      ? json_object_get_string_member(object, "kind")
		                      : RB_DEFAULT_KIND);
		node->orig = json_node_copy(json);
		node->for_text = rb_text_of_node(
			json_object_get_member(object, "for"), RB_INT);
		spec = rb_kind_find(node->kind);

		for (i = 0; spec != NULL && spec->fields[i].name != NULL; i++) {
			JsonNode *member = json_object_get_member(
				object, spec->fields[i].name);

			if (member != NULL)
				g_hash_table_insert(
					node->fields, g_strdup(spec->fields[i].name),
					rb_text_of_node(member, spec->fields[i].type));
		}

		/*
		 * Whatever else the leaf carries is kept, not dropped: a field this
		 * build has no row for is the daemon's to accept or refuse, and a
		 * form that quietly lost it on Save would be editing a different
		 * routine than the one it opened.
		 */
		{
			JsonObject *rest = json_object_new();
			g_autoptr(GList) names = json_object_get_members(object);
			GList *entry;

			for (entry = names; entry != NULL; entry = entry->next) {
				const gchar *name = entry->data;
				gboolean shown = g_strcmp0(name, "kind") == 0 ||
				                 g_strcmp0(name, "for") == 0;
				guint n;

				for (n = 0; !shown && spec != NULL &&
				            spec->fields[n].name != NULL; n++)
					shown = g_strcmp0(name, spec->fields[n].name) == 0;

				if (!shown)
					json_object_set_member(
						rest, name,
						json_node_copy(json_object_get_member(object,
						                                      name)));
			}

			if (json_object_get_size(rest) > 0) {
				JsonNode *holder = json_node_new(JSON_NODE_OBJECT);

				json_node_set_object(holder, rest);
				node->extra = json_to_string(holder, FALSE);
				json_node_unref(holder);
			}

			json_object_unref(rest);
		}
	}

	return node;
}

static gboolean
rb_blank(const gchar *text)
{
	g_autofree gchar *copy = NULL;

	if (text == NULL)
		return TRUE;

	copy = g_strdup(text);
	g_strstrip(copy);

	return copy[0] == '\0';
}

static void
rb_fail(GError **error, const gchar *path, const gchar *field,
        const gchar *message)
{
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
	            "%s.%s: %s", path, field, message);
}

/* A typed value in a mapping or a number: a number, a boolean, or text. */
static JsonNode *
rb_scalar_node(const gchar *text)
{
	JsonNode *node = json_node_new(JSON_NODE_VALUE);
	gchar *end = NULL;
	gint64 whole;
	gdouble real;

	if (g_strcmp0(text, "true") == 0 || g_strcmp0(text, "false") == 0) {
		json_node_set_boolean(node, g_strcmp0(text, "true") == 0);
		return node;
	}

	whole = g_ascii_strtoll(text, &end, 10);

	if (end != text && *end == '\0') {
		json_node_set_int(node, whole);
		return node;
	}

	end = NULL;
	real = g_ascii_strtod(text, &end);

	if (text[0] != '\0' && end != text && *end == '\0') {
		json_node_set_double(node, real);
		return node;
	}

	json_node_set_string(node, text);

	return node;
}

/*
 * One field's text as JSON.  Returns %TRUE with @out_node %NULL for an
 * empty field, which is simply not set, and %FALSE with @error for a
 * value that cannot be what the field is.
 */
static gboolean
rb_field_to_json(const RbField *field, const gchar *text, const gchar *path,
                 JsonNode **out_node, GError **error)
{
	g_autofree gchar *trimmed = NULL;
	gchar *end = NULL;

	*out_node = NULL;

	if (field->type == RB_TEXT) {
		if (text != NULL && *text != '\0') {
			*out_node = json_node_new(JSON_NODE_VALUE);
			json_node_set_string(*out_node, text);
		}

		return TRUE;
	}

	if (rb_blank(text) && field->type != RB_CODE)
		return TRUE;

	if (field->type == RB_CODE && rb_blank(text))
		return TRUE;

	trimmed = g_strdup(text);
	g_strstrip(trimmed);

	switch (field->type) {
	case RB_INT: {
		gint64 value = g_ascii_strtoll(trimmed, &end, 10);

		if (end == trimmed || *end != '\0') {
			rb_fail(error, path, field->name, "a whole number");
			return FALSE;
		}

		*out_node = json_node_new(JSON_NODE_VALUE);
		json_node_set_int(*out_node, value);
		return TRUE;
	}

	case RB_NUM: {
		JsonNode *node = rb_scalar_node(trimmed);

		if (json_node_get_value_type(node) != G_TYPE_INT64 &&
		    json_node_get_value_type(node) != G_TYPE_DOUBLE) {
			json_node_unref(node);
			rb_fail(error, path, field->name, "a number");
			return FALSE;
		}

		*out_node = node;
		return TRUE;
	}

	case RB_BOOL:
		if (g_strcmp0(trimmed, "true") != 0 &&
		    g_strcmp0(trimmed, "false") != 0) {
			rb_fail(error, path, field->name, "yes or no");
			return FALSE;
		}

		*out_node = json_node_new(JSON_NODE_VALUE);
		json_node_set_boolean(*out_node, g_strcmp0(trimmed, "true") == 0);
		return TRUE;

	case RB_LIST: {
		g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
		JsonArray *array = json_array_new();
		guint i;

		/*
		 * One line, one argument, an empty line an empty one: `-m ""`
		 * is two arguments, and dropping the second makes the word after
		 * it the message.  The line break that ends the last line is not
		 * one more argument.
		 */
		for (i = 0; lines[i] != NULL; i++) {
			if (lines[i + 1] == NULL && lines[i][0] == '\0')
				break;

			json_array_add_string_element(array, lines[i]);
		}

		*out_node = json_node_new(JSON_NODE_ARRAY);
		json_node_take_array(*out_node, array);
		return TRUE;
	}

	case RB_MAP: {
		g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
		JsonObject *object = json_object_new();
		guint i;

		for (i = 0; lines[i] != NULL; i++) {
			gchar *equals;
			g_autofree gchar *key = NULL;

			g_strstrip(lines[i]);

			if (lines[i][0] == '\0')
				continue;

			equals = strchr(lines[i], '=');

			if (equals == NULL || equals == lines[i]) {
				json_object_unref(object);
				rb_fail(error, path, field->name, "key=value on each line");
				return FALSE;
			}

			key = g_strndup(lines[i], (gsize)(equals - lines[i]));
			g_strstrip(key);
			json_object_set_member(object, key,
			                       rb_scalar_node(g_strstrip(equals + 1)));
		}

		*out_node = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(*out_node, object);
		return TRUE;
	}

	case RB_DAYS: {
		if (g_strcmp0(trimmed, "weekdays") == 0 ||
		    g_strcmp0(trimmed, "weekends") == 0 ||
		    g_strcmp0(trimmed, "all") == 0) {
			*out_node = json_node_new(JSON_NODE_VALUE);
			json_node_set_string(*out_node, trimmed);
		} else {
			g_auto(GStrv) names = g_strsplit_set(trimmed, ", \t\n", -1);
			JsonArray *array = json_array_new();
			guint i;

			for (i = 0; names[i] != NULL; i++)
				if (names[i][0] != '\0')
					json_array_add_string_element(array, names[i]);

			*out_node = json_node_new(JSON_NODE_ARRAY);
			json_node_take_array(*out_node, array);
		}

		return TRUE;
	}

	case RB_CODE:
		*out_node = json_node_new(JSON_NODE_VALUE);
		json_node_set_string(*out_node, text);
		return TRUE;

	default:
		*out_node = json_node_new(JSON_NODE_VALUE);
		json_node_set_string(*out_node, trimmed);
		return TRUE;
	}
}

/*
 * The member of @node's leaf called @name as it was read, when @text is
 * what the form showed for it: a copy, or NULL when the box was changed.
 *
 * A form is text, and not everything a leaf may hold survives being text.
 * A test written as a mapping compares with a boolean, and as "path op
 * value" with a word; an empty argument and a line break are part of a
 * value and nothing in a box.  So a field nobody touched is not read back
 * out of its box at all.
 */
static JsonNode *
rb_kept(const RbNode *node, const gchar *name, RbFieldType type,
        const gchar *text)
{
	g_autofree gchar *shown = NULL;
	g_autofree gchar *posted = g_strdup(text != NULL ? text : "");
	JsonObject *object;
	JsonNode *member;

	if (node->orig == NULL || !JSON_NODE_HOLDS_OBJECT(node->orig))
		return NULL;

	object = json_node_get_object(node->orig);

	/* Another kind's field of the same name is another field. */
	if (g_strcmp0(clawt_web_member(object, "kind", RB_DEFAULT_KIND),
	              node->kind) != 0)
		return NULL;

	member = json_object_get_member(object, name);

	if (member == NULL)
		return NULL;

	shown = rb_text_of_node(member, type);
	clawt_web_unix_lines(shown);
	clawt_web_unix_lines(posted);

	return g_strcmp0(shown, posted) == 0 ? json_node_copy(member) : NULL;
}

/* The path the engine gives what is inside @node's `not` wrappers. */
static gchar *
rb_inner_path(const RbNode *node, const gchar *path)
{
	GString *inner = g_string_new(path);
	guint i;

	for (i = 0; i < node->nots; i++)
		g_string_append(inner, ".not");

	return g_string_free(inner, FALSE);
}

static JsonNode *
rb_node_to_json(const RbNode *node, const gchar *path, GError **error)
{
	JsonObject *object = json_object_new();
	g_autofree gchar *inner = rb_inner_path(node, path);
	JsonNode *result;
	guint i;

	if (node->type == RB_LEAF) {
		const RbKind *spec = rb_kind_find(node->kind);
		JsonNode *value;

		json_object_set_string_member(object, "kind", node->kind);

		value = rb_kept(node, "for", RB_INT, node->for_text);

		if (value != NULL) {
			json_object_set_member(object, "for", value);
		} else if (!rb_blank(node->for_text)) {
			JsonNode *count = NULL;
			RbField field = { "for", "for", RB_INT, NULL, NULL };

			if (!rb_field_to_json(&field, node->for_text, inner, &count,
			                      error)) {
				json_object_unref(object);
				return NULL;
			}

			if (count != NULL)
				json_object_set_member(object, "for", count);
		}

		for (i = 0; spec != NULL && spec->fields[i].name != NULL; i++) {
			const gchar *text = g_hash_table_lookup(node->fields,
			                                        spec->fields[i].name);

			if (text == NULL)
				continue;

			value = rb_kept(node, spec->fields[i].name,
			                spec->fields[i].type, text);

			if (value == NULL &&
			    !rb_field_to_json(&spec->fields[i], text, inner, &value,
			                      error)) {
				json_object_unref(object);
				return NULL;
			}

			if (value != NULL)
				json_object_set_member(object, spec->fields[i].name,
				                       value);
		}

		/* What the form had no row for goes back as it came. */
		if (node->extra != NULL) {
			g_autoptr(JsonParser) parser = json_parser_new();
			g_autoptr(GError) local = NULL;
			JsonNode *rest;
			g_autoptr(GList) names = NULL;
			GList *entry;

			if (!json_parser_load_from_data(parser, node->extra, -1,
			                                &local) ||
			    (rest = json_parser_get_root(parser)) == NULL ||
			    !JSON_NODE_HOLDS_OBJECT(rest)) {
				rb_fail(error, inner, "x", "kept fields are not a mapping");
				json_object_unref(object);
				return NULL;
			}

			names = json_object_get_members(json_node_get_object(rest));

			for (entry = names; entry != NULL; entry = entry->next)
				if (!json_object_has_member(object, entry->data))
					json_object_set_member(
						object, entry->data,
						json_node_copy(json_object_get_member(
							json_node_get_object(rest), entry->data)));
		}
	} else {
		JsonArray *list = json_array_new();

		for (i = 0; i < node->children->len; i++) {
			g_autofree gchar *child_path = g_strdup_printf(
				"%s.%s[%u]", inner, rb_type_nick(node->type), i);
			JsonNode *child = rb_node_to_json(
				g_ptr_array_index(node->children, i), child_path, error);

			if (child == NULL) {
				json_array_unref(list);
				json_object_unref(object);
				return NULL;
			}

			json_array_add_element(list, child);
		}

		json_object_set_array_member(object, rb_type_nick(node->type),
		                             list);
	}

	result = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(result, object);

	/* Each `not` wraps what is inside it. */
	for (i = 0; i < node->nots; i++) {
		JsonObject *wrapper = json_object_new();
		JsonNode *outer = json_node_new(JSON_NODE_OBJECT);

		json_object_set_member(wrapper, "not", result);
		json_node_take_object(outer, wrapper);
		result = outer;
	}

	return result;
}

/*
 * The tree as the engine would keep it: parsed, validated, and written
 * back out.  This is what the CLI stores for the same text, so the web
 * form and `clawtilla routine add --when` end in the same object.
 */
static JsonNode *
rb_tree_normal(const RbNode *root, GError **error)
{
	g_autoptr(JsonNode) raw = NULL;
	g_autoptr(ClawtCondition) tree = NULL;

	if (root == NULL) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT,
		                    "when: a condition is a mapping");
		return NULL;
	}

	raw = rb_node_to_json(root, "when", error);

	if (raw == NULL)
		return NULL;

	tree = clawt_condition_parse_json(raw, "when", error);

	if (tree == NULL)
		return NULL;

	if (!clawt_condition_validate(tree, "when", error))
		return NULL;

	return clawt_condition_to_json(tree);
}

/* -- Pathed edits: the no-JavaScript add and remove rows --------- */

/* "w.1.0" is root, child 1, its child 0.  NULL when there is no such. */
static RbNode *
rb_node_at(RbNode *root, const gchar *path, RbNode **out_parent,
           guint *out_index)
{
	g_auto(GStrv) parts = NULL;
	RbNode *node = root;
	RbNode *parent = NULL;
	guint index = 0;
	guint i;

	if (root == NULL || path == NULL || !g_str_has_prefix(path, RB_ROOT))
		return NULL;

	parts = g_strsplit(path, ".", -1);

	if (g_strcmp0(parts[0], RB_ROOT) != 0)
		return NULL;

	for (i = 1; parts[i] != NULL; i++) {
		gchar *end = NULL;
		guint64 at = g_ascii_strtoull(parts[i], &end, 10);

		if (end == parts[i] || *end != '\0' || node->children == NULL ||
		    at >= node->children->len)
			return NULL;

		parent = node;
		index = (guint)at;
		node = g_ptr_array_index(node->children, index);
	}

	if (out_parent != NULL)
		*out_parent = parent;

	if (out_index != NULL)
		*out_index = index;

	return node;
}

/*
 * `add_leaf:w.0`, `add_all:w`, `add_any:w`, `remove:w.1`.  Returns %TRUE
 * when @action was one of those, whether or not it found its row.
 */
static gboolean
rb_edit(RbNode *root, const gchar *action)
{
	const gchar *colon;
	g_autofree gchar *verb = NULL;
	RbNode *target;
	RbNode *parent = NULL;
	guint index = 0;

	if (action == NULL || root == NULL)
		return FALSE;

	colon = strchr(action, ':');

	if (colon == NULL)
		return FALSE;

	verb = g_strndup(action, (gsize)(colon - action));
	target = rb_node_at(root, colon + 1, &parent, &index);

	if (g_strcmp0(verb, "remove") == 0) {
		/* The root is the tree: there is nothing to take it out of. */
		if (target != NULL && parent != NULL)
			g_ptr_array_remove_index(parent->children, index);

		return TRUE;
	}

	if (g_strcmp0(verb, "add_leaf") == 0 ||
	    g_strcmp0(verb, "add_all") == 0 || g_strcmp0(verb, "add_any") == 0) {
		if (target != NULL && target->children != NULL)
			g_ptr_array_add(target->children,
			                rb_node_new(
			                    g_strcmp0(verb, "add_all") == 0 ? RB_ALL
			                    : g_strcmp0(verb, "add_any") == 0 ? RB_ANY
			                    : RB_LEAF));

		return TRUE;
	}

	return FALSE;
}

/* -- Routine-level fields ---------------------------------------- */

/* What a routine holds beside its tree, and what the form calls it. */
static const gchar *const RB_META[] = {
	"id", "agent", "description", "every", "schedule", "at", "weekday",
	"cron", "fire", "cooldown", "max_runs_per_day", "once", "expires",
	"error_limit", "instructions", NULL
};

typedef struct {
	GHashTable *meta;		/* RB_META name -> text */
	/*
	 * What the routine being edited held when its page was opened, by the
	 * same names, and its tree under "when" as JSON.  NULL for a new one.
	 */
	GHashTable *was;
	RbNode     *root;		/* the tree; NULL when the YAML did not parse */
	gboolean    yaml_mode;
	gchar      *yaml;		/* the textarea, in YAML mode */
	gchar      *editing;	/* the routine being edited, or NULL */
	gchar      *error;
	gchar      *note;
	JsonNode   *test;		/* a routine.test reply to show */
	GPtrArray  *agents;		/* agent ids to choose from */
} RbState;

static RbState *
rb_state_new(void)
{
	RbState *state = g_new0(RbState, 1);

	state->meta = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                    g_free);
	state->agents = g_ptr_array_new_with_free_func(g_free);

	return state;
}

static void
rb_state_free(RbState *state)
{
	if (state == NULL)
		return;

	g_clear_pointer(&state->meta, g_hash_table_unref);
	g_clear_pointer(&state->was, g_hash_table_unref);
	rb_node_free(state->root);
	g_free(state->yaml);
	g_free(state->editing);
	g_free(state->error);
	g_free(state->note);
	g_clear_pointer(&state->test, json_node_unref);
	g_clear_pointer(&state->agents, g_ptr_array_unref);
	g_free(state);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(RbState, rb_state_free)

static const gchar *
rb_meta(const RbState *state, const gchar *name)
{
	const gchar *value = g_hash_table_lookup(state->meta, name);

	return value != NULL ? value : "";
}

/*
 * Whether RB_META's @name was changed on the page.  One that was not is
 * left out of what is saved: it may have been changed elsewhere since the
 * page was opened, and what is on the page would put it back.
 */
static gboolean
rb_meta_moved(const RbState *state, const gchar *name)
{
	const gchar *was;

	if (state->was == NULL)
		return TRUE;

	was = g_hash_table_lookup(state->was, name);

	if (was == NULL)
		was = "";

	if (g_strcmp0(name, "once") == 0)
		return (g_strcmp0(was, "true") == 0) !=
		       (g_strcmp0(rb_meta(state, name), "true") == 0);

	return g_strcmp0(was, rb_meta(state, name)) != 0;
}

/*
 * Clears every row's error, and finds the deepest row whose path begins
 * @message: the path must end there or go on with `.` or `:`.
 */
static void
rb_find_error_row(RbNode *node, const gchar *path, const gchar *message,
                  RbNode **best, gsize *best_len)
{
	g_autofree gchar *inner = NULL;
	gsize length;
	guint i;

	if (node == NULL)
		return;

	g_clear_pointer(&node->error, g_free);
	inner = rb_inner_path(node, path);
	length = strlen(inner);

	if (message != NULL && strncmp(message, inner, length) == 0 &&
	    (message[length] == '.' || message[length] == ':') &&
	    length > *best_len) {
		*best = node;
		*best_len = length;
	}

	for (i = 0; node->children != NULL && i < node->children->len; i++) {
		g_autofree gchar *child = g_strdup_printf(
			"%s.%s[%u]", inner, rb_type_nick(node->type), i);

		rb_find_error_row(g_ptr_array_index(node->children, i), child,
		                  message, best, best_len);
	}
}

static void
rb_set_error(RbState *state, const gchar *message)
{
	RbNode *row = NULL;
	gsize length = 0;

	g_free(state->error);
	state->error = g_strdup(message);
	rb_find_error_row(state->root, "when", message, &row, &length);

	if (row != NULL)
		row->error = g_strdup(message);
}

/* The whole routine as one unit, from the YAML box or the builder. */
static void
rb_state_set_tree_from_yaml(RbState *state, const gchar *yaml)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtCondition) tree = clawt_condition_parse_yaml(yaml,
	                                                            &error);
	g_autoptr(JsonNode) json = NULL;

	g_clear_pointer(&state->root, rb_node_free);

	if (tree == NULL) {
		rb_set_error(state, error != NULL ? error->message
		                                  : "The YAML is not a condition.");
		return;
	}

	json = clawt_condition_to_json(tree);
	state->root = rb_node_from_json(json, 0);
}

static RbState *
rb_state_from_lookup(RbLookup lookup, gpointer data)
{
	RbState *state = rb_state_new();
	const gchar *mode = lookup(data, "mode");
	const gchar *editing = lookup(data, "editing");
	guint i;

	for (i = 0; RB_META[i] != NULL; i++) {
		const gchar *value = lookup(data, RB_META[i]);

		if (value != NULL)
			g_hash_table_insert(state->meta, g_strdup(RB_META[i]),
			                    g_strdup(value));
	}

	if (editing != NULL && *editing != '\0')
		state->editing = g_strdup(editing);

	if (state->editing != NULL && lookup(data, "was.when") != NULL) {
		state->was = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                   g_free, g_free);
		g_hash_table_insert(state->was, g_strdup("when"),
		                    g_strdup(lookup(data, "was.when")));

		for (i = 0; RB_META[i] != NULL; i++) {
			g_autofree gchar *name = g_strconcat("was.", RB_META[i],
			                                     NULL);
			const gchar *value = lookup(data, name);

			if (value != NULL)
				g_hash_table_insert(state->was,
				                    g_strdup(RB_META[i]),
				                    g_strdup(value));
		}
	}

	if (g_strcmp0(mode, "yaml") == 0) {
		const gchar *yaml = lookup(data, "yaml");

		state->yaml_mode = TRUE;
		state->yaml = g_strdup(yaml != NULL ? yaml : "");
		rb_state_set_tree_from_yaml(state, state->yaml);

		return state;
	}

	state->root = rb_node_from_lookup(lookup, data, RB_ROOT, 0);

	if (state->root == NULL)
		state->root = rb_node_new(RB_LEAF);

	return state;
}

/* A routine as routine.list gives it, for the edit page. */
static RbState *
rb_state_from_routine(JsonObject *routine)
{
	RbState *state = rb_state_new();
	JsonNode *when = json_object_get_member(routine, "when");
	guint i;

	state->was = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                   g_free);
	g_hash_table_insert(state->was, g_strdup("when"),
	                    when != NULL ? json_to_string(when, FALSE)
	                                 : g_strdup(""));

	for (i = 0; RB_META[i] != NULL; i++) {
		JsonNode *member = json_object_get_member(routine, RB_META[i]);
		gchar *text = NULL;

		if (member != NULL && !JSON_NODE_HOLDS_NULL(member))
			text = rb_text_of_node(member, RB_STR);
		else if (g_strcmp0(RB_META[i], "fire") == 0)
			text = g_strdup("on_change");
		else if (g_strcmp0(RB_META[i], "weekday") == 0)
			text = g_strdup(clawt_weekday_nth(0));

		/* The last two: what a list with nothing chosen in it posts. */
		if (text == NULL)
			continue;

		clawt_web_unix_lines(text);
		g_hash_table_insert(state->was, g_strdup(RB_META[i]),
		                    g_strdup(text));
		g_hash_table_insert(state->meta, g_strdup(RB_META[i]), text);
	}

	if (json_object_has_member(routine, "id"))
		state->editing = g_strdup(json_object_get_string_member(routine,
		                                                         "id"));

	if (when != NULL && JSON_NODE_HOLDS_OBJECT(when))
		state->root = rb_node_from_json(when, 0);

	if (state->root == NULL)
		state->root = rb_node_new(RB_LEAF);

	return state;
}

static RbState *
rb_state_blank(const gchar *agent)
{
	RbState *state = rb_state_new();

	g_hash_table_insert(state->meta, g_strdup("fire"),
	                    g_strdup("on_change"));
	g_hash_table_insert(state->meta, g_strdup("every"), g_strdup("5m"));

	if (agent != NULL)
		g_hash_table_insert(state->meta, g_strdup("agent"),
		                    g_strdup(agent));

	state->root = rb_node_new(RB_LEAF);

	return state;
}

/* Whether the tree on the page, as @when, is another than was opened. */
static gboolean
rb_when_moved(const RbState *state, JsonNode *when)
{
	const gchar *text = state->was != NULL
	                    ? g_hash_table_lookup(state->was, "when") : NULL;
	g_autoptr(JsonNode) was = NULL;
	g_autoptr(ClawtCondition) tree = NULL;
	g_autoptr(JsonNode) normal = NULL;

	if (rb_blank(text))
		return TRUE;

	was = json_from_string(text, NULL);

	if (was == NULL)
		return TRUE;

	if (json_node_equal(was, when))
		return FALSE;

	tree = clawt_condition_parse_json(was, "when", NULL);

	if (tree != NULL)
		normal = clawt_condition_to_json(tree);

	return normal == NULL || !json_node_equal(normal, when);
}

/*
 * What this page would replace that was changed since it was opened, for
 * saving @state over @routine as it is now: the refusal, or NULL.  @state
 * then holds what is there now wherever nothing was typed, so that saving
 * again is a choice made with both in view.
 */
static gchar *
rb_stale(RbState *state, JsonObject *routine)
{
	g_autoptr(RbState) now = NULL;
	g_autoptr(GString) names = g_string_new(NULL);
	g_autoptr(JsonNode) when = NULL;
	gboolean moved;
	guint i;

	if (state->was == NULL || routine == NULL)
		return NULL;

	now = rb_state_from_routine(routine);

	for (i = 0; RB_META[i] != NULL; i++) {
		const gchar *key = RB_META[i];
		const gchar *held = rb_meta(now, key);
		const gchar *was = g_hash_table_lookup(state->was, key);
		g_autofree gchar *short_text = NULL;

		if (g_strcmp0(key, "id") == 0 || !rb_meta_moved(state, key) ||
		    g_strcmp0(held, was != NULL ? was : "") == 0 ||
		    g_strcmp0(held, rb_meta(state, key)) == 0)
			continue;

		short_text = clawt_utf8_cap(held, 80);
		g_string_append_printf(names, "%s%s (now %s)",
		                       names->len > 0 ? ", " : "", key,
		                       *held != '\0' ? short_text : "not set");
	}

	when = rb_tree_normal(state->root, NULL);
	moved = when == NULL || rb_when_moved(state, when);

	if (moved && when != NULL && rb_when_moved(now, when)) {
		g_autoptr(JsonNode) then = json_from_string(
			g_hash_table_lookup(state->was, "when"), NULL);

		if (then != NULL && rb_when_moved(now, then))
			g_string_append_printf(names, "%sthe condition",
			                       names->len > 0 ? ", " : "");
	}

	if (names->len == 0)
		return NULL;

	for (i = 0; RB_META[i] != NULL; i++)
		if (!rb_meta_moved(state, RB_META[i]))
			g_hash_table_insert(state->meta, g_strdup(RB_META[i]),
			                    g_strdup(rb_meta(now, RB_META[i])));

	if (!moved) {
		g_autoptr(ClawtCondition) tree = NULL;

		g_clear_pointer(&state->root, rb_node_free);
		state->root = g_steal_pointer(&now->root);
		g_clear_pointer(&when, json_node_unref);
		when = rb_tree_normal(state->root, NULL);

		if (when != NULL)
			tree = clawt_condition_parse_json(when, "when", NULL);

		if (tree != NULL && state->yaml_mode) {
			g_free(state->yaml);
			state->yaml = clawt_condition_to_yaml(tree, NULL);
		}
	}

	g_clear_pointer(&state->was, g_hash_table_unref);
	state->was = g_steal_pointer(&now->was);

	return g_strdup_printf(
		"Changed elsewhere since this page was opened: %s. Nothing was "
		"saved. What you typed is still here: save again to replace it.",
		names->str);
}

/*
 * The IPC object for routine.add or routine.update.  The same members
 * the CLI builds from the same choices, and the tree is the engine's own
 * rendering of it, so a test can compare the two byte for byte.
 */
static JsonNode *
rb_payload(const RbState *state, GError **error)
{
	g_autoptr(JsonNode) when = NULL;
	JsonObject *payload;
	JsonNode *result;
	const gchar *id = state->editing != NULL ? state->editing
	                                         : rb_meta(state, "id");
	gboolean adding = state->editing == NULL;
	gint64 seconds = 0;
	gint year = 0;
	gint month = 0;
	gint day = 0;
	guint i;

	if (state->error != NULL && state->root == NULL) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT, state->error);
		return NULL;
	}

	if (rb_blank(id)) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a routine needs an id");
		return NULL;
	}

	if (adding && rb_blank(rb_meta(state, "agent"))) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT,
		                    "routine add needs an agent");
		return NULL;
	}

	when = rb_tree_normal(state->root, error);

	if (when == NULL)
		return NULL;

	for (i = 0; i < 2; i++) {
		const gchar *key = i == 0 ? "every" : "cooldown";
		const gchar *text = rb_meta(state, key);

		if (!rb_blank(text) &&
		    !clawt_condition_parse_duration(text, &seconds, error))
			return NULL;
	}

	if (!rb_blank(rb_meta(state, "expires")) &&
	    !clawt_condition_parse_date(rb_meta(state, "expires"), &year,
	                                &month, &day, error))
		return NULL;

	payload = json_object_new();
	json_object_set_string_member(payload, "id", id);

	if (!rb_blank(rb_meta(state, "agent")) && rb_meta_moved(state, "agent"))
		json_object_set_string_member(payload, "agent",
		                              rb_meta(state, "agent"));

	if (state->was == NULL || rb_blank(g_hash_table_lookup(state->was,
	                                                       "when")))
		json_object_set_string_member(payload, "kind", "conditional");

	if (rb_when_moved(state, when))
		json_object_set_member(payload, "when", g_steal_pointer(&when));

	for (i = 0; RB_META[i] != NULL; i++) {
		const gchar *key = RB_META[i];
		const gchar *text = rb_meta(state, key);

		if (g_strcmp0(key, "id") == 0 || g_strcmp0(key, "agent") == 0 ||
		    g_strcmp0(key, "once") == 0)
			continue;

		if (state->was != NULL) {
			if (!rb_meta_moved(state, key))
				continue;

			/*
			 * Emptied: said, because an update that says nothing keeps
			 * what was there.  A schedule has no empty; what is picked
			 * there is "use the interval", and the interval is sent.
			 */
			if (rb_blank(text)) {
				if (g_strcmp0(key, "schedule") != 0)
					json_object_set_string_member(payload, key, "");
				continue;
			}
		} else if (rb_blank(text)) {
			continue;
		}

		/* The schedule keys only mean something when there is no interval. */
		if (state->was == NULL && !rb_blank(rb_meta(state, "every")) &&
		    (g_strcmp0(key, "schedule") == 0 || g_strcmp0(key, "at") == 0 ||
		     g_strcmp0(key, "weekday") == 0 || g_strcmp0(key, "cron") == 0))
			continue;

		if (g_strcmp0(key, "max_runs_per_day") == 0 ||
		    g_strcmp0(key, "error_limit") == 0) {
			gchar *end = NULL;
			g_autofree gchar *trimmed = g_strstrip(g_strdup(text));
			gint64 number = g_ascii_strtoll(trimmed, &end, 10);

			if (end == trimmed || *end != '\0' || number < 0) {
				g_set_error(error, CLAWT_ERROR,
				            CLAWT_ERROR_INVALID_ARGUMENT,
				            "%s: a whole number, 0 or more", key);
				json_object_unref(payload);
				return NULL;
			}

			json_object_set_int_member(payload, key, number);
			continue;
		}

		json_object_set_string_member(payload, key, text);
	}

	/*
	 * `once` is sent when it is on, and sent as false when editing, so
	 * that unticking it can be saved: an update that says nothing keeps
	 * what was there.  Not when it is as it was opened.
	 */
	if (!rb_meta_moved(state, "once"))
		;
	else if (g_strcmp0(rb_meta(state, "once"), "true") == 0)
		json_object_set_boolean_member(payload, "once", TRUE);
	else if (!adding)
		json_object_set_boolean_member(payload, "once", FALSE);

	result = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(result, payload);

	return result;
}

/* routine.test's payload for the tree on the page. */
static JsonNode *
rb_test_payload(const RbState *state, GError **error)
{
	g_autoptr(JsonNode) when = NULL;
	JsonObject *payload;
	JsonNode *result;

	if (state->error != NULL && state->root == NULL) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT, state->error);
		return NULL;
	}

	if (rb_blank(rb_meta(state, "agent"))) {
		g_set_error_literal(error, CLAWT_ERROR,
		                    CLAWT_ERROR_INVALID_ARGUMENT,
		                    "Pick the agent to test as.");
		return NULL;
	}

	when = rb_tree_normal(state->root, error);

	if (when == NULL)
		return NULL;

	payload = json_object_new();
	json_object_set_string_member(payload, "agent",
	                              rb_meta(state, "agent"));
	json_object_set_member(payload, "when", g_steal_pointer(&when));

	if (state->editing != NULL)
		json_object_set_string_member(payload, "id", state->editing);

	result = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(result, payload);

	return result;
}

/* -- Drawing the form -------------------------------------------- */

static HtmxButton *
rb_submit(const gchar *label, const gchar *action, const gchar *variant)
{
	g_autoptr(HtmxButton) button = clawt_web_button(label, variant);

	htmx_element_set_attribute(HTMX_ELEMENT(button), "type", "submit");
	htmx_element_set_attribute(HTMX_ELEMENT(button), "name", "action");
	htmx_element_set_attribute(HTMX_ELEMENT(button), "value", action);

	return (HtmxButton *)g_steal_pointer(&button);
}

/* An ordinary form: it posts without a script, and nothing replaces it. */
static HtmxForm *
rb_form(const gchar *action)
{
	g_autoptr(HtmxForm) form = htmx_form_new();

	htmx_element_set_attribute(HTMX_ELEMENT(form), "action", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "method", "post");
	htmx_element_add_class(HTMX_ELEMENT(form), "rb-form");

	return (HtmxForm *)g_steal_pointer(&form);
}

static void
rb_choices(const gchar *choices, const gchar *none, GPtrArray *values,
           GPtrArray *labels)
{
	g_auto(GStrv) nicks = g_strsplit(choices, " ", -1);
	guint i;

	g_ptr_array_add(values, g_strdup(""));
	g_ptr_array_add(labels, g_strdup(none));

	for (i = 0; nicks[i] != NULL; i++) {
		g_ptr_array_add(values, g_strdup(nicks[i]));
		g_ptr_array_add(labels, g_strdup(nicks[i]));
	}

	g_ptr_array_add(values, NULL);
	g_ptr_array_add(labels, NULL);
}

static HtmxDiv *
rb_select(const gchar *label, const gchar *name, const gchar *choices,
          const gchar *none, const gchar *current)
{
	g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);

	rb_choices(choices, none, values, labels);

	return clawt_web_select_field(label, name,
	                              (const gchar *const *)values->pdata,
	                              (const gchar *const *)labels->pdata,
	                              current);
}

static HtmxElement *
rb_leaf_field(const RbField *field, const gchar *name, const gchar *value)
{
	g_autoptr(HtmxDiv) wrap = htmx_div_new();

	htmx_element_add_class(HTMX_ELEMENT(wrap), "rb-field");

	switch (field->type) {
	case RB_BOOL:
		clawt_web_add(wrap, rb_select(field->label, name,
		                              "true false", "(not set)", value));
		break;

	case RB_ENUM:
		clawt_web_add(wrap, rb_select(field->label, name, field->choices,
		                              "(not set)", value));
		break;

	case RB_LIST:
	case RB_MAP:
		clawt_web_add(wrap, clawt_web_textarea_field(field->label, name,
		                                             value, 3));
		break;

	case RB_CODE:
		clawt_web_add(wrap, clawt_web_textarea_field(field->label, name,
		                                             value, 8));
		break;

	default:
		/* A one-line box would drop the line breaks it is given. */
		if (value != NULL && strpbrk(value, "\r\n") != NULL)
			clawt_web_add(wrap, clawt_web_textarea_field(
				field->label, name, value, 3));
		else
			clawt_web_add(wrap, clawt_web_field(field->label, name,
			                                    value, NULL));
		break;
	}

	if (field->hint != NULL)
		clawt_web_add(wrap, clawt_web_text(field->hint, "small muted"));

	return HTMX_ELEMENT(g_steal_pointer(&wrap));
}

static HtmxElement *rb_render_node(const RbNode *node, const gchar *prefix,
                                   gboolean is_root);

static HtmxElement *
rb_render_node(const RbNode *node, const gchar *prefix, gboolean is_root)
{
	g_autoptr(HtmxDiv) box = htmx_div_new();
	g_autoptr(HtmxDiv) head = htmx_div_new();
	g_autofree gchar *name_t = g_strdup_printf("%s.t", prefix);
	g_autofree gchar *name_nots = g_strdup_printf("%s.nots", prefix);
	g_autofree gchar *name_not = g_strdup_printf("%s.not", prefix);
	g_autofree gchar *nots = g_strdup_printf("%u", node->nots);
	guint i;

	htmx_element_add_class(HTMX_ELEMENT(box), "rb-node");
	htmx_element_add_class(HTMX_ELEMENT(head), "rb-head");

	clawt_web_add(box, clawt_web_hidden(name_nots, nots));

	if (node->type == RB_LEAF) {
		g_autofree gchar *name_k = g_strdup_printf("%s.k", prefix);
		g_autofree gchar *name_for = g_strdup_printf("%s.for", prefix);
		g_autoptr(GPtrArray) values = g_ptr_array_new();
		g_autoptr(GPtrArray) labels = g_ptr_array_new();
		const RbKind *spec = rb_kind_find(node->kind);

		clawt_web_add(box, clawt_web_hidden(name_t, "leaf"));

		if (node->extra != NULL) {
			g_autofree gchar *name_x = g_strdup_printf("%s.x", prefix);

			clawt_web_add(box, clawt_web_hidden(name_x, node->extra));
		}

		if (node->orig != NULL) {
			g_autofree gchar *name_orig = g_strdup_printf("%s.orig",
			                                              prefix);
			g_autofree gchar *orig = json_to_string(node->orig, FALSE);

			clawt_web_add(box, clawt_web_hidden(name_orig, orig));
		}

		for (i = 0; i < G_N_ELEMENTS(RB_KINDS); i++) {
			g_ptr_array_add(values, (gpointer)RB_KINDS[i].kind);
			g_ptr_array_add(labels, (gpointer)RB_KINDS[i].label);
		}

		g_ptr_array_add(values, NULL);
		g_ptr_array_add(labels, NULL);

		clawt_web_add(head, clawt_web_select_field(
			"Check", name_k, (const gchar *const *)values->pdata,
			(const gchar *const *)labels->pdata, node->kind));
		clawt_web_add(head, clawt_web_field(
			"For this many checks in a row", name_for,
			node->for_text != NULL ? node->for_text : "", "1"));
		clawt_web_add(box, g_steal_pointer(&head));

		if (node->error != NULL)
			clawt_web_add(box, clawt_web_notice(node->error, "bad"));

		for (i = 0; spec != NULL && spec->fields[i].name != NULL; i++) {
			g_autofree gchar *name = g_strdup_printf(
				"%s.f.%s", prefix, spec->fields[i].name);
			const gchar *value = g_hash_table_lookup(
				node->fields, spec->fields[i].name);

			clawt_web_add(box, rb_leaf_field(&spec->fields[i], name,
			                                 value != NULL ? value : ""));
		}

		if (spec == NULL)
			clawt_web_add(box, clawt_web_notice(
				"This build does not know that kind. It is kept as it "
				"is, and the daemon decides whether it holds.", "bad"));
		else if (node->extra != NULL)
			clawt_web_add(box, clawt_web_text(
				"This check carries fields the form has no row for. They "
				"are kept as they are.", "small muted"));
	} else {
		g_autoptr(GPtrArray) values = g_ptr_array_new();
		g_autoptr(GPtrArray) labels = g_ptr_array_new();

		g_ptr_array_add(values, (gpointer)"all");
		g_ptr_array_add(labels, (gpointer)"All of these (and)");
		g_ptr_array_add(values, (gpointer)"any");
		g_ptr_array_add(labels, (gpointer)"Any of these (or)");
		g_ptr_array_add(values, NULL);
		g_ptr_array_add(labels, NULL);

		clawt_web_add(head, clawt_web_select_field(
			"Group", name_t, (const gchar *const *)values->pdata,
			(const gchar *const *)labels->pdata, rb_type_nick(node->type)));
		clawt_web_add(box, g_steal_pointer(&head));

		if (node->error != NULL)
			clawt_web_add(box, clawt_web_notice(node->error, "bad"));
	}

	clawt_web_add(box, clawt_web_switch_field(
		"not", name_not, "Hold when this does not", node->nots > 0));

	if (node->type != RB_LEAF) {
		g_autoptr(HtmxDiv) kids = htmx_div_new();
		g_autoptr(HtmxDiv) row = htmx_div_new();
		g_autofree gchar *add_leaf = g_strdup_printf("add_leaf:%s", prefix);
		g_autofree gchar *add_all = g_strdup_printf("add_all:%s", prefix);
		g_autofree gchar *add_any = g_strdup_printf("add_any:%s", prefix);

		htmx_element_add_class(HTMX_ELEMENT(kids), "rb-children");

		for (i = 0; i < node->children->len; i++) {
			g_autofree gchar *child_prefix = g_strdup_printf(
				"%s.%u", prefix, i);

			clawt_web_add(kids, rb_render_node(
				g_ptr_array_index(node->children, i), child_prefix,
				FALSE));
		}

		if (node->children->len == 0)
			clawt_web_add(kids, clawt_web_text(
				"Nothing in this group yet.", "small muted"));

		clawt_web_add(box, g_steal_pointer(&kids));
		htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
		clawt_web_add(row, rb_submit("Add a check", add_leaf, "default"));
		clawt_web_add(row, rb_submit("Add an all group", add_all,
		                             "default"));
		clawt_web_add(row, rb_submit("Add an any group", add_any,
		                             "default"));
		clawt_web_add(box, g_steal_pointer(&row));
	}

	if (!is_root) {
		g_autofree gchar *remove = g_strdup_printf("remove:%s", prefix);

		clawt_web_add(box, rb_submit("Remove", remove, "danger"));
	}

	return HTMX_ELEMENT(g_steal_pointer(&box));
}

/* A check can print a great deal. The page shows the start of it. */
static gchar *
rb_clip(const gchar *text)
{
	if (g_utf8_strlen(text, -1) > 400) {
		const gchar *end = g_utf8_offset_to_pointer(text, 400);

		return g_strdup_printf("%.*s ...", (gint)(end - text), text);
	}

	return g_strdup(text);
}

/*
 * A file content check's value carries `content_count` and `lines`.
 * Draws those into @cell and returns %TRUE; %FALSE for any other value.
 */
static gboolean
rb_add_content_value(HtmxTd *cell, JsonNode *value)
{
	JsonObject *object;
	const gchar *lines;
	g_autofree gchar *count = NULL;

	if (value == NULL || !JSON_NODE_HOLDS_OBJECT(value))
		return FALSE;

	object = json_node_get_object(value);

	if (!json_object_has_member(object, "content_count"))
		return FALSE;

	count = g_strdup_printf("Count: %" G_GINT64_FORMAT,
	                        clawt_web_member_int(object, "content_count", 0));
	clawt_web_add(cell, clawt_web_text(count, NULL));
	lines = clawt_web_member(object, "lines", "");

	if (*lines != '\0') {
		g_autofree gchar *shown = rb_clip(lines);

		clawt_web_add(cell, htmx_pre_new_with_text(shown));
	}

	return TRUE;
}

/* A routine.test reply as a table, one row a leaf. */
static gchar *
rb_value_text(JsonNode *value)
{
	g_autofree gchar *text = NULL;
	g_autoptr(JsonGenerator) generator = NULL;

	if (value == NULL || JSON_NODE_HOLDS_NULL(value))
		return g_strdup("");

	if (JSON_NODE_HOLDS_VALUE(value) &&
	    json_node_get_value_type(value) == G_TYPE_STRING)
		text = g_strdup(json_node_get_string(value));
	else {
		generator = json_generator_new();
		json_generator_set_root(generator, value);
		text = json_generator_to_data(generator, NULL);
	}

	return rb_clip(text);
}

static const gchar *
rb_result_tone(const gchar *result)
{
	if (g_strcmp0(result, "true") == 0)
		return "info";

	if (g_strcmp0(result, "error") == 0)
		return "bad";

	return "neutral";
}

static HtmxElement *
rb_render_test(JsonNode *reply)
{
	g_autoptr(HtmxDiv) card = clawt_web_card(
		"Test now", "Checked once, just now. Nothing was saved and "
		            "nobody was woken.");
	HtmxElement *body = clawt_web_card_body(card);
	JsonObject *root = clawt_web_root(reply);
	const gchar *result = clawt_web_member(root, "result", "?");
	const gchar *error = clawt_web_member(root, "error", NULL);
	JsonArray *leaves = clawt_web_member_array(root, "leaves");
	g_autoptr(HtmxDiv) line = htmx_div_new();
	guint i;

	clawt_web_add(line, clawt_web_text("The condition is", NULL));
	clawt_web_add(line, clawt_web_badge(result, rb_result_tone(result)));
	clawt_web_add(body, g_steal_pointer(&line));

	if (error != NULL)
		clawt_web_add(body, clawt_web_notice(error, "bad"));

	if (leaves != NULL && json_array_get_length(leaves) > 0) {
		g_autoptr(HtmxTable) table = htmx_table_new();
		g_autoptr(HtmxThead) head = htmx_thead_new();
		g_autoptr(HtmxTbody) rows = htmx_tbody_new();
		g_autoptr(HtmxTr) heading = htmx_tr_new();

		clawt_web_add(heading, htmx_th_new_with_text("Check"));
		clawt_web_add(heading, htmx_th_new_with_text("Kind"));
		clawt_web_add(heading, htmx_th_new_with_text("Result"));
		clawt_web_add(heading, htmx_th_new_with_text("Value"));
		clawt_web_add(heading, htmx_th_new_with_text("In a row"));
		htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(heading));

		for (i = 0; i < json_array_get_length(leaves); i++) {
			JsonObject *leaf = json_array_get_object_element(leaves, i);
			g_autoptr(HtmxTr) tr = htmx_tr_new();
			g_autoptr(HtmxTd) cell = htmx_td_new();
			g_autoptr(HtmxTd) value_cell = htmx_td_new();
			JsonNode *member = json_object_get_member(leaf, "value");
			g_autofree gchar *count = g_strdup_printf(
				"%" G_GINT64_FORMAT,
				clawt_web_member_int(leaf, "consecutive", 0));
			const gchar *leaf_result = clawt_web_member(leaf, "result",
			                                            "?");

			clawt_web_add(tr, htmx_td_new_with_text(
				clawt_web_member(leaf, "path", "?")));
			clawt_web_add(tr, htmx_td_new_with_text(
				clawt_web_member(leaf, "kind", "?")));
			clawt_web_add(cell, clawt_web_badge(
				leaf_result, rb_result_tone(leaf_result)));
			htmx_node_add_child(HTMX_NODE(tr), HTMX_NODE(cell));

			if (!rb_add_content_value(value_cell, member)) {
				g_autofree gchar *value = rb_value_text(member);

				htmx_node_set_text_content(HTMX_NODE(value_cell), value);
			}

			htmx_node_add_child(HTMX_NODE(tr), HTMX_NODE(value_cell));
			clawt_web_add(tr, htmx_td_new_with_text(count));
			htmx_node_add_child(HTMX_NODE(rows), HTMX_NODE(tr));
		}

		htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(head));
		htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(rows));
		htmx_element_add_class(HTMX_ELEMENT(table), "rb-table");
		clawt_web_add(body, g_steal_pointer(&table));
	}

	return HTMX_ELEMENT(g_steal_pointer(&card));
}

/* Routine-level fields: the cadence, the firing policy, the words. */
static void
rb_render_meta(HtmxElement *parent, const RbState *state)
{
	g_autoptr(GPtrArray) ids = g_ptr_array_new();
	g_autoptr(GPtrArray) fires = g_ptr_array_new();
	g_autoptr(GPtrArray) fire_labels = g_ptr_array_new();
	g_autoptr(GPtrArray) schedules = g_ptr_array_new();
	g_autoptr(GPtrArray) schedule_labels = g_ptr_array_new();
	GEnumClass *klass;
	guint i;

	if (state->editing == NULL)
		clawt_web_add(parent, clawt_web_field("Id", "id",
		                                      rb_meta(state, "id"),
		                                      "disk-watch"));
	else
		clawt_web_add(parent, clawt_web_hidden("id", state->editing));

	for (i = 0; i < state->agents->len; i++)
		g_ptr_array_add(ids, g_ptr_array_index(state->agents, i));

	g_ptr_array_add(ids, NULL);
	clawt_web_add(parent, clawt_web_select_field(
		"Agent", "agent", (const gchar *const *)ids->pdata, NULL,
		rb_meta(state, "agent")));

	/* A one-line box would join the lines of one that has several. */
	if (strpbrk(rb_meta(state, "description"), "\r\n") != NULL)
		clawt_web_add(parent, clawt_web_textarea_field(
			"Description", "description",
			rb_meta(state, "description"), 3));
	else
		clawt_web_add(parent, clawt_web_field(
			"Description", "description",
			rb_meta(state, "description"), NULL));

	clawt_web_add(parent, clawt_web_section_title("When to check"));
	clawt_web_add(parent, clawt_web_field(
		"Check every", "every", rb_meta(state, "every"), "5m"));
	clawt_web_add(parent, clawt_web_text(
		"30s, 5m, 1h, 2d. The checker runs once a minute, so a shorter "
		"interval is checked on the next tick. Leave it empty to check "
		"on the schedule below instead.", "small muted"));

	g_ptr_array_add(schedules, (gpointer)"");
	g_ptr_array_add(schedule_labels, (gpointer)"(use the interval)");

	for (i = 0; i < clawt_schedule_count(); i++) {
		g_ptr_array_add(schedules, (gpointer)clawt_schedule_nth(i));
		g_ptr_array_add(schedule_labels,
		                (gpointer)clawt_schedule_nth_label(i));
	}

	g_ptr_array_add(schedules, NULL);
	g_ptr_array_add(schedule_labels, NULL);
	clawt_web_add(parent, clawt_web_select_field(
		"Schedule", "schedule", (const gchar *const *)schedules->pdata,
		(const gchar *const *)schedule_labels->pdata,
		rb_meta(state, "schedule")));
	clawt_web_add(parent, clawt_web_field("At", "at", rb_meta(state, "at"),
	                                      "09:00"));
	clawt_web_add(parent, clawt_web_weekday_field(
		"weekday", rb_meta(state, "weekday")));
	clawt_web_add(parent, clawt_web_field("Cron", "cron",
	                                      rb_meta(state, "cron"), NULL));

	clawt_web_add(parent, clawt_web_section_title("The condition"));

	if (state->yaml_mode) {
		clawt_web_add(parent, clawt_web_hidden("mode", "yaml"));
		clawt_web_add(parent, clawt_web_textarea_field(
			"The condition as YAML", "yaml", state->yaml, 16));
		clawt_web_add(parent, clawt_web_text(
			"The same tree as the builder, in the engine's own YAML. "
			"Apply it, or go back to the builder, and it is read the "
			"way the daemon reads it.", "small muted"));
	} else {
		clawt_web_add(parent, clawt_web_hidden("mode", "builder"));

		if (state->root != NULL)
			clawt_web_add(parent, rb_render_node(state->root, RB_ROOT,
			                                     TRUE));
	}

	clawt_web_add(parent, clawt_web_section_title("When it holds"));

	klass = g_type_class_ref(CLAWT_TYPE_ROUTINE_FIRE);

	for (i = 0; i < klass->n_values; i++) {
		g_ptr_array_add(fires, (gpointer)klass->values[i].value_nick);
		g_ptr_array_add(fire_labels, (gpointer)(
			g_strcmp0(klass->values[i].value_nick, "on_change") == 0
			? "Once, when it becomes true"
			: "On every check that is true"));
	}

	g_ptr_array_add(fires, NULL);
	g_ptr_array_add(fire_labels, NULL);
	clawt_web_add(parent, clawt_web_select_field(
		"Wake the agent", "fire", (const gchar *const *)fires->pdata,
		(const gchar *const *)fire_labels->pdata, rb_meta(state, "fire")));
	g_type_class_unref(klass);

	clawt_web_add(parent, clawt_web_field("Cooldown", "cooldown",
	                                      rb_meta(state, "cooldown"), "1h"));
	clawt_web_add(parent, clawt_web_field(
		"At most this many wakes a day", "max_runs_per_day",
		rb_meta(state, "max_runs_per_day"), "0 is no limit"));
	clawt_web_add(parent, clawt_web_switch_field(
		"Once", "once", "Turn the routine off after it has woken the agent.",
		g_strcmp0(rb_meta(state, "once"), "true") == 0));
	clawt_web_add(parent, clawt_web_field(
		"Last day", "expires", rb_meta(state, "expires"), "2026-12-31"));
	clawt_web_add(parent, clawt_web_field(
		"Raise a problem after this many errors in a row", "error_limit",
		rb_meta(state, "error_limit"), "3; 0 is never"));
	clawt_web_add(parent, clawt_web_textarea_field(
		"What the agent is asked", "instructions",
		rb_meta(state, "instructions"), 6));
}

static HtmxElement *
rb_render_form(const RbState *state)
{
	g_autoptr(HtmxDiv) card = clawt_web_card(
		state->editing != NULL ? state->editing : "New conditional routine",
		"Checked by code on a schedule. The agent is woken, and a model "
		"turn is spent, only when the condition holds.");
	HtmxElement *body = clawt_web_card_body(card);
	g_autoptr(HtmxForm) form = rb_form("/routines/conditional/build");
	g_autoptr(HtmxDiv) row = htmx_div_new();

	if (state->editing != NULL)
		clawt_web_add(form, clawt_web_hidden("editing", state->editing));

	/* Carried through every redraw, which is why it is not the boxes. */
	if (state->was != NULL) {
		GHashTableIter iter;
		gpointer key;
		gpointer value;

		g_hash_table_iter_init(&iter, state->was);

		while (g_hash_table_iter_next(&iter, &key, &value)) {
			g_autofree gchar *name = g_strconcat("was.", key, NULL);

			clawt_web_add(form, clawt_web_hidden(name, value));
		}
	}

	/*
	 * The first submit button is what Enter presses, so it is the one
	 * that does nothing but draw the form again.
	 */
	htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
	clawt_web_add(row, rb_submit("Update the form", "refresh", "default"));
	clawt_web_add(form, g_steal_pointer(&row));

	rb_render_meta(HTMX_ELEMENT(form), state);

	row = htmx_div_new();
	htmx_element_add_class(HTMX_ELEMENT(row), "btn-row");
	clawt_web_add(row, rb_submit("Test now", "test", "default"));
	clawt_web_add(row, rb_submit(state->editing != NULL ? "Save"
	                                                    : "Add routine",
	                             "save", "primary"));

	if (state->yaml_mode)
		clawt_web_add(row, rb_submit("Back to the builder", "to_builder",
		                             "default"));
	else
		clawt_web_add(row, rb_submit("Edit as YAML", "to_yaml", "default"));

	clawt_web_add(form, g_steal_pointer(&row));
	htmx_node_add_child(HTMX_NODE(body), HTMX_NODE(form));

	return HTMX_ELEMENT(g_steal_pointer(&card));
}

/* The page body: the chooser, the notes, the form, the test. */
static HtmxElement *
rb_render_view(const RbState *state, const gchar *agent_id)
{
	g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
	g_autoptr(HtmxDiv) pad = htmx_div_new();
	g_autoptr(HtmxDiv) choose = htmx_div_new();
	g_autofree gchar *simple_url = clawt_web_agent_url(
		agent_id, CLAWT_PAGE_ROUTINES);
	g_autoptr(HtmxA) simple = htmx_a_new_with_href(simple_url);

	htmx_element_add_class(view, "view");
	htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");
	clawt_web_add(pad, clawt_web_section_title(
		state->editing != NULL ? "Edit the condition"
		                       : "New conditional routine"));

	if (state->editing == NULL) {
		htmx_element_add_class(HTMX_ELEMENT(choose), "btn-row");
		htmx_node_set_text_content(HTMX_NODE(simple), "Simple");
		htmx_element_add_class(HTMX_ELEMENT(simple), "btn");
		clawt_web_add(choose, clawt_web_text(
			"A new routine is simple or conditional.", NULL));
		htmx_node_add_child(HTMX_NODE(choose), HTMX_NODE(simple));
		clawt_web_add(choose, clawt_web_badge("Conditional", "info"));
		clawt_web_add(pad, g_steal_pointer(&choose));
	}

	if (state->error != NULL)
		clawt_web_add(pad, clawt_web_notice(state->error, "bad"));

	if (state->note != NULL)
		clawt_web_add(pad, clawt_web_notice(state->note, NULL));

	clawt_web_add(pad, rb_render_form(state));

	if (state->test != NULL)
		clawt_web_add(pad, rb_render_test(state->test));

	htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

	return g_steal_pointer(&view);
}

/* -- The list: kind, last check, result, last fire --------------- */

static gchar *
rb_time_text(gint64 microseconds)
{
	g_autoptr(GDateTime) when = NULL;

	if (microseconds <= 0)
		return g_strdup("never");

	when = g_date_time_new_from_unix_local(microseconds / G_USEC_PER_SEC);

	if (when == NULL)
		return g_strdup("never");

	return g_date_time_format(when, "%Y-%m-%d %H:%M:%S");
}

/*
 * The newest check, its result, and the newest check that woke the agent.
 * Either may be absent: a routine nobody has checked yet has neither.
 */
static void
rb_history_summary(JsonObject *history, gint64 *last_at,
                   const gchar **last_result, gint64 *fired_at)
{
	JsonArray *checks = clawt_web_member_array(history, "checks");
	guint i;

	*last_at = 0;
	*last_result = NULL;
	*fired_at = 0;

	for (i = 0; checks != NULL && i < json_array_get_length(checks); i++) {
		JsonObject *check = json_array_get_object_element(checks, i);
		gint64 at = clawt_web_member_int(check, "at", 0);

		if (at >= *last_at) {
			*last_at = at;
			*last_result = clawt_web_member(check, "result", NULL);
		}

		if (clawt_web_schema_flag(check, "fired") && at >= *fired_at)
			*fired_at = at;
	}
}

HtmxElement *
clawt_web_routine_check_line(ClawtWebApp *app, JsonObject *routine)
{
	g_autoptr(HtmxDiv) line = htmx_div_new();
	const gchar *kind = clawt_web_member(routine, "kind", "simple");
	const gchar *id = clawt_web_member(routine, "id", "");

	htmx_element_add_class(HTMX_ELEMENT(line), "rb-line");
	clawt_web_add(line, clawt_web_badge(kind, g_strcmp0(kind,
	                                                    "conditional") == 0
	                                          ? "info" : "neutral"));

	if (g_strcmp0(kind, "conditional") == 0) {
		g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
		g_autoptr(JsonNode) reply = NULL;
		g_autofree gchar *escaped = g_uri_escape_string(id, NULL, FALSE);
		g_autofree gchar *edit_url = g_strdup_printf(
			"/routines/%s/condition", escaped);
		g_autofree gchar *history_url = g_strdup_printf(
			"/routines/%s/history", escaped);
		g_autoptr(HtmxA) edit = htmx_a_new_with_href(edit_url);
		g_autoptr(HtmxA) history = htmx_a_new_with_href(history_url);
		gint64 last_at = 0;
		gint64 fired_at = 0;
		const gchar *last_result = NULL;
		g_autofree gchar *last_text = NULL;
		g_autofree gchar *fired_text = NULL;
		g_autofree gchar *summary = NULL;

		clawt_web_payload_set(payload, "id", id);
		clawt_web_payload_set_int(payload, "limit", 0);
		reply = clawt_web_app_call(app, "routine.history",
		                           clawt_web_payload_take(
			                           g_steal_pointer(&payload)));

		if (reply != NULL)
			rb_history_summary(clawt_web_root(reply), &last_at,
			                   &last_result, &fired_at);

		last_text = rb_time_text(last_at);
		fired_text = rb_time_text(fired_at);
		summary = g_strdup_printf("Last check: %s. Result: %s. Last fire: %s.",
		                          last_text,
		                          last_result != NULL ? last_result
		                                              : "not checked yet",
		                          fired_text);
		clawt_web_add(line, clawt_web_text(summary, "small muted"));

		htmx_node_set_text_content(HTMX_NODE(edit), "Edit the condition");
		htmx_node_set_text_content(HTMX_NODE(history), "History");
		htmx_node_add_child(HTMX_NODE(line), HTMX_NODE(edit));
		htmx_node_add_child(HTMX_NODE(line), HTMX_NODE(history));
	}

	return HTMX_ELEMENT(g_steal_pointer(&line));
}

/* -- The history page -------------------------------------------- */

static HtmxElement *
rb_render_history(const gchar *id, JsonObject *history, const gchar *agent_id)
{
	g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
	g_autoptr(HtmxDiv) pad = htmx_div_new();
	g_autoptr(HtmxDiv) card = NULL;
	HtmxElement *body;
	JsonArray *checks = clawt_web_member_array(history, "checks");
	g_autofree gchar *back_url = clawt_web_agent_url(agent_id,
	                                                 CLAWT_PAGE_ROUTINES);
	g_autoptr(HtmxA) back = htmx_a_new_with_href(back_url);
	guint i;

	htmx_element_add_class(view, "view");
	htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");
	htmx_node_set_text_content(HTMX_NODE(back), "Back to the routines");
	htmx_node_add_child(HTMX_NODE(pad), HTMX_NODE(back));
	clawt_web_add(pad, clawt_web_section_title("Checks"));

	card = clawt_web_card(id, "The newest check is first. A true check "
	                          "that did not wake the agent says why.");
	body = clawt_web_card_body(card);

	if (checks == NULL || json_array_get_length(checks) == 0) {
		clawt_web_add(body, clawt_web_empty("No checks yet", NULL));
	} else {
		g_autoptr(HtmxTable) table = htmx_table_new();
		g_autoptr(HtmxThead) head = htmx_thead_new();
		g_autoptr(HtmxTbody) rows = htmx_tbody_new();
		g_autoptr(HtmxTr) heading = htmx_tr_new();

		clawt_web_add(heading, htmx_th_new_with_text("When"));
		clawt_web_add(heading, htmx_th_new_with_text("Result"));
		clawt_web_add(heading, htmx_th_new_with_text("Woke the agent"));
		clawt_web_add(heading, htmx_th_new_with_text("Why not"));
		clawt_web_add(heading, htmx_th_new_with_text("Checks"));
		htmx_node_add_child(HTMX_NODE(head), HTMX_NODE(heading));

		for (i = json_array_get_length(checks); i > 0; i--) {
			JsonObject *check = json_array_get_object_element(checks,
			                                                  i - 1);
			JsonArray *leaves = clawt_web_member_array(check, "leaves");
			g_autoptr(HtmxTr) tr = htmx_tr_new();
			g_autoptr(HtmxTd) result_cell = htmx_td_new();
			g_autoptr(HtmxTd) leaf_cell = htmx_td_new();
			g_autofree gchar *when = rb_time_text(
				clawt_web_member_int(check, "at", 0));
			const gchar *result = clawt_web_member(check, "result", "?");
			guint n;

			clawt_web_add(tr, htmx_td_new_with_text(when));
			clawt_web_add(result_cell, clawt_web_badge(
				result, rb_result_tone(result)));
			htmx_node_add_child(HTMX_NODE(tr), HTMX_NODE(result_cell));
			clawt_web_add(tr, htmx_td_new_with_text(
				clawt_web_schema_flag(check, "fired") ? "yes" : "no"));
			clawt_web_add(tr, htmx_td_new_with_text(
				clawt_web_member(check, "suppress", "")));

			for (n = 0; leaves != NULL && n < json_array_get_length(leaves);
			     n++) {
				JsonObject *leaf = json_array_get_object_element(leaves,
				                                                 n);
				g_autoptr(HtmxDiv) item = htmx_div_new();
				g_autofree gchar *value = rb_value_text(
					json_object_get_member(leaf, "value"));
				g_autofree gchar *text = g_strdup_printf(
					"%s %s: %s %s",
					clawt_web_member(leaf, "path", "?"),
					clawt_web_member(leaf, "kind", "?"),
					clawt_web_member(leaf, "result", "?"), value);

				htmx_node_set_text_content(HTMX_NODE(item), text);
				htmx_node_add_child(HTMX_NODE(leaf_cell),
				                    HTMX_NODE(item));
			}

			htmx_node_add_child(HTMX_NODE(tr), HTMX_NODE(leaf_cell));
			htmx_node_add_child(HTMX_NODE(rows), HTMX_NODE(tr));
		}

		htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(head));
		htmx_node_add_child(HTMX_NODE(table), HTMX_NODE(rows));
		htmx_element_add_class(HTMX_ELEMENT(table), "rb-table");
		clawt_web_add(body, g_steal_pointer(&table));
	}

	clawt_web_add(pad, g_steal_pointer(&card));
	htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

	return g_steal_pointer(&view);
}

/* -- Routes ------------------------------------------------------ */

/*
 * A route parameter, percent-decoded.  clawt_web_param() is the same and
 * lives with the fleet page, which this file is built without in the test.
 */
static gchar *
rb_param(GHashTable *params, const gchar *name)
{
	const gchar *raw = params != NULL ? g_hash_table_lookup(params, name)
	                                  : NULL;

	return raw != NULL ? g_uri_unescape_string(raw, NULL) : NULL;
}

static const gchar *
rb_request_lookup(gpointer data, const gchar *name)
{
	const gchar *value = htmx_request_get_form_value(data, name);

	/* as clawt_web_form_value(): the request's own copy, put right once */
	clawt_web_unix_lines((gchar *)value);

	return value;
}

/* The fleet's agent ids, for the agent select and the page's frame. */
static void
rb_load_agents(ClawtWebApp *app, RbState *state)
{
	g_autoptr(JsonNode) reply = clawt_web_app_call(app, "agent.list", NULL);
	JsonArray *agents = clawt_web_member_array(clawt_web_root(reply),
	                                           "agents");
	guint i;

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		const gchar *id = clawt_web_member(
			json_array_get_object_element(agents, i), "id", NULL);

		if (id != NULL)
			g_ptr_array_add(state->agents, g_strdup(id));
	}
}

static HtmxResponse *
rb_respond(ClawtWebApp *app, HtmxRequest *request, RbState *state)
{
	g_autoptr(HtmxElement) view = NULL;
	g_autofree gchar *html = NULL;
	const gchar *agent = state->agents->len > 0
	                     ? g_ptr_array_index(state->agents, 0) : NULL;

	if (!rb_blank(rb_meta(state, "agent")))
		agent = rb_meta(state, "agent");

	view = rb_render_view(state, agent);
	html = clawt_web_page(app, agent, CLAWT_PAGE_ROUTINES, view, request);

	return clawt_web_html_response(html);
}

static HtmxResponse *
on_builder_new(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	ClawtWebApp *app = user_data;
	const gchar *agent = htmx_request_get_query_param(request, "agent");
	g_autoptr(RbState) state = rb_state_blank(agent);

	(void)params;

	rb_load_agents(app, state);

	if (agent == NULL && state->agents->len > 0)
		g_hash_table_insert(state->meta, g_strdup("agent"),
		                    g_strdup(g_ptr_array_index(state->agents, 0)));

	return rb_respond(app, request, state);
}

static JsonObject *
rb_find_routine(JsonNode *list, const gchar *id)
{
	JsonArray *routines = clawt_web_member_array(clawt_web_root(list),
	                                             "routines");
	guint i;

	for (i = 0; routines != NULL && i < json_array_get_length(routines);
	     i++) {
		JsonObject *routine = json_array_get_object_element(routines, i);

		if (g_strcmp0(clawt_web_member(routine, "id", NULL), id) == 0)
			return routine;
	}

	return NULL;
}

static HtmxResponse *
on_builder_edit(HtmxRequest *request, GHashTable *params, gpointer user_data)
{
	ClawtWebApp *app = user_data;
	g_autofree gchar *id = rb_param(params, "routine");
	g_autoptr(JsonNode) list = clawt_web_app_call(app, "routine.list", NULL);
	JsonObject *routine = rb_find_routine(list, id);
	g_autoptr(RbState) state = NULL;

	if (routine == NULL) {
		state = rb_state_blank(NULL);
		rb_set_error(state, "There is no such routine.");
	} else {
		state = rb_state_from_routine(routine);
	}

	rb_load_agents(app, state);

	return rb_respond(app, request, state);
}

static HtmxResponse *
on_builder_history(HtmxRequest *request, GHashTable *params,
                   gpointer user_data)
{
	ClawtWebApp *app = user_data;
	g_autofree gchar *id = rb_param(params, "routine");
	g_autoptr(ClawtWebPayload) payload = clawt_web_payload_new();
	g_autoptr(JsonNode) reply = NULL;
	g_autoptr(JsonNode) list = clawt_web_app_call(app, "routine.list", NULL);
	JsonObject *routine = rb_find_routine(list, id);
	g_autoptr(HtmxElement) view = NULL;
	g_autofree gchar *html = NULL;
	g_autofree gchar *agent = g_strdup(
		routine != NULL ? clawt_web_member(routine, "agent", NULL) : NULL);

	clawt_web_payload_set(payload, "id", id);
	reply = clawt_web_app_call(app, "routine.history",
	                           clawt_web_payload_take(
		                           g_steal_pointer(&payload)));

	if (reply == NULL) {
		g_autoptr(RbState) state = rb_state_blank(NULL);

		rb_load_agents(app, state);
		rb_set_error(state, clawt_web_app_last_error(app));

		return rb_respond(app, request, state);
	}

	view = rb_render_history(id, clawt_web_root(reply), agent);
	html = clawt_web_page(app, agent, CLAWT_PAGE_ROUTINES, view, request);

	return clawt_web_html_response(html);
}

static HtmxResponse *
on_builder_build(HtmxRequest *request, GHashTable *params,
                 gpointer user_data)
{
	ClawtWebApp *app = user_data;
	const gchar *action = htmx_request_get_form_value(request, "action");
	g_autoptr(RbState) state = rb_state_from_lookup(rb_request_lookup,
	                                                request);
	g_autoptr(GError) error = NULL;

	(void)params;

	rb_load_agents(app, state);

	/* A row to add or take out, in the builder: then draw it again. */
	if (!state->yaml_mode && rb_edit(state->root, action))
		return rb_respond(app, request, state);

	if (g_strcmp0(action, "to_yaml") == 0) {
		g_autoptr(JsonNode) when = rb_tree_normal(state->root, &error);
		g_autoptr(ClawtCondition) tree = NULL;

		if (when != NULL)
			tree = clawt_condition_parse_json(when, "when", &error);

		if (tree != NULL) {
			g_free(state->yaml);
			state->yaml = clawt_condition_to_yaml(tree, &error);
		}

		if (state->yaml == NULL)
			rb_set_error(state, error != NULL ? error->message
			                                  : "No YAML could be written.");
		else
			state->yaml_mode = TRUE;

		return rb_respond(app, request, state);
	}

	if (g_strcmp0(action, "to_builder") == 0) {
		/* Already read from the box: a bad one leaves it where it is. */
		if (state->root != NULL)
			state->yaml_mode = FALSE;

		return rb_respond(app, request, state);
	}

	if (g_strcmp0(action, "test") == 0) {
		g_autoptr(JsonNode) payload = rb_test_payload(state, &error);

		if (payload == NULL) {
			rb_set_error(state, error->message);
		} else {
			JsonNode *reply = clawt_web_app_call(
				app, "routine.test", g_steal_pointer(&payload));

			if (reply == NULL)
				rb_set_error(state, clawt_web_app_last_error(app));
			else
				state->test = reply;
		}

		return rb_respond(app, request, state);
	}

	if (g_strcmp0(action, "save") == 0) {
		g_autoptr(JsonNode) payload = NULL;
		g_autoptr(JsonNode) reply = NULL;
		g_autofree gchar *where = NULL;

		if (state->was != NULL) {
			g_autoptr(JsonNode) list = clawt_web_app_call(
				app, "routine.list", NULL);
			g_autofree gchar *stale = rb_stale(
				state, rb_find_routine(list, state->editing));

			if (stale != NULL) {
				rb_set_error(state, stale);

				return rb_respond(app, request, state);
			}
		}

		payload = rb_payload(state, &error);

		if (payload == NULL) {
			rb_set_error(state, error->message);

			return rb_respond(app, request, state);
		}

		where = clawt_web_agent_url(rb_meta(state, "agent"),
		                            CLAWT_PAGE_ROUTINES);

		/* The id alone: nothing on the page was touched. */
		if (state->editing != NULL &&
		    json_object_get_size(json_node_get_object(payload)) <= 1)
			return clawt_web_redirect(request, where);

		reply = clawt_web_app_call(
			app, state->editing != NULL ? "routine.update" : "routine.add",
			g_steal_pointer(&payload));

		if (reply == NULL) {
			rb_set_error(state, clawt_web_app_last_error(app));

			return rb_respond(app, request, state);
		}

		return clawt_web_redirect(request, where);
	}

	/* "refresh", and anything else, only draws what was posted. */
	return rb_respond(app, request, state);
}

void
clawt_web_register_routine_builder(HtmxRouter *router, ClawtWebApp *app)
{
	htmx_router_get(router, "/routines/conditional/new", on_builder_new,
	                app);
	htmx_router_get(router, "/routines/:routine/condition", on_builder_edit,
	                app);
	htmx_router_get(router, "/routines/:routine/history",
	                on_builder_history, app);
	htmx_router_post(router, "/routines/conditional/build",
	                 on_builder_build, app);
}
