/*
 * clawt-condition-eval.c - Walk a condition tree and judge each leaf
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A leaf does not wake anybody and does not touch the routine runner.
 * It asks the context for a fact (or runs one command on the routine's
 * own computer) and compares.  The walk evaluates every child, so a
 * log of a false `all` still shows the sibling that would have been an
 * error, and then combines by the rule in clawt-condition.h.
 */

#include "clawtilla.h"
#include "wait/clawt-condition-private.h"
#include "wait/clawt-wait.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "yaml-parser.h"

/* ── Small readers ───────────────────────────────────────────────── */

static void
fail_field(GError **error, const gchar *path, const gchar *field,
           const gchar *what)
{
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
	            "%s.%s: %s", path, field, what);
}

static gboolean
known_fields(JsonObject *fields, const gchar *path,
             const gchar *const *allowed, GError **error)
{
	g_autoptr(GList) members = json_object_get_members(fields);
	GList *link;

	for (link = members; link != NULL; link = link->next) {
		const gchar *name = link->data;
		guint i;
		gboolean known = FALSE;

		for (i = 0; allowed[i] != NULL; i++) {
			if (g_strcmp0(name, allowed[i]) == 0) {
				known = TRUE;
				break;
			}
		}

		if (!known) {
			fail_field(error, path, name, "unknown field");
			return FALSE;
		}
	}

	return TRUE;
}

static gboolean
is_string_node(JsonNode *node)
{
	return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_STRING;
}

static gboolean
is_int_node(JsonNode *node)
{
	return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_INT64;
}

static gboolean
is_bool_node(JsonNode *node)
{
	return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_BOOLEAN;
}

static const gchar *
need_string(JsonObject *fields, const gchar *key, const gchar *path,
            GError **error)
{
	JsonNode *node = json_object_has_member(fields, key)
	                 ? json_object_get_member(fields, key) : NULL;
	const gchar *text;

	if (!is_string_node(node)) {
		fail_field(error, path, key, "must be a string");
		return NULL;
	}

	text = json_object_get_string_member(fields, key);

	if (text == NULL || *text == '\0') {
		fail_field(error, path, key, "is required");
		return NULL;
	}

	return text;
}

static const gchar *
opt_string(JsonObject *fields, const gchar *key, const gchar *path,
           GError **error)
{
	JsonNode *node;

	if (!json_object_has_member(fields, key))
		return NULL;

	node = json_object_get_member(fields, key);

	if (!is_string_node(node)) {
		fail_field(error, path, key, "must be a string");
		return NULL;
	}

	return json_object_get_string_member(fields, key);
}

static gboolean
opt_bool(JsonObject *fields, const gchar *key, const gchar *path,
         gboolean *out_set, gboolean *out_value, GError **error)
{
	JsonNode *node;

	*out_set = FALSE;

	if (!json_object_has_member(fields, key))
		return TRUE;

	node = json_object_get_member(fields, key);

	if (!is_bool_node(node)) {
		fail_field(error, path, key, "must be true or false");
		return FALSE;
	}

	*out_set = TRUE;
	*out_value = json_object_get_boolean_member(fields, key);

	return TRUE;
}

static gboolean
opt_int(JsonObject *fields, const gchar *key, const gchar *path,
        gboolean *out_set, gint64 *out_value, GError **error)
{
	JsonNode *node;

	*out_set = FALSE;

	if (!json_object_has_member(fields, key))
		return TRUE;

	node = json_object_get_member(fields, key);

	if (!is_int_node(node)) {
		fail_field(error, path, key, "must be a whole number");
		return FALSE;
	}

	*out_set = TRUE;
	*out_value = json_object_get_int_member(fields, key);

	return TRUE;
}

static gboolean
check_timeout(JsonObject *fields, const gchar *path, GError **error)
{
	JsonNode *node;
	gboolean set = FALSE;
	gint64 seconds = 0;

	if (!json_object_has_member(fields, "timeout"))
		return TRUE;

	node = json_object_get_member(fields, "timeout");

	if (is_int_node(node)) {
		if (json_node_get_int(node) < 1) {
			fail_field(error, path, "timeout", "must be at least 1 second");
			return FALSE;
		}

		return TRUE;
	}

	if (!is_string_node(node)) {
		fail_field(error, path, "timeout", "must be a duration (30s, 5m)");
		return FALSE;
	}

	if (!clawt_condition_parse_duration(json_node_get_string(node), &seconds,
	                                    NULL) ||
	    seconds < 1) {
		fail_field(error, path, "timeout", "must be a duration (30s, 5m)");
		return FALSE;
	}

	(void)set;

	return TRUE;
}

/*
 * command, script_file and git refuse an hour or more.  check_timeout()
 * does not: a URL leaf still accepts one and the daemon maps it back to
 * the default, and crispy and venture clamp lower after that shared check.
 */
static gboolean
check_exec_timeout(JsonObject *fields, const gchar *path, GError **error)
{
	JsonNode *node;
	gint64 seconds = 0;

	if (!check_timeout(fields, path, error))
		return FALSE;

	if (!json_object_has_member(fields, "timeout"))
		return TRUE;

	node = json_object_get_member(fields, "timeout");

	if (is_int_node(node))
		seconds = json_node_get_int(node);
	else if (is_string_node(node))
		clawt_condition_parse_duration(json_node_get_string(node),
		                               &seconds, NULL);
	else
		return TRUE;

	if (seconds > CLAWT_CONDITION_TIMEOUT_MAX) {
		fail_field(error, path, "timeout",
		           "must be from 1 to 3599 seconds");
		return FALSE;
	}

	return TRUE;
}

static guint
timeout_of(JsonObject *fields)
{
	JsonNode *node;
	gint64 seconds = CLAWT_CONDITION_TIMEOUT_DEFAULT;

	if (!json_object_has_member(fields, "timeout"))
		return CLAWT_CONDITION_TIMEOUT_DEFAULT;

	node = json_object_get_member(fields, "timeout");

	if (is_int_node(node))
		seconds = json_node_get_int(node);
	else if (is_string_node(node))
		clawt_condition_parse_duration(json_node_get_string(node), &seconds,
		                               NULL);

	if (seconds < 1)
		seconds = CLAWT_CONDITION_TIMEOUT_DEFAULT;

	return (guint)seconds;
}

/* The same reading, then the command/script/git ceiling.  An hour or
 * more that skipped validation is the default, not a multi-hour run. */
static guint
exec_timeout_of(JsonObject *fields)
{
	guint seconds = timeout_of(fields);

	if (seconds < 1 || seconds > CLAWT_CONDITION_TIMEOUT_MAX)
		return CLAWT_CONDITION_TIMEOUT_DEFAULT;

	return seconds;
}

static gboolean
check_regex_field(JsonObject *fields, const gchar *key, const gchar *path,
                  GError **error)
{
	const gchar *text;
	g_autoptr(GRegex) regex = NULL;
	g_autoptr(GError) local = NULL;

	text = opt_string(fields, key, path, error);

	if (text == NULL)
		return error == NULL || *error == NULL;

	regex = g_regex_new(text, 0, 0, &local);

	if (regex == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "%s.%s: bad regex: %s", path, key,
		            local != NULL ? local->message : "it did not compile");
		return FALSE;
	}

	return TRUE;
}

static const gchar *file_count_op_canon(const gchar *op);

static gboolean
op_is_known(const gchar *op)
{
	return file_count_op_canon(op) != NULL;
}

/*
 * The same path the walker reads: names, dots and [index].  An index
 * is a non-negative integer.  This is not jq: `length` of an array is
 * the one computed name, and there is no slice and no filter.  A path
 * the walker would reject as syntax is refused here, when the tree is
 * saved.
 */
static gboolean
probe_path_syntax_ok(const gchar *text)
{
	const gchar *cursor;

	if (text == NULL || *text == '\0')
		return FALSE;

	cursor = text;

	while (*cursor != '\0') {
		if (*cursor == '.') {
			cursor++;
			continue;
		}

		if (*cursor == '[') {
			gchar *end = NULL;
			gint64 index;

			cursor++;
			errno = 0;
			index = g_ascii_strtoll(cursor, &end, 10);

			if (end == cursor || *end != ']' || index < 0 ||
			    errno == ERANGE)
				return FALSE;

			cursor = end + 1;
			continue;
		}

		while (*cursor != '\0' && *cursor != '.' && *cursor != '[')
			cursor++;
	}

	return TRUE;
}

/*
 * `path op value` as one string, or a mapping with those three keys.
 * The value of the string form is the remainder after the op, so it may
 * contain spaces.  This is a dotted path and an index, not jq.
 */
static gboolean
check_probe(JsonObject *fields, const gchar *key, const gchar *path,
            GError **error)
{
	JsonNode *node;
	JsonObject *probe;
	const gchar *text;
	g_auto(GStrv) tokens = NULL;

	if (!json_object_has_member(fields, key))
		return TRUE;

	node = json_object_get_member(fields, key);

	if (is_string_node(node)) {
		text = json_node_get_string(node);
		tokens = g_strsplit(text != NULL ? text : "", " ", 3);

		if (tokens[0] == NULL || tokens[0][0] == '\0' || tokens[1] == NULL ||
		    !op_is_known(tokens[1]) || tokens[2] == NULL) {
			fail_field(error, path, key,
			           "must be \"path op value\" (op is eq, ne, gt, gte, "
			           "lt, lte, contains, or ==, !=, >, >=, <, <=)");
			return FALSE;
		}

		if (!probe_path_syntax_ok(tokens[0])) {
			fail_field(error, path, key,
			           "path must be a dotted path and [index], not jq");
			return FALSE;
		}

		return TRUE;
	}

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node)) {
		fail_field(error, path, key, "must be a mapping or \"path op value\"");
		return FALSE;
	}

	probe = json_node_get_object(node);

	{
		const gchar *probe_path;
		const gchar *probe_op;

		probe_path = opt_string(probe, "path", path, error);
		probe_op = opt_string(probe, "op", path, error);

		if (probe_path == NULL || probe_op == NULL) {
			if (error != NULL && *error != NULL)
				return FALSE;

			fail_field(error, path, key, "needs path and op");
			return FALSE;
		}

		if (!probe_path_syntax_ok(probe_path)) {
			fail_field(error, path, key,
			           "path must be a dotted path and [index], not jq");
			return FALSE;
		}

		if (!op_is_known(probe_op)) {
			fail_field(error, path, key,
			           "op must be eq, ne, gt, gte, lt, lte, contains, "
			           "or ==, !=, >, >=, <, <=");
			return FALSE;
		}
	}

	if (!json_object_has_member(probe, "value")) {
		fail_field(error, path, key, "needs value");
		return FALSE;
	}

	return TRUE;
}

/* ── Comparing a JSON value ──────────────────────────────────────── */

static gboolean
as_number(JsonNode *node, gdouble *out)
{
	const gchar *text;
	gchar *end = NULL;
	gdouble value;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return FALSE;

	if (json_node_get_value_type(node) == G_TYPE_INT64) {
		*out = (gdouble)json_node_get_int(node);
		return TRUE;
	}

	if (json_node_get_value_type(node) == G_TYPE_DOUBLE) {
		*out = json_node_get_double(node);
		return TRUE;
	}

	if (json_node_get_value_type(node) != G_TYPE_STRING)
		return FALSE;

	text = json_node_get_string(node);
	value = g_ascii_strtod(text, &end);

	if (end == text || *end != '\0')
		return FALSE;

	*out = value;

	return TRUE;
}

/*
 * @left is what was found and @right what it is compared with.  A test
 * written as "path op value" can only spell a boolean as a word, so a
 * boolean equals its own spelling, as a number equals the text of one.
 */
static gboolean
nodes_equal(JsonNode *left, JsonNode *right)
{
	gdouble a;
	gdouble b;

	if (left == NULL || right == NULL)
		return FALSE;

	if (as_number(left, &a) && as_number(right, &b))
		return a == b;

	if (JSON_NODE_HOLDS_VALUE(left) && JSON_NODE_HOLDS_VALUE(right) &&
	    json_node_get_value_type(left) == G_TYPE_BOOLEAN &&
	    json_node_get_value_type(right) == G_TYPE_BOOLEAN)
		return json_node_get_boolean(left) == json_node_get_boolean(right);

	if (JSON_NODE_HOLDS_VALUE(left) && JSON_NODE_HOLDS_VALUE(right) &&
	    json_node_get_value_type(left) == G_TYPE_BOOLEAN &&
	    json_node_get_value_type(right) == G_TYPE_STRING)
		return g_strcmp0(json_node_get_string(right),
		                 json_node_get_boolean(left) ? "true" : "false") == 0;

	if (JSON_NODE_HOLDS_VALUE(left) && JSON_NODE_HOLDS_VALUE(right) &&
	    json_node_get_value_type(left) == G_TYPE_STRING &&
	    json_node_get_value_type(right) == G_TYPE_STRING)
		return g_strcmp0(json_node_get_string(left),
		                 json_node_get_string(right)) == 0;

	return FALSE;
}

static gchar *
node_text(JsonNode *node)
{
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return g_strdup("");

	if (json_node_get_value_type(node) == G_TYPE_STRING)
		return g_strdup(json_node_get_string(node));

	if (json_node_get_value_type(node) == G_TYPE_INT64)
		return g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));

	if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
		return clawt_number_to_text(json_node_get_double(node));

	if (json_node_get_value_type(node) == G_TYPE_BOOLEAN)
		return g_strdup(json_node_get_boolean(node) ? "true" : "false");

	return g_strdup("");
}

static gboolean
compare_nodes(JsonNode *actual, const gchar *op, JsonNode *expect)
{
	gdouble left;
	gdouble right;
	g_autofree gchar *haystack = NULL;
	g_autofree gchar *needle = NULL;

	/*
	 * Both spellings, here rather than at each caller.  Validation takes
	 * `>=` from every leaf, and only the file and probe leaves turned it
	 * into `gte` before asking: a task or VENTURE leaf written with a
	 * symbol saved, ran, and was never true.
	 */
	op = file_count_op_canon(op);

	if (op == NULL)
		return FALSE;

	if (g_strcmp0(op, "eq") == 0)
		return nodes_equal(actual, expect);

	if (g_strcmp0(op, "ne") == 0)
		return !nodes_equal(actual, expect);

	if (g_strcmp0(op, "contains") == 0) {
		if (actual != NULL && JSON_NODE_HOLDS_ARRAY(actual)) {
			JsonArray *array = json_node_get_array(actual);
			guint i;

			for (i = 0; i < json_array_get_length(array); i++) {
				if (nodes_equal(json_array_get_element(array, i), expect))
					return TRUE;
			}

			return FALSE;
		}

		haystack = node_text(actual);
		needle = node_text(expect);

		return needle[0] != '\0' && strstr(haystack, needle) != NULL;
	}

	if (!as_number(actual, &left) || !as_number(expect, &right))
		return FALSE;

	if (g_strcmp0(op, "gt") == 0)
		return left > right;

	if (g_strcmp0(op, "gte") == 0)
		return left >= right;

	if (g_strcmp0(op, "lt") == 0)
		return left < right;

	if (g_strcmp0(op, "lte") == 0)
		return left <= right;

	return FALSE;
}

typedef enum {
	WALK_OK = 0,
	WALK_MISS,
	WALK_TYPE,
	WALK_SYNTAX
} WalkStatus;

/*
 * One step of a dotted path and [index].  A name that is not there, or
 * an index past the end, is a miss.  A step that needs an object or an
 * array and finds the other shape is the wrong type.  A bracket that
 * is not an index is bad syntax; validation refuses that before a check.
 *
 * `length` on an array is how many elements it has, since "is the list
 * empty" is what most of these ask.  On an object it is a member like
 * any other.  The count is no node of the document, so it is written to
 * @count, which the caller owns; a step after it is the wrong type, as
 * a step into any number is.
 */
static JsonNode *
walk_json_path(JsonNode *current, const gchar *path, JsonNode *count,
               WalkStatus *status)
{
	const gchar *cursor = path;

	*status = WALK_OK;

	if (path == NULL || *path == '\0')
		return current;

	while (*cursor != '\0' && *status == WALK_OK) {
		if (*cursor == '.') {
			cursor++;
			continue;
		}

		if (*cursor == '[') {
			gchar *end = NULL;
			gint64 index;
			JsonArray *array;

			cursor++;
			index = g_ascii_strtoll(cursor, &end, 10);

			if (end == cursor || *end != ']') {
				*status = WALK_SYNTAX;
				return NULL;
			}

			cursor = end + 1;

			if (current == NULL || !JSON_NODE_HOLDS_ARRAY(current)) {
				*status = WALK_TYPE;
				return NULL;
			}

			array = json_node_get_array(current);

			if (index < 0 ||
			    (guint)index >= json_array_get_length(array)) {
				*status = WALK_MISS;
				return NULL;
			}

			current = json_array_get_element(array, (guint)index);
			continue;
		}

		{
			const gchar *start = cursor;
			g_autofree gchar *key = NULL;
			JsonObject *object;

			while (*cursor != '\0' && *cursor != '.' && *cursor != '[')
				cursor++;

			key = g_strndup(start, (gsize)(cursor - start));

			if (current != NULL && JSON_NODE_HOLDS_ARRAY(current) &&
			    g_strcmp0(key, "length") == 0) {
				json_node_set_int(count, (gint64)json_array_get_length(
					json_node_get_array(current)));
				current = count;
				continue;
			}

			if (current == NULL || !JSON_NODE_HOLDS_OBJECT(current)) {
				*status = WALK_TYPE;
				return NULL;
			}

			object = json_node_get_object(current);

			if (!json_object_has_member(object, key)) {
				*status = WALK_MISS;
				return NULL;
			}

			current = json_object_get_member(object, key);
		}
	}

	return current;
}

/*
 * The one path/op comparison, against an already-parsed document.
 * stdout_json, a URL's json, and a file's json_path and yaml_path all
 * come through here.  A path that is not there, or a comparison that
 * fails, is FALSE.  A document that is not an object or an array, a
 * step through the wrong type, or a bracket that is not an index, is
 * an error: the check could not be read.  The caller parsed the text.
 */
static gboolean
probe_holds(JsonNode *root, JsonObject *fields, const gchar *key,
            gboolean *out_error, gchar **out_why)
{
	JsonNode *spec = json_object_get_member(fields, key);
	g_autoptr(JsonNode) expect = NULL;
	g_autoptr(JsonNode) count = json_node_new(JSON_NODE_VALUE);
	g_autofree gchar *path = NULL;
	g_autofree gchar *op = NULL;
	const gchar *canon;
	JsonNode *actual;
	WalkStatus walked = WALK_OK;

	*out_error = FALSE;

	if (spec == NULL)
		return TRUE;

	if (is_string_node(spec)) {
		g_auto(GStrv) tokens = g_strsplit(json_node_get_string(spec), " ", 3);

		path = g_strdup(tokens[0]);
		op = g_strdup(tokens[1]);
		expect = json_node_new(JSON_NODE_VALUE);
		json_node_set_string(expect, tokens[2] != NULL ? tokens[2] : "");
	} else if (JSON_NODE_HOLDS_OBJECT(spec)) {
		JsonObject *probe = json_node_get_object(spec);

		path = g_strdup(json_object_get_string_member(probe, "path"));
		op = g_strdup(json_object_get_string_member(probe, "op"));
		expect = json_node_copy(json_object_get_member(probe, "value"));
	} else {
		*out_error = TRUE;
		*out_why = g_strdup("the JSON probe is not a mapping");
		return FALSE;
	}

	/*
	 * A scalar document is not a path.  The parentheses are the check:
	 * && binds tighter than ||, and a bare `!object && !array` would
	 * accept a NULL root that is not an array.  A value that is JSON
	 * but not a container is the wrong type for a path, the same as a
	 * later step through a string or a number.
	 */
	if (root == NULL ||
	    (!JSON_NODE_HOLDS_OBJECT(root) && !JSON_NODE_HOLDS_ARRAY(root))) {
		*out_error = TRUE;

		if (root != NULL && path != NULL && *path != '\0')
			*out_why = g_strdup("the path steps through the wrong type");
		else
			*out_why = g_strdup("stdout is not JSON");

		return FALSE;
	}

	actual = walk_json_path(root, path, count, &walked);

	if (walked == WALK_MISS)
		return FALSE;

	if (walked == WALK_TYPE) {
		*out_error = TRUE;
		*out_why = g_strdup("the path steps through the wrong type");
		return FALSE;
	}

	if (walked != WALK_OK || actual == NULL) {
		*out_error = TRUE;
		*out_why = g_strdup("the path is not a dotted path and [index]");
		return FALSE;
	}

	canon = file_count_op_canon(op);

	if (canon == NULL) {
		*out_error = TRUE;
		*out_why = g_strdup("the probe op is not known");
		return FALSE;
	}

	return compare_nodes(actual, canon, expect);
}

static gchar *
cap_text(const gchar *text, gsize cap)
{
	gchar *copy;
	gsize len;
	gsize cut;

	if (text == NULL)
		return g_strdup("");

	copy = g_strdup(text);
	g_strstrip(copy);
	len = strlen(copy);

	if (len <= cap)
		return copy;

	cut = cap;

	while (cut > 0 && (guchar)copy[cut] >= 0x80 &&
	       (guchar)copy[cut] < 0xc0)
		cut--;

	copy[cut] = '\0';

	return copy;
}

/* ── What a leaf writes ──────────────────────────────────────────── */

static void
leaf_set(JsonObject *out, ClawtConditionResult result, const gchar *why,
         JsonObject *value)
{
	json_object_set_string_member(out, "result",
	                              clawt_condition_result_nick(result));

	if (why != NULL && *why != '\0')
		json_object_set_string_member(out, "error", why);

	if (value != NULL)
		json_object_set_object_member(out, "value", value);
}

static ClawtConditionResult
leaf_raw(JsonObject *out)
{
	ClawtConditionResult result = CLAWT_CONDITION_ERROR;

	if (!clawt_condition_result_from_nick(
		    json_object_get_string_member(out, "result"), &result))
		return CLAWT_CONDITION_ERROR;

	return result;
}

static JsonObject *
ask(ClawtConditionContext *ctx, const gchar *kind, JsonObject *fields,
    GError **error)
{
	if (ctx->query == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "not available");
		return NULL;
	}

	return ctx->query(ctx, kind, fields, ctx->query_data, error);
}

static gboolean
run_argv(ClawtConditionContext *ctx, const gchar *const *argv, guint timeout,
         gboolean already_wrapped, gint *out_exit, gchar **out_stdout,
         GError **error)
{
	if (ctx->command == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "not available");
		return FALSE;
	}

	return ctx->command(ctx->agent_id, argv, timeout, already_wrapped,
	                    ctx->cancellable, out_exit, out_stdout,
	                    ctx->command_data, error);
}

static gboolean
same_agent(JsonObject *fields, ClawtConditionContext *ctx)
{
	const gchar *named;

	if (!json_object_has_member(fields, "agent"))
		return TRUE;

	named = json_object_get_string_member(fields, "agent");

	return named == NULL || *named == '\0' ||
	       g_strcmp0(named, ctx->agent_id) == 0;
}

/* ── command and script_file ─────────────────────────────────────── */

static const gchar *const COMMAND_FIELDS[] = {
	"kind", "for", "command", "timeout", "expect_exit", "stdout_matches",
	"stdout_json", NULL
};

static const gchar *const SCRIPT_FIELDS[] = {
	"kind", "for", "path", "args", "timeout", "expect_exit",
	"stdout_matches", "stdout_json", NULL
};

static gboolean
valid_command(JsonObject *fields, const gchar *path, GError **error)
{
	const gchar *command;
	g_autofree gchar *refusal = NULL;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) local = NULL;
	gboolean exit_set = FALSE;
	gint64 exit_wanted = 0;

	if (!known_fields(fields, path, COMMAND_FIELDS, error))
		return FALSE;

	command = need_string(fields, "command", path, error);

	if (command == NULL)
		return FALSE;

	refusal = clawt_command_shell_syntax_refusal(command);

	if (refusal != NULL) {
		fail_field(error, path, "command", refusal);
		return FALSE;
	}

	if (!g_shell_parse_argv(command, NULL, &argv, &local)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "%s.command: %s", path,
		            local != NULL ? local->message : "it could not be parsed");
		return FALSE;
	}

	if (!check_exec_timeout(fields, path, error) ||
	    !opt_int(fields, "expect_exit", path, &exit_set, &exit_wanted,
	             error) ||
	    !check_regex_field(fields, "stdout_matches", path, error) ||
	    !check_probe(fields, "stdout_json", path, error))
		return FALSE;

	(void)exit_wanted;

	return TRUE;
}

static gboolean
valid_script(JsonObject *fields, const gchar *path, GError **error)
{
	const gchar *script;
	g_autofree gchar *refusal = NULL;
	JsonNode *args;
	gboolean exit_set = FALSE;
	gint64 exit_wanted = 0;

	if (!known_fields(fields, path, SCRIPT_FIELDS, error))
		return FALSE;

	script = need_string(fields, "path", path, error);

	if (script == NULL)
		return FALSE;

	refusal = clawt_wait_path_refusal(script);

	if (refusal != NULL) {
		fail_field(error, path, "path", refusal);
		return FALSE;
	}

	if (json_object_has_member(fields, "args")) {
		guint i;

		args = json_object_get_member(fields, "args");

		if (args == NULL || !JSON_NODE_HOLDS_ARRAY(args)) {
			fail_field(error, path, "args", "must be a list of strings");
			return FALSE;
		}

		for (i = 0; i < json_array_get_length(json_node_get_array(args));
		     i++) {
			JsonNode *element = json_array_get_element(
				json_node_get_array(args), i);

			if (!is_string_node(element)) {
				fail_field(error, path, "args", "must be a list of strings");
				return FALSE;
			}
		}
	}

	return check_exec_timeout(fields, path, error) &&
	       opt_int(fields, "expect_exit", path, &exit_set, &exit_wanted,
	               error) &&
	       check_regex_field(fields, "stdout_matches", path, error) &&
	       check_probe(fields, "stdout_json", path, error);
}

/*
 * One pattern against one string.  Command stdout_matches and a file
 * leaf's matches / lines_matching both come through here.
 *
 * TRUE is a hit.  FALSE is a clean miss.  ERROR means the check could
 * not be evaluated, and *out_why names why.  A pattern that does not
 * compile is ERROR and names the pattern: validation already refuses
 * that at save, and this is the backstop when a tree skipped it.
 * g_regex_match() drops the GError, so PCRE2's match limit looks like
 * a miss.  g_regex_match_full() keeps it, and that is ERROR too.
 * not:{} does not invert ERROR.
 *
 * text == NULL compiles and does not match.  A file with no lines
 * still has to compile.  *inout_regex, when not NULL, keeps the
 * compiled pattern for the next line; the caller owns it.  Pass NULL
 * when the pattern is used once.
 */
static ClawtConditionResult
regex_eval(const gchar *pattern, const gchar *text, GRegex **inout_regex,
           gchar **out_why)
{
	g_autoptr(GRegex) owned = NULL;
	g_autoptr(GError) local = NULL;
	GRegex *regex;

	*out_why = NULL;

	if (inout_regex != NULL && *inout_regex != NULL)
		regex = *inout_regex;
	else {
		owned = g_regex_new(pattern, 0, 0, &local);

		if (owned == NULL) {
			*out_why = g_strdup_printf(
				"bad regex: %s: %s",
				pattern != NULL ? pattern : "",
				local != NULL ? local->message
				              : "it did not compile");
			return CLAWT_CONDITION_ERROR;
		}

		regex = owned;
	}

	if (inout_regex != NULL && *inout_regex == NULL)
		*inout_regex = g_steal_pointer(&owned);

	if (text == NULL)
		return CLAWT_CONDITION_TRUE;

	if (!g_regex_match_full(regex, text, -1, 0, 0, NULL, &local)) {
		if (local != NULL) {
			*out_why = g_strdup_printf(
				"regex match aborted: %s (pattern: %s)",
				local->message,
				pattern != NULL ? pattern : "");
			return CLAWT_CONDITION_ERROR;
		}

		return CLAWT_CONDITION_FALSE;
	}

	return CLAWT_CONDITION_TRUE;
}

static void
judge_output(JsonObject *fields, gint exit_status, const gchar *stdout_text,
             JsonObject *out_leaf)
{
	g_autoptr(JsonObject) value = json_object_new();
	g_autofree gchar *capped = cap_text(stdout_text, CLAWT_CONDITION_STDOUT_CAP);
	gboolean exit_set = FALSE;
	gint64 expect = 0;
	const gchar *pattern;
	gboolean probe_error = FALSE;
	g_autofree gchar *why = NULL;

	json_object_set_int_member(value, "exit", exit_status);
	json_object_set_string_member(value, "stdout", capped);

	opt_int(fields, "expect_exit", "when", &exit_set, &expect, NULL);

	/*
	 * No expect_* and a non-zero exit is ERROR: the command did not
	 * succeed, and nobody said that failure was the condition.  An
	 * expect that misses is FALSE: the condition was "this status" and
	 * it was a different one.
	 */
	if (!exit_set && exit_status != 0) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         "the command exited non-zero and no expect_exit was set",
		         g_steal_pointer(&value));
		return;
	}

	if (exit_set && exit_status != (gint)expect) {
		leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
		         g_steal_pointer(&value));
		return;
	}

	pattern = NULL;

	if (json_object_has_member(fields, "stdout_matches"))
		pattern = json_object_get_string_member(fields, "stdout_matches");

	if (pattern != NULL && *pattern != '\0') {
		ClawtConditionResult matched;

		/*
		 * A miss is FALSE.  A pattern that does not compile, or a
		 * match PCRE2 aborts, is ERROR.  FALSE here used to wake a
		 * not:{} for the wrong reason.
		 */
		matched = regex_eval(pattern, capped, NULL, &why);

		if (matched == CLAWT_CONDITION_ERROR) {
			leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why,
			         g_steal_pointer(&value));
			return;
		}

		if (matched == CLAWT_CONDITION_FALSE) {
			leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
			         g_steal_pointer(&value));
			return;
		}
	}

	if (json_object_has_member(fields, "stdout_json")) {
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autoptr(GError) local = NULL;
		gboolean holds;

		if (!json_parser_load_from_data(parser, capped, -1, &local)) {
			leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
			         local != NULL ? local->message : "stdout is not JSON",
			         g_steal_pointer(&value));
			return;
		}

		holds = probe_holds(json_parser_get_root(parser), fields,
		                    "stdout_json", &probe_error, &why);

		if (probe_error) {
			leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why,
			         g_steal_pointer(&value));
			return;
		}

		if (!holds) {
			leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
			         g_steal_pointer(&value));
			return;
		}
	}

	leaf_set(out_leaf, CLAWT_CONDITION_TRUE, NULL, g_steal_pointer(&value));
}

gboolean
clawt_condition_leaf_valid_negated(const gchar *kind, JsonObject *fields,
                                   const gchar *path, GError **error)
{
	const gchar *pattern = NULL;

	if (g_strcmp0(kind, "command") != 0 &&
	    g_strcmp0(kind, "script_file") != 0)
		return TRUE;

	if (json_object_has_member(fields, "stdout_matches"))
		pattern = json_object_get_string_member(fields, "stdout_matches");

	if (json_object_has_member(fields, "expect_exit") ||
	    (pattern != NULL && *pattern != '\0') ||
	    json_object_has_member(fields, "stdout_json"))
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
	            "%s: a %s with no expect_exit is never false: it is true "
	            "on exit 0 and ERROR on any other exit, so under not it "
	            "can only read false or ERROR.  To mean \"it fails\", "
	            "set the exit it fails with, for example expect_exit: 1 "
	            "for a grep that finds nothing",
	            path, kind);
	return FALSE;
}

static void
eval_command(ClawtConditionContext *ctx, JsonObject *fields,
             const gchar *path, JsonObject *prior, JsonObject *out_leaf,
             JsonObject *out_prior)
{
	const gchar *command = NULL;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *stdout_text = NULL;
	gint exit_status = 0;

	(void)prior;
	(void)out_prior;

	/*
	 * walk_tree() has validated the fields, so this is a second look:
	 * it keeps a NULL out of g_shell_parse_argv() if a caller ever
	 * reaches the evaluator another way.
	 */
	if (json_object_has_member(fields, "command") &&
	    is_string_node(json_object_get_member(fields, "command")))
		command = json_object_get_string_member(fields, "command");

	if (command == NULL) {
		g_autofree gchar *why = g_strdup_printf("%s.command: must be a string",
		                                        path);

		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why, NULL);
		return;
	}

	if (!g_shell_parse_argv(command, NULL, &argv, &error) ||
	    !run_argv(ctx, (const gchar *const *)argv, exec_timeout_of(fields),
	              FALSE, &exit_status, &stdout_text, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the command did not run",
		         NULL);
		return;
	}

	judge_output(fields, exit_status, stdout_text, out_leaf);
}

static void
eval_script(ClawtConditionContext *ctx, JsonObject *fields,
            const gchar *path, JsonObject *prior, JsonObject *out_leaf,
            JsonObject *out_prior)
{
	const gchar *script = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *stdout_text = NULL;
	gint exit_status = 0;
	guint i;

	(void)prior;
	(void)out_prior;

	/* A second look after walk_tree()'s validation, as in eval_command(). */
	if (json_object_has_member(fields, "path") &&
	    is_string_node(json_object_get_member(fields, "path")))
		script = json_object_get_string_member(fields, "path");

	if (script == NULL) {
		g_autofree gchar *why = g_strdup_printf("%s.path: must be a string",
		                                        path);

		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why, NULL);
		return;
	}

	g_ptr_array_add(argv, (gpointer)script);

	if (json_object_has_member(fields, "args")) {
		JsonNode *list = json_object_get_member(fields, "args");
		JsonArray *args = (list != NULL && JSON_NODE_HOLDS_ARRAY(list))
		                  ? json_node_get_array(list) : NULL;

		for (i = 0; args != NULL && i < json_array_get_length(args); i++) {
			JsonNode *element = json_array_get_element(args, i);

			if (!is_string_node(element)) {
				g_autofree gchar *why = g_strdup_printf(
					"%s.args[%u]: must be a string", path, i);

				leaf_set(out_leaf, CLAWT_CONDITION_ERROR, why, NULL);
				return;
			}

			g_ptr_array_add(argv, (gpointer)json_node_get_string(element));
		}
	}

	g_ptr_array_add(argv, NULL);

	if (!run_argv(ctx, (const gchar *const *)argv->pdata,
	              exec_timeout_of(fields),
	              FALSE, &exit_status, &stdout_text, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the script did not run",
		         NULL);
		return;
	}

	judge_output(fields, exit_status, stdout_text, out_leaf);
}

/* ── url ─────────────────────────────────────────────────────────── */

static const gchar *const URL_FIELDS[] = {
	"kind", "for", "url", "status", "contains", "json", "timeout", NULL
};

static gboolean
valid_url(JsonObject *fields, const gchar *path, GError **error)
{
	gboolean status_set = FALSE;
	gint64 status = 0;

	if (!known_fields(fields, path, URL_FIELDS, error))
		return FALSE;

	if (need_string(fields, "url", path, error) == NULL)
		return FALSE;

	if (!opt_int(fields, "status", path, &status_set, &status, error))
		return FALSE;

	if (status_set && (status < 100 || status > 599)) {
		fail_field(error, path, "status", "is not an HTTP status");
		return FALSE;
	}

	if (opt_string(fields, "contains", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	return check_timeout(fields, path, error) &&
	       check_probe(fields, "json", path, error);
}

static void
eval_url(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
         JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	gboolean status_set = FALSE;
	gint64 wanted = 0;
	gint64 status = 0;
	const gchar *body = "";
	const gchar *contains;
	gboolean probe_error = FALSE;
	g_autofree gchar *why = NULL;
	gboolean holds;

	(void)path;
	(void)prior;
	(void)out_prior;

	fact = ask(ctx, "url", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the URL was not fetched",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "status"))
		status = json_object_get_int_member(fact, "status");

	if (json_object_has_member(fact, "body") &&
	    is_string_node(json_object_get_member(fact, "body")))
		body = json_object_get_string_member(fact, "body");

	json_object_set_int_member(value, "status", status);
	{
		/* set_string_member copies, so the capped text is ours to free */
		g_autofree gchar *capped_body = cap_text(body,
		                                         CLAWT_CONDITION_STDOUT_CAP);

		json_object_set_string_member(value, "body", capped_body);
	}

	/*
	 * The daemon already stopped at the cap.  truncated stays on the
	 * value so a caller can see the prefix is not the whole body.
	 * It does not change the result: contains and json use the prefix.
	 */
	if (json_object_has_member(fact, "truncated"))
		json_object_set_boolean_member(
			value, "truncated",
			json_object_get_boolean_member(fact, "truncated"));

	opt_int(fields, "status", "when", &status_set, &wanted, NULL);

	if (status_set) {
		if (status != wanted) {
			leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
			         g_steal_pointer(&value));
			return;
		}
	} else if (status < 200 || status >= 300) {
		leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
		         g_steal_pointer(&value));
		return;
	}

	contains = NULL;

	if (json_object_has_member(fields, "contains"))
		contains = json_object_get_string_member(fields, "contains");

	if (contains != NULL && *contains != '\0') {
		g_autofree gchar *haystack = g_utf8_casefold(body, -1);
		g_autofree gchar *needle = g_utf8_casefold(contains, -1);

		if (strstr(haystack, needle) == NULL) {
			leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
			         g_steal_pointer(&value));
			return;
		}
	}

	if (json_object_has_member(fields, "json")) {
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *capped = cap_text(body, CLAWT_CONDITION_STDOUT_CAP);

		if (!json_parser_load_from_data(parser, capped, -1, &error)) {
			leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
			         error != NULL ? error->message : "the body is not JSON",
			         g_steal_pointer(&value));
			return;
		}

		holds = probe_holds(json_parser_get_root(parser), fields, "json",
		                    &probe_error, &why);

		if (probe_error || !holds) {
			leaf_set(out_leaf,
			         probe_error ? CLAWT_CONDITION_ERROR
			                     : CLAWT_CONDITION_FALSE,
			         why, g_steal_pointer(&value));
			return;
		}
	}

	leaf_set(out_leaf, CLAWT_CONDITION_TRUE, NULL, g_steal_pointer(&value));
}

/* ── file ────────────────────────────────────────────────────────── */

/*
 * GRegex does not expose PCRE2's match or depth limit.  G_REGEX_MATCH_*
 * is anchor, newline and partial matching, not a time bound, and there
 * is no compile flag for pcre2_set_match_limit().  Each line is matched
 * on its own, a line over FILE_MATCH_LINE_MAX bytes is an error (the
 * match is not attempted on a prefix), and a file of more than
 * FILE_MATCH_LINES_MAX lines is an error.  PCRE2's own match limit
 * still fires.  regex_eval() is g_regex_match_full(), shared with a
 * command leaf's stdout_matches, and a limit is ERROR.
 * Every FILE_MATCH_CHECK_EVERY lines the leaf's cancellable and its
 * deadline (the leaf timeout, default 30s, on the monotonic clock)
 * are checked, and past either is ERROR.  The pattern cannot span a
 * line.  contains is a plain search and is not under this bound.
 */
#define FILE_MATCH_LINE_MAX    (2048)
#define FILE_MATCH_LINES_MAX   (100000)
#define FILE_MATCH_CHECK_EVERY (256)

static void fail_at_file(GError **error, const gchar *path);

static const gchar *const FILE_FIELDS[] = {
	"kind", "for", "path", "glob", "exists", "changed", "mtime_within",
	"count", "count_op", "contains", "ignore_case", "matches",
	"lines_matching", "table", "json_path", "yaml_path", NULL
};

/*
 * Word ops are the ones every leaf already uses.  The symbols are the
 * same comparisons, accepted here because a file count is written that
 * way in the config as often as it is written `gte`.
 */
static const gchar *
file_count_op_canon(const gchar *op)
{
	if (g_strcmp0(op, "eq") == 0 || g_strcmp0(op, "==") == 0)
		return "eq";

	if (g_strcmp0(op, "ne") == 0 || g_strcmp0(op, "!=") == 0)
		return "ne";

	if (g_strcmp0(op, "gt") == 0 || g_strcmp0(op, ">") == 0)
		return "gt";

	if (g_strcmp0(op, "gte") == 0 || g_strcmp0(op, ">=") == 0)
		return "gte";

	if (g_strcmp0(op, "lt") == 0 || g_strcmp0(op, "<") == 0)
		return "lt";

	if (g_strcmp0(op, "lte") == 0 || g_strcmp0(op, "<=") == 0)
		return "lte";

	if (g_strcmp0(op, "contains") == 0)
		return "contains";

	return NULL;
}

static gboolean
file_has_content_field(JsonObject *fields)
{
	return json_object_has_member(fields, "contains") ||
	       json_object_has_member(fields, "matches") ||
	       json_object_has_member(fields, "lines_matching") ||
	       json_object_has_member(fields, "table") ||
	       json_object_has_member(fields, "json_path") ||
	       json_object_has_member(fields, "yaml_path");
}

/* count means lines or rows, not how many files the glob named. */
static gboolean
file_counts_content(JsonObject *fields)
{
	return json_object_has_member(fields, "lines_matching") ||
	       json_object_has_member(fields, "table");
}

static gboolean
file_count_holds(JsonObject *fields, gint64 actual)
{
	const gchar *op = "gte";
	const gchar *canon = "gte";
	gboolean set = FALSE;
	gint64 want = 1;
	g_autoptr(JsonNode) left = json_node_new(JSON_NODE_VALUE);
	g_autoptr(JsonNode) right = json_node_new(JSON_NODE_VALUE);

	opt_int(fields, "count", "when", &set, &want, NULL);

	if (!set)
		want = 1;

	if (json_object_has_member(fields, "count_op"))
		op = json_object_get_string_member(fields, "count_op");

	canon = file_count_op_canon(op);

	if (canon == NULL)
		return FALSE;

	json_node_set_int(left, actual);
	json_node_set_int(right, want);

	return compare_nodes(left, canon, right);
}

/* A cell of an org or markdown separator: dashes, with optional : and +. */
static gboolean
cell_is_rule(const gchar *cell)
{
	const gchar *cursor;
	gboolean dash = FALSE;

	if (cell == NULL || *cell == '\0')
		return TRUE;

	for (cursor = cell; *cursor != '\0'; cursor++) {
		if (*cursor == '-')
			dash = TRUE;
		else if (*cursor != ':' && *cursor != '+' && *cursor != ' ')
			return FALSE;
	}

	return dash;
}

static gboolean
line_is_separator(const gchar *line)
{
	g_auto(GStrv) cells = NULL;
	guint i;
	gboolean dash = FALSE;

	cells = g_strsplit(line != NULL ? line : "", "|", -1);

	for (i = 0; cells[i] != NULL; i++) {
		g_strstrip(cells[i]);

		if (cells[i][0] == '\0')
			continue;

		if (!cell_is_rule(cells[i]))
			return FALSE;

		dash = TRUE;
	}

	return dash;
}

/*
 * Data rows of the first table.
 *
 * org and markdown: the first run of lines that start with `|`.  A
 * separator is a row whose cells are only dashes, colons, pluses and
 * spaces, and that has at least one dash (`|---+---|`, `| --- |`).
 * When the table has a separator, the first row that is not one is the
 * header and is excluded, and every separator is excluded.  A header
 * and a separator, and nothing else, is 0 rows.  When the table has
 * no separator there is no header to exclude: every row is data,
 * including a file that is only a header line.
 *
 * csv: the whole file.  The first non-empty line is the header.
 * Commas inside quotes are not special.  An empty file, or a header
 * and nothing under it, is 0 rows.
 *
 * The returned lines are the row text, owned by the array.
 */
static GPtrArray *
file_table_data_rows(const gchar *text, const gchar *kind)
{
	GPtrArray *rows = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) lines = NULL;
	guint i;
	guint start = 0;
	guint end = 0;
	gboolean found = FALSE;
	gboolean any_rule = FALSE;
	gboolean header_skipped = FALSE;
	gboolean csv_header = TRUE;

	lines = g_strsplit(text != NULL ? text : "", "\n", -1);

	if (g_strcmp0(kind, "csv") == 0) {
		for (i = 0; lines[i] != NULL; i++) {
			g_strstrip(lines[i]);

			if (lines[i][0] == '\0')
				continue;

			if (csv_header) {
				csv_header = FALSE;
				continue;
			}

			g_ptr_array_add(rows, g_strdup(lines[i]));
		}

		return rows;
	}

	for (i = 0; lines[i] != NULL; i++) {
		g_strstrip(lines[i]);

		if (!found) {
			if (lines[i][0] == '|') {
				found = TRUE;
				start = i;
			}

			continue;
		}

		if (lines[i][0] != '|')
			break;
	}

	end = i;

	if (!found)
		return rows;

	for (i = start; i < end; i++) {
		if (line_is_separator(lines[i]))
			any_rule = TRUE;
	}

	for (i = start; i < end; i++) {
		if (line_is_separator(lines[i]))
			continue;

		if (any_rule && !header_skipped) {
			header_skipped = TRUE;
			continue;
		}

		g_ptr_array_add(rows, g_strdup(lines[i]));
	}

	return rows;
}

static gchar *
join_capped(GPtrArray *rows)
{
	GString *joined = g_string_new("");
	gchar *capped;
	guint i;

	for (i = 0; i < rows->len; i++) {
		if (joined->len >= CLAWT_CONDITION_STDOUT_CAP)
			break;

		if (joined->len > 0)
			g_string_append_c(joined, '\n');

		g_string_append(joined, g_ptr_array_index(rows, i));
	}

	capped = cap_text(joined->str, CLAWT_CONDITION_STDOUT_CAP);
	g_string_free(joined, TRUE);

	return capped;
}

static gboolean
line_has_text(const gchar *line, const gchar *needle, gboolean fold)
{
	g_autofree gchar *hay = NULL;
	g_autofree gchar *pin = NULL;

	if (!fold)
		return needle != NULL && strstr(line, needle) != NULL;

	hay = g_utf8_casefold(line, -1);
	pin = g_utf8_casefold(needle, -1);

	return hay != NULL && pin != NULL && strstr(hay, pin) != NULL;
}

/*
 * The runner cancels ctx->cancellable when the check should stop, the
 * same cancellable a command leaf's exec looks at.  The deadline is
 * the leaf timeout on the monotonic clock.  There is no clock seam:
 * ctx->now_us is the condition's "now" and does not move during the
 * match, and a timeout under a second is read back as the default.
 */
static gboolean
match_stopped(ClawtConditionContext *ctx, gint64 deadline_us, gchar **out_why)
{
	if (ctx != NULL && ctx->cancellable != NULL &&
	    g_cancellable_is_cancelled(ctx->cancellable)) {
		*out_why = g_strdup("the check was cancelled");
		return TRUE;
	}

	if (deadline_us != 0 && g_get_monotonic_time() >= deadline_us) {
		*out_why = g_strdup("the match ran past the leaf's deadline");
		return TRUE;
	}

	return FALSE;
}

/*
 * One pattern, one line at a time.  FALSE with *out_why set is an
 * error (the match could not be bounded), not a miss.  matches and
 * lines_matching both come through here.
 */
static gboolean
match_lines(ClawtConditionContext *ctx, JsonObject *fields,
            const gchar *text, const gchar *pattern, gint64 *out_count,
            gchar **out_lines, gchar **out_why)
{
	g_autoptr(GRegex) regex = NULL;
	g_auto(GStrv) lines = NULL;
	GString *kept;
	guint i;
	guint seen = 0;
	gint64 hits = 0;
	gint64 deadline_us;

	*out_count = 0;
	*out_lines = NULL;
	*out_why = NULL;

	/*
	 * Compile before the line loop.  An empty file never matches a
	 * line, and a bad pattern is still ERROR.  NULL text compiles
	 * and does not count as a hit.
	 */
	if (regex_eval(pattern, NULL, &regex, out_why) ==
	    CLAWT_CONDITION_ERROR)
		return FALSE;

	deadline_us = g_get_monotonic_time() +
	              (gint64)timeout_of(fields) * G_TIME_SPAN_SECOND;
	lines = g_strsplit(text != NULL ? text : "", "\n", -1);
	kept = g_string_new("");

	if (match_stopped(ctx, deadline_us, out_why)) {
		g_string_free(kept, TRUE);
		return FALSE;
	}

	for (i = 0; lines[i] != NULL; i++) {
		if (lines[i + 1] == NULL && lines[i][0] == '\0')
			break;

		seen++;

		if (seen > FILE_MATCH_LINES_MAX) {
			*out_why = g_strdup("the file has more than 100000 lines; "
			                    "the match is not attempted");
			g_string_free(kept, TRUE);
			return FALSE;
		}

		if (strlen(lines[i]) > FILE_MATCH_LINE_MAX) {
			*out_why = g_strdup("a line is longer than 2048 bytes; "
			                    "the match is not attempted");
			g_string_free(kept, TRUE);
			return FALSE;
		}

		/*
		 * Before the match, so a check that is already past does not
		 * start another near-limit pattern.  100000 lines of those
		 * would not otherwise notice the deadline until the end.
		 */
		if ((seen % FILE_MATCH_CHECK_EVERY) == 0 &&
		    match_stopped(ctx, deadline_us, out_why)) {
			g_string_free(kept, TRUE);
			return FALSE;
		}

		{
			ClawtConditionResult matched;

			/* Same helper as stdout_matches.  A limit is not a miss. */
			matched = regex_eval(pattern, lines[i], &regex, out_why);

			if (matched == CLAWT_CONDITION_ERROR) {
				g_string_free(kept, TRUE);
				return FALSE;
			}

			if (matched == CLAWT_CONDITION_FALSE)
				continue;
		}

		hits++;

		if (kept->len >= CLAWT_CONDITION_STDOUT_CAP)
			continue;

		if (kept->len > 0)
			g_string_append_c(kept, '\n');

		g_string_append(kept, lines[i]);
	}

	*out_count = hits;
	*out_lines = cap_text(kept->str, CLAWT_CONDITION_STDOUT_CAP);
	g_string_free(kept, TRUE);

	return TRUE;
}

/*
 * json-glib for json_path, yaml-glib for yaml_path, then one JsonNode
 * for probe_holds().  A parse failure is the caller's ERROR.  The
 * node is a copy: the parser that produced it does not outlive this.
 */
static JsonNode *
structured_document(const gchar *content, gboolean as_yaml, gchar **out_why)
{
	g_autoptr(GError) local = NULL;

	*out_why = NULL;

	if (!as_yaml) {
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonNode *root;

		if (!json_parser_load_from_data(parser, content, -1, &local)) {
			*out_why = g_strdup(local != NULL ? local->message
			                                  : "the file is not JSON");
			return NULL;
		}

		root = json_parser_get_root(parser);

		if (root == NULL) {
			*out_why = g_strdup("the file is not JSON");
			return NULL;
		}

		return json_node_copy(root);
	}

	{
		g_autoptr(YamlParser) parser = yaml_parser_new();
		YamlNode *root;
		JsonNode *json;

		if (!yaml_parser_load_from_data(parser, content, -1, &local)) {
			*out_why = g_strdup(local != NULL ? local->message
			                                  : "the file is not YAML");
			return NULL;
		}

		root = yaml_parser_get_root(parser);

		if (root == NULL) {
			*out_why = g_strdup("the file is not YAML");
			return NULL;
		}

		/* NULL with the reason for an alias bomb (yaml-glib 1.0.2). */
		json = yaml_node_to_json_node_full(root, &local);

		if (json == NULL)
			*out_why = g_strdup(local != NULL ? local->message
			                                  : "the file is not YAML");

		return json;
	}
}

static void
remember_lines(JsonObject *value, gint64 count, const gchar *lines)
{
	json_object_set_int_member(value, "content_count", count);
	json_object_set_string_member(value, "lines",
	                              lines != NULL ? lines : "");
}

/*
 * Content checks are an AND.  count applies to lines_matching, or to
 * table, and those two cannot both be set.  A miss is FALSE.  A match
 * that cannot be bounded, or text that is not UTF-8, is ERROR.
 * Returns FALSE when *out_result is not TRUE.
 */
static gboolean
judge_file_content(ClawtConditionContext *ctx, JsonObject *fields,
                   const gchar *content, JsonObject *value,
                   ClawtConditionResult *out_result, gchar **out_why)
{
	const gchar *contains = NULL;
	const gchar *pattern = NULL;
	const gchar *table = NULL;
	gboolean fold = FALSE;
	gboolean fold_set = FALSE;

	*out_result = CLAWT_CONDITION_TRUE;
	*out_why = NULL;

	if (content == NULL)
		content = "";

	if (strlen(content) > CLAWT_FILE_CONTENT_MAX ||
	    !g_utf8_validate(content, -1, NULL)) {
		*out_result = CLAWT_CONDITION_ERROR;
		*out_why = g_strdup(strlen(content) > CLAWT_FILE_CONTENT_MAX
		                    ? "the file is larger than 1 MiB"
		                    : "the file is not UTF-8");
		return FALSE;
	}

	if (json_object_has_member(fields, "contains")) {
		g_auto(GStrv) lines = NULL;
		GString *kept = g_string_new("");
		gint64 hits = 0;
		guint i;

		contains = json_object_get_string_member(fields, "contains");
		opt_bool(fields, "ignore_case", "when", &fold_set, &fold, NULL);

		lines = g_strsplit(content, "\n", -1);

		for (i = 0; lines[i] != NULL; i++) {
			if (lines[i + 1] == NULL && lines[i][0] == '\0')
				break;

			if (!line_has_text(lines[i], contains, fold))
				continue;

			hits++;

			if (kept->len >= CLAWT_CONDITION_STDOUT_CAP)
				continue;

			if (kept->len > 0)
				g_string_append_c(kept, '\n');

			g_string_append(kept, lines[i]);
		}

		{
			g_autofree gchar *capped = cap_text(kept->str,
			                                     CLAWT_CONDITION_STDOUT_CAP);

			g_string_free(kept, TRUE);

			if (!file_counts_content(fields))
				remember_lines(value, hits, capped);
		}

		if (hits == 0) {
			*out_result = CLAWT_CONDITION_FALSE;
			return FALSE;
		}
	}

	if (json_object_has_member(fields, "matches")) {
		gint64 hits = 0;
		g_autofree gchar *lines = NULL;

		pattern = json_object_get_string_member(fields, "matches");

		if (!match_lines(ctx, fields, content, pattern, &hits, &lines,
		                 out_why)) {
			*out_result = CLAWT_CONDITION_ERROR;
			return FALSE;
		}

		if (!file_counts_content(fields))
			remember_lines(value, hits, lines);

		if (hits < 1) {
			*out_result = CLAWT_CONDITION_FALSE;
			return FALSE;
		}
	}

	if (json_object_has_member(fields, "lines_matching")) {
		gint64 hits = 0;
		g_autofree gchar *lines = NULL;

		pattern = json_object_get_string_member(fields, "lines_matching");

		if (!match_lines(ctx, fields, content, pattern, &hits, &lines,
		                 out_why)) {
			*out_result = CLAWT_CONDITION_ERROR;
			return FALSE;
		}

		remember_lines(value, hits, lines);

		if (!file_count_holds(fields, hits)) {
			*out_result = CLAWT_CONDITION_FALSE;
			return FALSE;
		}
	}

	if (json_object_has_member(fields, "table")) {
		g_autoptr(GPtrArray) rows = NULL;
		g_autofree gchar *lines = NULL;

		table = json_object_get_string_member(fields, "table");
		rows = file_table_data_rows(content, table);
		lines = join_capped(rows);
		remember_lines(value, (gint64)rows->len, lines);

		if (!file_count_holds(fields, (gint64)rows->len)) {
			*out_result = CLAWT_CONDITION_FALSE;
			return FALSE;
		}
	}

	/*
	 * json_path and yaml_path are the stdout_json probe.  The document
	 * is already in hand; probe_holds() is the comparison.  A miss is
	 * FALSE.  A file that does not parse, or a path that steps through
	 * the wrong type, is ERROR.
	 */
	if (json_object_has_member(fields, "json_path") ||
	    json_object_has_member(fields, "yaml_path")) {
		const gchar *key = json_object_has_member(fields, "json_path")
		                   ? "json_path" : "yaml_path";
		g_autoptr(JsonNode) root = NULL;
		gboolean probe_error = FALSE;
		gboolean holds;

		root = structured_document(content,
		                           g_strcmp0(key, "yaml_path") == 0,
		                           out_why);

		if (root == NULL) {
			*out_result = CLAWT_CONDITION_ERROR;
			return FALSE;
		}

		holds = probe_holds(root, fields, key, &probe_error, out_why);

		if (probe_error) {
			*out_result = CLAWT_CONDITION_ERROR;
			return FALSE;
		}

		if (!holds) {
			*out_result = CLAWT_CONDITION_FALSE;
			return FALSE;
		}
	}

	return TRUE;
}

static gboolean
valid_file(JsonObject *fields, const gchar *path, GError **error)
{
	const gchar *file_path;
	const gchar *glob;
	gboolean exists_set = FALSE;
	gboolean exists = FALSE;
	gboolean changed_set = FALSE;
	gboolean changed = FALSE;
	gboolean count_set = FALSE;
	gint64 count = 0;
	const gchar *op;
	gint64 seconds = 0;

	if (!known_fields(fields, path, FILE_FIELDS, error))
		return FALSE;

	file_path = opt_string(fields, "path", path, error);

	if (error != NULL && *error != NULL)
		return FALSE;

	glob = opt_string(fields, "glob", path, error);

	if (error != NULL && *error != NULL)
		return FALSE;

	if ((file_path == NULL || *file_path == '\0') ==
	    (glob == NULL || *glob == '\0')) {
		fail_at_file(error, path);
		return FALSE;
	}

	if (file_path != NULL && *file_path != '\0') {
		g_autofree gchar *refusal = clawt_wait_path_refusal(file_path);

		if (refusal != NULL) {
			fail_field(error, path, "path", refusal);
			return FALSE;
		}
	}

	if (glob != NULL && *glob != '\0') {
		g_autofree gchar *refusal = clawt_wait_path_refusal(glob);

		/*
		 * A glob's last component is the pattern, so `*` is fine and
		 * `..` is not.  clawt_wait_path_refusal already rejects `..`
		 * and an absolute path.  A pattern character is not a refusal.
		 */
		if (refusal != NULL) {
			fail_field(error, path, "glob", refusal);
			return FALSE;
		}
	}

	if (!opt_bool(fields, "exists", path, &exists_set, &exists, error) ||
	    !opt_bool(fields, "changed", path, &changed_set, &changed, error) ||
	    !opt_int(fields, "count", path, &count_set, &count, error))
		return FALSE;

	if (json_object_has_member(fields, "mtime_within")) {
		const gchar *text = opt_string(fields, "mtime_within", path, error);

		if (text == NULL ||
		    !clawt_condition_parse_duration(text, &seconds, NULL)) {
			fail_field(error, path, "mtime_within",
			           "must be a duration (30s, 5m, 1h)");
			return FALSE;
		}
	}

	op = opt_string(fields, "count_op", path, error);

	if (error != NULL && *error != NULL)
		return FALSE;

	if (op != NULL && file_count_op_canon(op) == NULL) {
		fail_field(error, path, "count_op",
		           "must be eq, ne, gt, gte, lt, lte, contains, "
		           "or ==, !=, >, >=, <, <=");
		return FALSE;
	}

	if (json_object_has_member(fields, "contains")) {
		const gchar *text = opt_string(fields, "contains", path, error);

		if (text == NULL || *text == '\0') {
			if (error != NULL && *error != NULL)
				return FALSE;

			fail_field(error, path, "contains", "must not be empty");
			return FALSE;
		}
	}

	{
		gboolean ignore_set = FALSE;
		gboolean ignore = FALSE;

		if (!opt_bool(fields, "ignore_case", path, &ignore_set, &ignore,
		              error))
			return FALSE;

		(void)ignore;
	}

	if (json_object_has_member(fields, "ignore_case") &&
	    !json_object_has_member(fields, "contains")) {
		fail_field(error, path, "ignore_case",
		           "is only valid with contains");
		return FALSE;
	}

	if (!check_regex_field(fields, "matches", path, error) ||
	    !check_regex_field(fields, "lines_matching", path, error))
		return FALSE;

	if (json_object_has_member(fields, "table")) {
		const gchar *text = opt_string(fields, "table", path, error);

		if (text == NULL)
			return FALSE;

		if (g_strcmp0(text, "org") != 0 &&
		    g_strcmp0(text, "markdown") != 0 &&
		    g_strcmp0(text, "csv") != 0) {
			fail_field(error, path, "table",
			           "must be org, markdown or csv");
			return FALSE;
		}
	}

	if (json_object_has_member(fields, "table") &&
	    json_object_has_member(fields, "lines_matching")) {
		fail_field(error, path, "table",
		           "cannot be combined with lines_matching");
		return FALSE;
	}

	if (!check_probe(fields, "json_path", path, error) ||
	    !check_probe(fields, "yaml_path", path, error))
		return FALSE;

	if (json_object_has_member(fields, "json_path") &&
	    json_object_has_member(fields, "yaml_path")) {
		fail_field(error, path, "yaml_path",
		           "cannot be combined with json_path");
		return FALSE;
	}

	if (file_has_content_field(fields) &&
	    glob != NULL && *glob != '\0') {
		fail_field(error, path, "glob",
		           "cannot be combined with contains, matches, "
		           "lines_matching, table, json_path or yaml_path");
		return FALSE;
	}

	if (file_has_content_field(fields) && exists_set && !exists) {
		fail_field(error, path, "exists",
		           "false cannot be combined with a content check");
		return FALSE;
	}

	(void)changed;
	(void)count;

	return TRUE;
}

static void
fail_at_file(GError **error, const gchar *path)
{
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
	            "%s: needs path or glob, and only one of them", path);
}

static void
eval_file(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
          JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	gboolean exists = FALSE;
	gint64 size = 0;
	gint64 mtime = 0;
	gint64 count = 0;
	gboolean exists_set = FALSE;
	gboolean want_exists = TRUE;
	gboolean changed_set = FALSE;
	gboolean want_changed = FALSE;
	gboolean count_set = FALSE;
	gint64 want_count = 0;
	const gchar *within;
	const gchar *glob;
	gboolean have_glob;

	(void)path;

	fact = ask(ctx, "file", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the file was not examined",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "exists"))
		exists = json_object_get_boolean_member(fact, "exists");

	if (json_object_has_member(fact, "size"))
		size = json_object_get_int_member(fact, "size");

	if (json_object_has_member(fact, "mtime"))
		mtime = json_object_get_int_member(fact, "mtime");

	if (json_object_has_member(fact, "count"))
		count = json_object_get_int_member(fact, "count");

	json_object_set_boolean_member(value, "exists", exists);
	json_object_set_int_member(value, "size", size);
	json_object_set_int_member(value, "mtime", mtime);
	json_object_set_int_member(value, "count", count);
	json_object_set_int_member(out_prior, "size", size);
	json_object_set_int_member(out_prior, "mtime", mtime);
	json_object_set_boolean_member(out_prior, "seen", TRUE);

	glob = NULL;

	if (json_object_has_member(fields, "glob"))
		glob = json_object_get_string_member(fields, "glob");

	have_glob = glob != NULL && *glob != '\0';
	opt_bool(fields, "exists", "when", &exists_set, &want_exists, NULL);
	opt_bool(fields, "changed", "when", &changed_set, &want_changed, NULL);
	opt_int(fields, "count", "when", &count_set, &want_count, NULL);
	(void)want_count;

	if (!exists_set && !changed_set &&
	    !json_object_has_member(fields, "mtime_within") && !count_set) {
		if (have_glob) {
			count_set = TRUE;
			want_count = 1;
		} else {
			exists_set = TRUE;
			want_exists = TRUE;
		}
	}

	if (exists_set && exists != want_exists) {
		leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
		         g_steal_pointer(&value));
		return;
	}

	if (changed_set && want_changed) {
		gboolean seen = prior != NULL &&
		                json_object_has_member(prior, "seen");
		gint64 old_size = seen ? json_object_get_int_member(prior, "size") : 0;
		gint64 old_mtime = seen ? json_object_get_int_member(prior, "mtime")
		                        : 0;

		/*
		 * The first observation stores the baseline and does not
		 * fire: there is nothing to have changed from.
		 */
		if (!seen || (size == old_size && mtime == old_mtime)) {
			leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
			         g_steal_pointer(&value));
			return;
		}
	}

	within = NULL;

	if (json_object_has_member(fields, "mtime_within"))
		within = json_object_get_string_member(fields, "mtime_within");

	if (within != NULL && *within != '\0') {
		gint64 seconds = 0;
		gint64 age;

		clawt_condition_parse_duration(within, &seconds, NULL);
		age = ctx->now_us - mtime;

		if (!exists || age < 0 || age > seconds * G_USEC_PER_SEC) {
			leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
			         g_steal_pointer(&value));
			return;
		}
	}

	if (file_has_content_field(fields)) {
		const gchar *content = NULL;
		ClawtConditionResult judged = CLAWT_CONDITION_ERROR;
		g_autofree gchar *why = NULL;

		/*
		 * A missing file is FALSE, the same as exists: true on a
		 * path that is not there.  It is not an error: the check
		 * was read, and the file is simply not there yet.
		 */
		if (!exists) {
			leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
			         g_steal_pointer(&value));
			return;
		}

		if (!json_object_has_member(fact, "content") ||
		    !is_string_node(json_object_get_member(fact, "content"))) {
			leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
			         "the file content was not read",
			         g_steal_pointer(&value));
			return;
		}

		content = json_object_get_string_member(fact, "content");

		if (!judge_file_content(ctx, fields, content, value, &judged, &why)) {
			leaf_set(out_leaf, judged, why, g_steal_pointer(&value));
			return;
		}
	}

	/*
	 * count on a path or a glob is how many files.  lines_matching
	 * and table already compared count against lines or rows.
	 */
	if (count_set && !file_counts_content(fields)) {
		if (!file_count_holds(fields, count)) {
			leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
			         g_steal_pointer(&value));
			return;
		}
	}

	leaf_set(out_leaf, CLAWT_CONDITION_TRUE, NULL, g_steal_pointer(&value));
}

/* ── time_window ─────────────────────────────────────────────────── */

static const gchar *const TIME_FIELDS[] = {
	"kind", "for", "days", "start", "end", "timezone", NULL
};

static gboolean
day_index(const gchar *name, gint *out)
{
	static const gchar *const short_names[] = {
		"mon", "tue", "wed", "thu", "fri", "sat", "sun"
	};
	static const gchar *const long_names[] = {
		"monday", "tuesday", "wednesday", "thursday", "friday",
		"saturday", "sunday"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(short_names); i++) {
		if (g_ascii_strcasecmp(name, short_names[i]) == 0 ||
		    g_ascii_strcasecmp(name, long_names[i]) == 0) {
			*out = (gint)i + 1;
			return TRUE;
		}
	}

	return FALSE;
}

static gboolean
valid_days(JsonNode *node, const gchar *path, GError **error)
{
	const gchar *text;
	guint i;

	if (is_string_node(node)) {
		text = json_node_get_string(node);

		if (g_ascii_strcasecmp(text, "weekdays") == 0 ||
		    g_ascii_strcasecmp(text, "weekends") == 0 ||
		    g_ascii_strcasecmp(text, "all") == 0)
			return TRUE;

		fail_field(error, path, "days",
		           "must be weekdays, weekends, all, or a list of days");
		return FALSE;
	}

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node)) {
		fail_field(error, path, "days", "must be a list of days");
		return FALSE;
	}

	for (i = 0; i < json_array_get_length(json_node_get_array(node)); i++) {
		JsonNode *element = json_array_get_element(
			json_node_get_array(node), i);
		gint index = 0;

		if (!is_string_node(element) ||
		    !day_index(json_node_get_string(element), &index)) {
			fail_field(error, path, "days", "has a day that is not mon..sun");
			return FALSE;
		}
	}

	return TRUE;
}

static gboolean
clock_of(const gchar *text, gint *minutes)
{
	gint hour = 0;
	gint minute = 0;
	gchar extra = '\0';

	if (text == NULL || sscanf(text, "%d:%d%c", &hour, &minute, &extra) != 2)
		return FALSE;

	if (hour < 0 || hour > 23 || minute < 0 || minute > 59)
		return FALSE;

	*minutes = hour * 60 + minute;

	return TRUE;
}

static gboolean
valid_time(JsonObject *fields, const gchar *path, GError **error)
{
	const gchar *start;
	const gchar *end;
	const gchar *zone;
	gint start_m = 0;
	gint end_m = 0;
	GTimeZone *tz;

	if (!known_fields(fields, path, TIME_FIELDS, error))
		return FALSE;

	if (!json_object_has_member(fields, "days") ||
	    !valid_days(json_object_get_member(fields, "days"), path, error)) {
		if (error != NULL && *error != NULL)
			return FALSE;

		fail_field(error, path, "days", "is required");
		return FALSE;
	}

	start = need_string(fields, "start", path, error);
	end = need_string(fields, "end", path, error);
	zone = need_string(fields, "timezone", path, error);

	if (start == NULL || end == NULL || zone == NULL)
		return FALSE;

	if (!clock_of(start, &start_m)) {
		fail_field(error, path, "start", "must be HH:MM");
		return FALSE;
	}

	if (!clock_of(end, &end_m)) {
		fail_field(error, path, "end", "must be HH:MM");
		return FALSE;
	}

	if (start_m == end_m) {
		fail_field(error, path, "end",
		           "is the same as start; an overnight window sets end "
		           "earlier than start");
		return FALSE;
	}

	tz = g_time_zone_new_identifier(zone);

	if (tz == NULL) {
		fail_field(error, path, "timezone", "is not a known time zone");
		return FALSE;
	}

	g_time_zone_unref(tz);

	return TRUE;
}

static gboolean
day_selected(JsonObject *fields, gint weekday)
{
	JsonNode *node = json_object_get_member(fields, "days");
	const gchar *text;
	guint i;

	if (is_string_node(node)) {
		text = json_node_get_string(node);

		if (g_ascii_strcasecmp(text, "all") == 0)
			return TRUE;

		if (g_ascii_strcasecmp(text, "weekdays") == 0)
			return weekday >= G_DATE_MONDAY && weekday <= G_DATE_FRIDAY;

		if (g_ascii_strcasecmp(text, "weekends") == 0)
			return weekday == G_DATE_SATURDAY || weekday == G_DATE_SUNDAY;

		return FALSE;
	}

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return FALSE;

	for (i = 0; i < json_array_get_length(json_node_get_array(node)); i++) {
		gint index = 0;
		JsonNode *element = json_array_get_element(
			json_node_get_array(node), i);

		if (is_string_node(element) &&
		    day_index(json_node_get_string(element), &index) &&
		    index == weekday)
			return TRUE;
	}

	return FALSE;
}

static void
eval_time(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
          JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	const gchar *zone = json_object_get_string_member(fields, "timezone");
	GTimeZone *tz = g_time_zone_new_identifier(zone);
	g_autoptr(GDateTime) utc = NULL;
	g_autoptr(GDateTime) local = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	gint start_m = 0;
	gint end_m = 0;
	gint now_m;
	gint weekday;
	gboolean inside;

	(void)path;
	(void)prior;
	(void)out_prior;

	if (tz == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, "unknown time zone", NULL);
		return;
	}

	utc = g_date_time_new_from_unix_utc(ctx->now_us / G_USEC_PER_SEC);
	local = (utc != NULL) ? g_date_time_to_timezone(utc, tz) : NULL;
	g_time_zone_unref(tz);

	if (local == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, "the clock could not be read",
		         NULL);
		return;
	}

	weekday = g_date_time_get_day_of_week(local);
	now_m = g_date_time_get_hour(local) * 60 + g_date_time_get_minute(local);
	clock_of(json_object_get_string_member(fields, "start"), &start_m);
	clock_of(json_object_get_string_member(fields, "end"), &end_m);
	json_object_set_int_member(value, "weekday", weekday);
	json_object_set_int_member(value, "minute", now_m);

	if (end_m > start_m) {
		inside = now_m >= start_m && now_m < end_m;
	} else {
		inside = now_m >= start_m || now_m < end_m;

		/*
		 * An overnight window belongs to the day it opened on.  Friday
		 * 22:00 to 06:00 is still Friday's window at 02:00 on Saturday,
		 * and judging the clock's own day held it on Saturday night
		 * instead of Friday's (VENTURE #829).
		 */
		if (end_m != start_m && now_m < end_m)
			weekday = (weekday == G_DATE_MONDAY) ? G_DATE_SUNDAY
			                                     : weekday - 1;
	}

	json_object_set_int_member(value, "window_day", weekday);

	leaf_set(out_leaf,
	         (day_selected(fields, weekday) && inside)
	             ? CLAWT_CONDITION_TRUE : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

/* ── agent, computer, mailbox ────────────────────────────────────── */

static const gchar *const AGENT_FIELDS[] = {
	"kind", "for", "agent", "state", "minutes", "queue", NULL
};

static gboolean
valid_state_name(const gchar *state)
{
	return g_strcmp0(state, "running") == 0 ||
	       g_strcmp0(state, "stopped") == 0 ||
	       g_strcmp0(state, "idle") == 0 ||
	       g_strcmp0(state, "busy") == 0 ||
	       g_strcmp0(state, "error") == 0;
}

static gboolean
valid_agent(JsonObject *fields, const gchar *path, GError **error)
{
	const gchar *state;
	gboolean minutes_set = FALSE;
	gboolean queue_set = FALSE;
	gint64 minutes = 0;
	gint64 queue = 0;

	if (!known_fields(fields, path, AGENT_FIELDS, error))
		return FALSE;

	if (opt_string(fields, "agent", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	state = opt_string(fields, "state", path, error);

	if (error != NULL && *error != NULL)
		return FALSE;

	if (!opt_int(fields, "minutes", path, &minutes_set, &minutes, error) ||
	    !opt_int(fields, "queue", path, &queue_set, &queue, error))
		return FALSE;

	if (state == NULL && !queue_set) {
		fail_field(error, path, "state", "or queue is required");
		return FALSE;
	}

	if (state != NULL && !valid_state_name(state)) {
		fail_field(error, path, "state",
		           "must be running, stopped, idle, busy or error");
		return FALSE;
	}

	if (minutes_set &&
	    g_strcmp0(state, "idle") != 0 && g_strcmp0(state, "busy") != 0) {
		fail_field(error, path, "minutes",
		           "is only for idle or busy");
		return FALSE;
	}

	if (minutes < 0 || queue < 0) {
		fail_field(error, path, "minutes", "must not be negative");
		return FALSE;
	}

	return TRUE;
}

static void
eval_agent(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
           JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	const gchar *state = NULL;
	const gchar *saw;
	gint64 queue = 0;
	gint64 since;
	gint64 held;
	gboolean queue_set = FALSE;
	gboolean minutes_set = FALSE;
	gint64 want_queue = 0;
	gint64 want_minutes = 0;
	gboolean state_ok = TRUE;

	(void)path;

	if (!same_agent(fields, ctx) &&
	    !clawt_condition_context_may_fleet(ctx, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, error->message, NULL);
		return;
	}

	fact = ask(ctx, "agent", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the agent was not read",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "state"))
		state = json_object_get_string_member(fact, "state");

	if (json_object_has_member(fact, "queue"))
		queue = json_object_get_int_member(fact, "queue");

	json_object_set_string_member(value, "state",
	                              state != NULL ? state : "");
	json_object_set_int_member(value, "queue", queue);

	if (json_object_has_member(fields, "state")) {
		const gchar *wanted = json_object_get_string_member(fields, "state");

		/*
		 * running is the agent being up, busy or not.  idle and busy
		 * are the two halves of that, and they are what `minutes`
		 * measures.  The query reports idle or busy, never a third
		 * "running" that would hide which half it was.
		 */
		if (g_strcmp0(wanted, "running") == 0)
			state_ok = g_strcmp0(state, "running") == 0 ||
			           g_strcmp0(state, "idle") == 0 ||
			           g_strcmp0(state, "busy") == 0;
		else
			state_ok = g_strcmp0(state, wanted) == 0;
		saw = (prior != NULL && json_object_has_member(prior, "saw"))
		      ? json_object_get_string_member(prior, "saw") : NULL;

		/*
		 * Idle and busy have no timestamp on the agent.  The engine
		 * remembers when it first saw this state and measures from
		 * there, so the first check of "idle for 5 minutes" is false.
		 */
		if (state_ok) {
			if (saw != NULL && g_strcmp0(saw, state) == 0 &&
			    prior != NULL && json_object_has_member(prior, "since_us"))
				since = json_object_get_int_member(prior, "since_us");
			else
				since = ctx->now_us;

			/*
			 * Seen first at a time still to come: the clock was set
			 * back, and measured from there it would be held for less
			 * than nothing until the clock got there (VENTURE #1024).
			 */
			if (since > ctx->now_us + CLAWT_CLOCK_SLACK_USEC)
				since = ctx->now_us;

			json_object_set_string_member(out_prior, "saw", state);
			json_object_set_int_member(out_prior, "since_us", since);
			held = ctx->now_us - since;
		} else {
			held = 0;
		}

		json_object_set_int_member(value, "held_us", held);
		opt_int(fields, "minutes", "when", &minutes_set, &want_minutes, NULL);

		if (minutes_set &&
		    held < want_minutes * 60 * G_USEC_PER_SEC)
			state_ok = FALSE;
	}

	opt_int(fields, "queue", "when", &queue_set, &want_queue, NULL);

	if (queue_set && queue < want_queue)
		state_ok = FALSE;

	leaf_set(out_leaf,
	         state_ok ? CLAWT_CONDITION_TRUE : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

static const gchar *const COMPUTER_FIELDS[] = {
	"kind", "for", "agent", "reachable", NULL
};

static gboolean
valid_computer(JsonObject *fields, const gchar *path, GError **error)
{
	gboolean set = FALSE;
	gboolean reachable = FALSE;

	if (!known_fields(fields, path, COMPUTER_FIELDS, error))
		return FALSE;

	if (opt_string(fields, "agent", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	return opt_bool(fields, "reachable", path, &set, &reachable, error);
}

static void
eval_computer(ClawtConditionContext *ctx, JsonObject *fields,
              const gchar *path, JsonObject *prior, JsonObject *out_leaf,
              JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	gboolean reachable = FALSE;
	gboolean set = FALSE;
	gboolean wanted = TRUE;

	(void)path;
	(void)prior;
	(void)out_prior;

	if (!same_agent(fields, ctx) &&
	    !clawt_condition_context_may_fleet(ctx, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, error->message, NULL);
		return;
	}

	fact = ask(ctx, "computer", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message
		                       : "the computer was not asked",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "reachable"))
		reachable = json_object_get_boolean_member(fact, "reachable");

	json_object_set_boolean_member(value, "reachable", reachable);
	opt_bool(fields, "reachable", "when", &set, &wanted, NULL);

	if (!set)
		wanted = TRUE;

	leaf_set(out_leaf,
	         (reachable == wanted) ? CLAWT_CONDITION_TRUE
	                               : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

static const gchar *const MAIL_FIELDS[] = {
	"kind", "for", "agent", "depth", NULL
};

static gboolean
valid_mail(JsonObject *fields, const gchar *path, GError **error)
{
	gboolean set = FALSE;
	gint64 depth = 0;

	if (!known_fields(fields, path, MAIL_FIELDS, error))
		return FALSE;

	if (opt_string(fields, "agent", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	if (!opt_int(fields, "depth", path, &set, &depth, error))
		return FALSE;

	if (!set) {
		fail_field(error, path, "depth", "is required");
		return FALSE;
	}

	return TRUE;
}

static void
eval_mail(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
          JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	gint64 depth = 0;
	gint64 wanted = 0;
	gboolean set = FALSE;

	(void)path;
	(void)prior;
	(void)out_prior;

	if (!same_agent(fields, ctx) &&
	    !clawt_condition_context_may_fleet(ctx, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, error->message, NULL);
		return;
	}

	fact = ask(ctx, "mailbox", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the mailbox was not read",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "depth"))
		depth = json_object_get_int_member(fact, "depth");

	opt_int(fields, "depth", "when", &set, &wanted, NULL);
	json_object_set_int_member(value, "depth", depth);
	leaf_set(out_leaf,
	         (depth >= wanted) ? CLAWT_CONDITION_TRUE : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

/* ── task ────────────────────────────────────────────────────────── */

static const gchar *const TASK_FIELDS[] = {
	"kind", "for", "assignee", "state", "project", "age", "count", "op",
	NULL
};

static gboolean
valid_task(JsonObject *fields, const gchar *path, GError **error)
{
	gboolean set = FALSE;
	gint64 count = 0;
	const gchar *op;
	const gchar *age;
	gint64 seconds = 0;

	if (!known_fields(fields, path, TASK_FIELDS, error))
		return FALSE;

	if (opt_string(fields, "assignee", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	if (opt_string(fields, "state", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	if (opt_string(fields, "project", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	age = opt_string(fields, "age", path, error);

	if (error != NULL && *error != NULL)
		return FALSE;

	if (age != NULL &&
	    !clawt_condition_parse_duration(age, &seconds, NULL)) {
		fail_field(error, path, "age", "must be a duration (1h, 2d)");
		return FALSE;
	}

	if (!opt_int(fields, "count", path, &set, &count, error))
		return FALSE;

	if (!set) {
		fail_field(error, path, "count", "is required");
		return FALSE;
	}

	op = opt_string(fields, "op", path, error);

	if (error != NULL && *error != NULL)
		return FALSE;

	if (op != NULL && !op_is_known(op)) {
		fail_field(error, path, "op",
		           "must be eq, ne, gt, gte, lt, lte or contains");
		return FALSE;
	}

	return TRUE;
}

static gboolean
task_row_matches(JsonObject *row, JsonObject *fields, gint64 now_us)
{
	const gchar *assignee;
	const gchar *state;
	const gchar *project;
	const gchar *age;
	gint64 seconds = 0;

	if (json_object_has_member(fields, "assignee")) {
		assignee = json_object_get_string_member(fields, "assignee");

		if (g_strcmp0(assignee,
		              json_object_has_member(row, "assignee")
		                  ? json_object_get_string_member(row, "assignee")
		                  : NULL) != 0)
			return FALSE;
	}

	if (json_object_has_member(fields, "state")) {
		state = json_object_get_string_member(fields, "state");

		if (g_strcmp0(state,
		              json_object_has_member(row, "state")
		                  ? json_object_get_string_member(row, "state")
		                  : NULL) != 0)
			return FALSE;
	}

	if (json_object_has_member(fields, "project")) {
		project = json_object_get_string_member(fields, "project");

		if (g_strcmp0(project,
		              json_object_has_member(row, "project")
		                  ? json_object_get_string_member(row, "project")
		                  : NULL) != 0)
			return FALSE;
	}

	if (json_object_has_member(fields, "age")) {
		gint64 row_age = json_object_has_member(row, "age_seconds")
		                 ? json_object_get_int_member(row, "age_seconds")
		                 : 0;

		age = json_object_get_string_member(fields, "age");
		clawt_condition_parse_duration(age, &seconds, NULL);

		if (row_age < seconds)
			return FALSE;
	}

	(void)now_us;

	return TRUE;
}

static void
eval_task(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
          JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	const gchar *assignee = NULL;
	gint64 matched = 0;
	gint64 wanted = 0;
	gboolean set = FALSE;
	const gchar *op = "gte";
	g_autoptr(JsonNode) actual = NULL;
	g_autoptr(JsonNode) expect = NULL;
	gboolean filtered;

	(void)path;
	(void)prior;
	(void)out_prior;

	filtered = !json_object_has_member(fields, "assignee");

	if (!filtered) {
		assignee = json_object_get_string_member(fields, "assignee");
		filtered = g_strcmp0(assignee, ctx->agent_id) != 0;
	}

	if (filtered && !clawt_condition_context_may_fleet(ctx, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, error->message, NULL);
		return;
	}

	fact = ask(ctx, "task", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the tasks were not read",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "rows") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(fact, "rows"))) {
		JsonArray *rows = json_node_get_array(
			json_object_get_member(fact, "rows"));
		guint i;

		for (i = 0; i < json_array_get_length(rows); i++) {
			JsonNode *element = json_array_get_element(rows, i);

			if (element != NULL && JSON_NODE_HOLDS_OBJECT(element) &&
			    task_row_matches(json_node_get_object(element), fields,
			                     ctx->now_us))
				matched++;
		}
	} else if (json_object_has_member(fact, "count")) {
		matched = json_object_get_int_member(fact, "count");
	}

	opt_int(fields, "count", "when", &set, &wanted, NULL);

	if (json_object_has_member(fields, "op"))
		op = json_object_get_string_member(fields, "op");

	json_object_set_int_member(value, "count", matched);
	actual = json_node_new(JSON_NODE_VALUE);
	expect = json_node_new(JSON_NODE_VALUE);
	json_node_set_int(actual, matched);
	json_node_set_int(expect, wanted);
	leaf_set(out_leaf,
	         compare_nodes(actual, op, expect) ? CLAWT_CONDITION_TRUE
	                                            : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

/* ── decision, event, routine, git ───────────────────────────────── */

static const gchar *const DECISION_FIELDS[] = {
	"kind", "for", "pending_gt", "older_than", NULL
};

static gboolean
valid_decision(JsonObject *fields, const gchar *path, GError **error)
{
	gboolean set = FALSE;
	gint64 pending = 0;
	const gchar *older;
	gint64 seconds = 0;

	if (!known_fields(fields, path, DECISION_FIELDS, error))
		return FALSE;

	if (!opt_int(fields, "pending_gt", path, &set, &pending, error))
		return FALSE;

	older = opt_string(fields, "older_than", path, error);

	if (error != NULL && *error != NULL)
		return FALSE;

	if (older != NULL &&
	    !clawt_condition_parse_duration(older, &seconds, NULL)) {
		fail_field(error, path, "older_than", "must be a duration");
		return FALSE;
	}

	if (!set && older == NULL) {
		fail_field(error, path, "pending_gt", "or older_than is required");
		return FALSE;
	}

	return TRUE;
}

static void
eval_decision(ClawtConditionContext *ctx, JsonObject *fields,
              const gchar *path, JsonObject *prior, JsonObject *out_leaf,
              JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	gint64 pending = 0;
	gint64 oldest = 0;
	gboolean set = FALSE;
	gint64 want = 0;
	gboolean ok = TRUE;

	(void)path;
	(void)prior;
	(void)out_prior;

	if (!clawt_condition_context_may_fleet(ctx, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, error->message, NULL);
		return;
	}

	fact = ask(ctx, "decision", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message
		                       : "the decisions were not read",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "pending"))
		pending = json_object_get_int_member(fact, "pending");

	if (json_object_has_member(fact, "oldest_age_seconds"))
		oldest = json_object_get_int_member(fact, "oldest_age_seconds");

	json_object_set_int_member(value, "pending", pending);
	json_object_set_int_member(value, "oldest_age_seconds", oldest);
	opt_int(fields, "pending_gt", "when", &set, &want, NULL);

	if (set && !(pending > want))
		ok = FALSE;

	if (json_object_has_member(fields, "older_than")) {
		gint64 seconds = 0;

		clawt_condition_parse_duration(
			json_object_get_string_member(fields, "older_than"), &seconds,
			NULL);

		if (oldest < seconds)
			ok = FALSE;
	}

	leaf_set(out_leaf, ok ? CLAWT_CONDITION_TRUE : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

static const gchar *const EVENT_FIELDS[] = {
	"kind", "for", "event", "agent", "team", NULL
};

static gboolean
valid_event(JsonObject *fields, const gchar *path, GError **error)
{
	if (!known_fields(fields, path, EVENT_FIELDS, error))
		return FALSE;

	if (need_string(fields, "event", path, error) == NULL)
		return FALSE;

	if (opt_string(fields, "agent", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	if (opt_string(fields, "team", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	return error == NULL || *error == NULL;
}

static void
eval_event(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
           JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) query_fields = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	gboolean seen;
	gboolean fleet;
	gint64 count = 0;

	(void)path;

	seen = prior != NULL && json_object_has_member(prior, "seen");
	json_object_set_boolean_member(out_prior, "seen", TRUE);
	json_object_set_int_member(out_prior, "cursor_us", ctx->now_us);

	/*
	 * The first check has no "since".  It stores the cursor and does
	 * not fire, or a routine enabled at noon would wake on every event
	 * the daemon had ever logged.
	 */
	if (!seen) {
		json_object_set_int_member(value, "count", 0);
		leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
		         g_steal_pointer(&value));
		return;
	}

	fleet = json_object_has_member(fields, "team") ||
	        (json_object_has_member(fields, "agent") &&
	         !same_agent(fields, ctx)) ||
	        !json_object_has_member(fields, "agent");

	if (fleet && !clawt_condition_context_may_fleet(ctx, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, error->message, NULL);
		return;
	}

	query_fields = json_object_new();
	{
		g_autoptr(GList) members = json_object_get_members(fields);
		GList *link;

		for (link = members; link != NULL; link = link->next)
			json_object_set_member(
				query_fields, link->data,
				json_node_copy(json_object_get_member(fields, link->data)));
	}
	json_object_set_int_member(
		query_fields, "since_us",
		json_object_get_int_member(prior, "cursor_us"));
	fact = ask(ctx, "event", query_fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the events were not read",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "count"))
		count = json_object_get_int_member(fact, "count");

	json_object_set_int_member(value, "count", count);
	leaf_set(out_leaf,
	         (count >= 1) ? CLAWT_CONDITION_TRUE : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

static const gchar *const ROUTINE_FIELDS[] = {
	"kind", "for", "routine", "last", NULL
};

static gboolean
valid_routine_leaf(JsonObject *fields, const gchar *path, GError **error)
{
	const gchar *last;

	if (!known_fields(fields, path, ROUTINE_FIELDS, error))
		return FALSE;

	if (need_string(fields, "routine", path, error) == NULL)
		return FALSE;

	last = need_string(fields, "last", path, error);

	if (last == NULL)
		return FALSE;

	if (g_strcmp0(last, "succeeded") != 0 && g_strcmp0(last, "failed") != 0) {
		fail_field(error, path, "last", "must be succeeded or failed");
		return FALSE;
	}

	return TRUE;
}

static void
eval_routine_leaf(ClawtConditionContext *ctx, JsonObject *fields,
                  const gchar *path, JsonObject *prior, JsonObject *out_leaf,
                  JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	const gchar *last = "never";
	const gchar *wanted;

	(void)path;
	(void)prior;
	(void)out_prior;

	/*
	 * Another agent's routine is a fleet read.  A missing routine is
	 * "never", decided below, and a context with no config (a unit
	 * test injecting the fact) keeps that path.
	 */
	if (clawt_condition_context_is_others_routine(
	        ctx, json_object_get_string_member(fields, "routine")) &&
	    !clawt_condition_context_may_fleet(ctx, &error)) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR, error->message, NULL);
		return;
	}

	fact = ask(ctx, "routine", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the routine was not read",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "last"))
		last = json_object_get_string_member(fact, "last");

	wanted = json_object_get_string_member(fields, "last");
	json_object_set_string_member(value, "last", last);

	/*
	 * Never run is FALSE for both succeeded and failed: there is no
	 * last run to have gone either way, and it is not an error.
	 */
	leaf_set(out_leaf,
	         (g_strcmp0(last, wanted) == 0) ? CLAWT_CONDITION_TRUE
	                                         : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

static const gchar *const GIT_FIELDS[] = {
	"kind", "for", "repo", "ref", "moved", "commits", "tag", "timeout", NULL
};

static gboolean
valid_git(JsonObject *fields, const gchar *path, GError **error)
{
	gboolean moved_set = FALSE;
	gboolean moved = FALSE;
	gboolean commits_set = FALSE;
	gboolean commits = FALSE;
	const gchar *tag;

	if (!known_fields(fields, path, GIT_FIELDS, error))
		return FALSE;

	/* Before moved/commits/tag, so an hour-long timeout is this
	 * refusal and not "moved or commits or tag is required". */
	if (!check_exec_timeout(fields, path, error))
		return FALSE;

	if (need_string(fields, "repo", path, error) == NULL)
		return FALSE;

	if (opt_string(fields, "ref", path, error) == NULL &&
	    error != NULL && *error != NULL)
		return FALSE;

	if (!opt_bool(fields, "moved", path, &moved_set, &moved, error) ||
	    !opt_bool(fields, "commits", path, &commits_set, &commits, error))
		return FALSE;

	tag = opt_string(fields, "tag", path, error);

	if (error != NULL && *error != NULL)
		return FALSE;

	if (!moved_set && !commits_set && (tag == NULL || *tag == '\0')) {
		fail_field(error, path, "moved", "or commits or tag is required");
		return FALSE;
	}

	return TRUE;
}

static gboolean
tag_listed(JsonObject *fact, const gchar *tag)
{
	JsonNode *node;
	JsonArray *array;
	guint i;

	if (fact == NULL || !json_object_has_member(fact, "tags"))
		return FALSE;

	node = json_object_get_member(fact, "tags");

	if (!JSON_NODE_HOLDS_ARRAY(node))
		return FALSE;

	array = json_node_get_array(node);

	for (i = 0; i < json_array_get_length(array); i++) {
		JsonNode *element = json_array_get_element(array, i);

		if (is_string_node(element) &&
		    g_strcmp0(json_node_get_string(element), tag) == 0)
			return TRUE;
	}

	return FALSE;
}

static void
copy_tags(JsonObject *fact, JsonObject *dest)
{
	JsonNode *node;

	if (fact == NULL || !json_object_has_member(fact, "tags"))
		return;

	node = json_object_get_member(fact, "tags");

	if (JSON_NODE_HOLDS_ARRAY(node))
		json_object_set_array_member(dest, "tags",
		                             json_array_ref(json_node_get_array(node)));
}

static void
eval_git(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
         JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) fact = NULL;
	g_autoptr(JsonObject) value = json_object_new();
	const gchar *sha = "";
	const gchar *old = NULL;
	gboolean seen;
	gboolean moved_set = FALSE;
	gboolean want_moved = FALSE;
	gboolean commits_set = FALSE;
	gboolean want_commits = FALSE;
	const gchar *tag = NULL;
	gboolean changed;
	gboolean ok = TRUE;

	(void)path;

	fact = ask(ctx, "git", fields, &error);

	if (fact == NULL) {
		leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
		         error != NULL ? error->message : "the repository was not read",
		         NULL);
		return;
	}

	if (json_object_has_member(fact, "sha") &&
	    is_string_node(json_object_get_member(fact, "sha")))
		sha = json_object_get_string_member(fact, "sha");

	seen = prior != NULL && json_object_has_member(prior, "seen");
	old = (seen && json_object_has_member(prior, "sha"))
	      ? json_object_get_string_member(prior, "sha") : NULL;
	changed = seen && g_strcmp0(old, sha) != 0;
	json_object_set_boolean_member(out_prior, "seen", TRUE);
	json_object_set_string_member(out_prior, "sha", sha);
	copy_tags(fact, out_prior);

	if (json_object_has_member(fields, "tag"))
		json_object_set_string_member(out_prior, "tag",
			json_object_get_string_member(fields, "tag"));
	else
		json_object_set_string_member(out_prior, "tag", "");

	json_object_set_string_member(value, "sha", sha);
	json_object_set_boolean_member(value, "changed", changed);

	/*
	 * The first look records the tip and does not fire.  A branch that
	 * already exists is not news the moment the routine is saved.
	 */
	if (!seen) {
		leaf_set(out_leaf, CLAWT_CONDITION_FALSE, NULL,
		         g_steal_pointer(&value));
		return;
	}

	opt_bool(fields, "moved", "when", &moved_set, &want_moved, NULL);
	opt_bool(fields, "commits", "when", &commits_set, &want_commits, NULL);

	if (moved_set && want_moved != changed)
		ok = FALSE;

	if (commits_set && want_commits != changed)
		ok = FALSE;

	if (json_object_has_member(fields, "tag")) {
		gboolean now;
		gboolean before;

		tag = json_object_get_string_member(fields, "tag");
		now = tag_listed(fact, tag);

		/*
		 * The last look holds the one tag it asked about, or every tag
		 * when it was made before 0.102.0.  A different one is new to
		 * this look, and being there already is not news.
		 */
		if (json_object_has_member(prior, "tag") &&
		    g_strcmp0(json_object_get_string_member(prior, "tag"), tag) != 0)
			before = now;
		else
			before = tag_listed(prior, tag);
		json_object_set_boolean_member(value, "tag", now);

		if (!(now && !before))
			ok = FALSE;
	}

	leaf_set(out_leaf, ok ? CLAWT_CONDITION_TRUE : CLAWT_CONDITION_FALSE,
	         NULL, g_steal_pointer(&value));
}

/* ── Stubs wildebuild replaces ───────────────────────────────────── */

static gboolean
valid_stub(JsonObject *fields, const gchar *path, GError **error)
{
	(void)fields;
	(void)path;
	(void)error;

	return TRUE;
}

static void
eval_stub(ClawtConditionContext *ctx, JsonObject *fields, const gchar *path,
          JsonObject *prior, JsonObject *out_leaf, JsonObject *out_prior)
{
	(void)ctx;
	(void)fields;
	(void)path;
	(void)prior;
	(void)out_prior;

	leaf_set(out_leaf, CLAWT_CONDITION_ERROR, "not available yet", NULL);
}

/* ── The walk ────────────────────────────────────────────────────── */

static gint
prior_count(JsonObject *prior)
{
	if (prior == NULL || !json_object_has_member(prior, "consecutive"))
		return 0;

	return (gint)json_object_get_int_member(prior, "consecutive");
}

static JsonObject *
prior_leaf(JsonObject *prior, const gchar *path)
{
	JsonNode *node;

	if (prior == NULL || !json_object_has_member(prior, path))
		return NULL;

	node = json_object_get_member(prior, path);

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return NULL;

	return json_node_get_object(node);
}

/* @prior's members in an object of their own; empty for none. */
static JsonObject *
copy_prior(JsonObject *prior)
{
	JsonObject *copy = json_object_new();
	g_autoptr(GList) names = NULL;
	GList *l;

	if (prior == NULL)
		return copy;

	names = json_object_get_members(prior);

	for (l = names; l != NULL; l = l->next)
		json_object_set_member(copy, l->data,
		                       json_node_copy(json_object_get_member(
			                       prior, l->data)));

	return copy;
}

static ClawtConditionResult
walk_tree(ClawtCondition *self, const gchar *path, ClawtConditionContext *ctx,
          JsonObject *prior, JsonArray *leaves, JsonObject *next_prior,
          gchar **tree_error, guint depth)
{
	guint i;

	/*
	 * The same cap parse_object() enforces.  A tree that arrived
	 * without being parsed -- a hand-built one -- still stops here,
	 * and the child past the cap is not evaluated.
	 */
	if (depth > CLAWT_CONDITION_MAX_DEPTH) {
		if (tree_error != NULL && *tree_error == NULL)
			*tree_error = g_strdup_printf(
				"%s: is nested more than %d conditions deep",
				path != NULL ? path : "when",
				CLAWT_CONDITION_MAX_DEPTH);

		return CLAWT_CONDITION_ERROR;
	}

	if (self->op == CLAWT_CONDITION_OP_LEAF) {
		ClawtLeafOps ops;
		JsonObject *leaf_prior = prior_leaf(prior, path);
		JsonObject *out_leaf = json_object_new();
		JsonObject *out_prior = json_object_new();
		ClawtConditionResult raw;
		ClawtConditionResult reported;
		gint consecutive = 0;

		json_object_set_string_member(out_leaf, "path", path);
		json_object_set_string_member(out_leaf, "kind",
		                              self->kind != NULL ? self->kind : "");

		if (!clawt_condition_leaf_ops(self->kind, &ops)) {
			leaf_set(out_leaf, CLAWT_CONDITION_ERROR, "unknown leaf", NULL);
		} else {
			g_autoptr(GError) invalid = NULL;

			/*
			 * The leaf's own validator, again, before its evaluator.
			 * A tree is validated when it is saved, but not when a
			 * config is loaded, and an evaluator reads its fields as
			 * the types the validator promised: a hand-edited
			 * `command: true` is a boolean, and
			 * json_object_get_string_member() of a boolean is NULL.
			 * A field of the wrong type is ERROR naming its path
			 * (when.command: must be a string), never a NULL handed
			 * on.  Every leaf goes through here, the service leaves
			 * included, so none of them needs its own copy.
			 */
			if (ops.validate != NULL &&
			    !ops.validate(self->fields, path, &invalid))
				leaf_set(out_leaf, CLAWT_CONDITION_ERROR,
				         invalid != NULL ? invalid->message
				                         : "the leaf is not valid",
				         NULL);
			else
				ops.evaluate(ctx, self->fields, path, leaf_prior, out_leaf,
				             out_prior);
		}

		raw = leaf_raw(out_leaf);

		if (raw == CLAWT_CONDITION_TRUE) {
			consecutive = prior_count(leaf_prior) + 1;
			reported = (consecutive >= self->for_n) ? CLAWT_CONDITION_TRUE
			                                         : CLAWT_CONDITION_FALSE;
		} else {
			consecutive = 0;
			reported = raw;
		}

		/*
		 * A check that could not be made learned nothing, so it keeps
		 * what the last good one knew.  Without this one failed fetch or
		 * one unmounted directory dropped the commit, the checksum or the
		 * event cursor, the next check took a new baseline, and whatever
		 * changed in between was never reported.  Only the count starts
		 * again: `for: N` is N good checks in a row.
		 */
		if (raw == CLAWT_CONDITION_ERROR) {
			json_object_unref(out_prior);
			out_prior = copy_prior(leaf_prior);
		}

		json_object_set_string_member(out_leaf, "result",
		                              clawt_condition_result_nick(reported));
		json_object_set_int_member(out_leaf, "consecutive", consecutive);
		json_object_set_int_member(out_prior, "consecutive", consecutive);

		if (reported == CLAWT_CONDITION_ERROR && tree_error != NULL &&
		    *tree_error == NULL &&
		    json_object_has_member(out_leaf, "error"))
			*tree_error = g_strdup(json_object_get_string_member(out_leaf,
			                                                       "error"));

		json_array_add_object_element(leaves, out_leaf);
		json_object_set_object_member(next_prior, path, out_prior);

		return reported;
	}

	{
		gboolean saw_true = FALSE;
		gboolean saw_false = FALSE;
		gboolean saw_error = FALSE;
		ClawtConditionResult child_result = CLAWT_CONDITION_FALSE;

		for (i = 0; i < self->children->len; i++) {
			g_autofree gchar *child_path = NULL;
			const gchar *key = "not";

			if (self->op == CLAWT_CONDITION_OP_ALL)
				key = "all";
			else if (self->op == CLAWT_CONDITION_OP_ANY)
				key = "any";

			if (self->op == CLAWT_CONDITION_OP_NOT)
				child_path = g_strdup_printf("%s.%s", path, key);
			else
				child_path = g_strdup_printf("%s.%s[%u]", path, key, i);

			child_result = walk_tree(g_ptr_array_index(self->children, i),
			                         child_path, ctx, prior, leaves,
			                         next_prior, tree_error, depth + 1);

			if (child_result == CLAWT_CONDITION_TRUE)
				saw_true = TRUE;
			else if (child_result == CLAWT_CONDITION_FALSE)
				saw_false = TRUE;
			else
				saw_error = TRUE;
		}

		if (self->op == CLAWT_CONDITION_OP_ALL) {
			if (saw_false)
				return CLAWT_CONDITION_FALSE;

			if (saw_error)
				return CLAWT_CONDITION_ERROR;

			return CLAWT_CONDITION_TRUE;
		}

		if (self->op == CLAWT_CONDITION_OP_ANY) {
			if (saw_true)
				return CLAWT_CONDITION_TRUE;

			if (saw_error)
				return CLAWT_CONDITION_ERROR;

			return CLAWT_CONDITION_FALSE;
		}

		if (child_result == CLAWT_CONDITION_ERROR)
			return CLAWT_CONDITION_ERROR;

		if (child_result == CLAWT_CONDITION_TRUE)
			return CLAWT_CONDITION_FALSE;

		return CLAWT_CONDITION_TRUE;
	}
}

JsonNode *
clawt_condition_evaluate(ClawtCondition *self, ClawtConditionContext *ctx,
                         JsonObject *prior, GError **error)
{
	JsonObject *object;
	JsonArray *leaves;
	JsonObject *next_prior;
	JsonNode *node;
	g_autofree gchar *tree_error = NULL;
	ClawtConditionResult result;

	g_return_val_if_fail(self != NULL, NULL);
	g_return_val_if_fail(ctx != NULL, NULL);

	if (error != NULL && *error != NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "an error was already set");
		return NULL;
	}

	object = json_object_new();
	leaves = json_array_new();
	next_prior = json_object_new();
	result = walk_tree(self, "when", ctx, prior, leaves, next_prior,
	                   &tree_error, 1);
	json_object_set_string_member(object, "result",
	                              clawt_condition_result_nick(result));

	if (result == CLAWT_CONDITION_ERROR && tree_error != NULL)
		json_object_set_string_member(object, "error", tree_error);

	json_object_set_array_member(object, "leaves", leaves);
	json_object_set_object_member(object, "prior", next_prior);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, object);
	json_object_unref(object);

	return node;
}

typedef struct {
	ClawtCondition        *tree;
	ClawtConditionContext *ctx;
	JsonObject            *prior;
} EvalJob;

static void
eval_job_free(gpointer data)
{
	EvalJob *job = data;

	g_clear_pointer(&job->tree, clawt_condition_unref);
	g_clear_pointer(&job->ctx, clawt_condition_context_unref);

	if (job->prior != NULL)
		json_object_unref(job->prior);

	g_free(job);
}

static void
eval_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	EvalJob *job = data;
	g_autoptr(GError) error = NULL;
	JsonNode *node;

	(void)source;
	(void)cancellable;

	node = clawt_condition_evaluate(job->tree, job->ctx, job->prior, &error);

	if (node == NULL)
		g_task_return_error(task, g_steal_pointer(&error));
	else
		g_task_return_pointer(task, node, (GDestroyNotify)json_node_unref);
}

void
clawt_condition_evaluate_async(ClawtCondition *self, ClawtConditionContext *ctx,
                               JsonObject *prior, GCancellable *cancellable,
                               GAsyncReadyCallback callback, gpointer user_data)
{
	GTask *task;
	EvalJob *job;

	g_return_if_fail(self != NULL);
	g_return_if_fail(ctx != NULL);

	job = g_new0(EvalJob, 1);
	job->tree = clawt_condition_ref(self);
	job->ctx = clawt_condition_context_ref(ctx);

	if (prior != NULL)
		job->prior = json_object_ref(prior);

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_task_data(task, job, eval_job_free);
	g_task_run_in_thread(task, eval_thread);
	g_object_unref(task);
}

JsonNode *
clawt_condition_evaluate_finish(ClawtCondition *self, GAsyncResult *result,
                                GError **error)
{
	(void)self;

	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── Builtins ────────────────────────────────────────────────────── */

void
clawt_condition_register_builtins(void)
{
	static const ClawtLeafOps rows[] = {
		{ "command", TRUE, valid_command, eval_command },
		{ "script_file", TRUE, valid_script, eval_script },
		{ "url", TRUE, valid_url, eval_url },
		{ "file", TRUE, valid_file, eval_file },
		{ "time_window", TRUE, valid_time, eval_time },
		{ "agent", TRUE, valid_agent, eval_agent },
		{ "computer", TRUE, valid_computer, eval_computer },
		{ "task", TRUE, valid_task, eval_task },
		{ "decision", TRUE, valid_decision, eval_decision },
		{ "mailbox", TRUE, valid_mail, eval_mail },
		{ "event", TRUE, valid_event, eval_event },
		{ "routine", TRUE, valid_routine_leaf, eval_routine_leaf },
		{ "git", TRUE, valid_git, eval_git },
		{ "crispy", FALSE, valid_stub, eval_stub },
		{ "venture", FALSE, valid_stub, eval_stub },
		{ "usage", FALSE, valid_stub, eval_stub },
		{ "integration", FALSE, valid_stub, eval_stub },
		{ "connector", FALSE, valid_stub, eval_stub }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
		clawt_condition_register_leaf(&rows[i]);

	/*
	 * The leaves that need a service of the daemon's (crispy, venture,
	 * usage, integration, connector) live in clawt-condition-leaves.c
	 * and replace the stubs above through the same table.
	 */
	clawt_condition_register_service_leaves();
}

/* ── For leaves defined outside this file ────────────────────────── */

/*
 * Thin, non-static names for the readers above, so a leaf in another
 * file validates and reports exactly as these do rather than growing a
 * second copy of each.  Declared in clawt-condition-private.h.
 */

void
clawt_condition_leaf_fail(GError **error, const gchar *path,
                          const gchar *field, const gchar *what)
{
	fail_field(error, path, field, what);
}

gboolean
clawt_condition_leaf_known(JsonObject *fields, const gchar *path,
                           const gchar *const *allowed, GError **error)
{
	return known_fields(fields, path, allowed, error);
}

const gchar *
clawt_condition_leaf_need_string(JsonObject *fields, const gchar *key,
                                 const gchar *path, GError **error)
{
	return need_string(fields, key, path, error);
}

const gchar *
clawt_condition_leaf_opt_string(JsonObject *fields, const gchar *key,
                                const gchar *path, GError **error)
{
	return opt_string(fields, key, path, error);
}

gboolean
clawt_condition_leaf_opt_int(JsonObject *fields, const gchar *key,
                             const gchar *path, gboolean *out_set,
                             gint64 *out_value, GError **error)
{
	return opt_int(fields, key, path, out_set, out_value, error);
}

gboolean
clawt_condition_leaf_opt_bool(JsonObject *fields, const gchar *key,
                              const gchar *path, gboolean *out_set,
                              gboolean *out_value, GError **error)
{
	return opt_bool(fields, key, path, out_set, out_value, error);
}

gboolean
clawt_condition_leaf_check_timeout(JsonObject *fields, const gchar *path,
                                   GError **error)
{
	return check_timeout(fields, path, error);
}

guint
clawt_condition_leaf_timeout(JsonObject *fields)
{
	return timeout_of(fields);
}

gboolean
clawt_condition_leaf_op_is_known(const gchar *op)
{
	return op_is_known(op);
}

gboolean
clawt_condition_leaf_compare(JsonNode *actual, const gchar *op,
                             JsonNode *expect)
{
	return compare_nodes(actual, op, expect);
}

gchar *
clawt_condition_leaf_cap_text(const gchar *text, gsize cap)
{
	return cap_text(text, cap);
}

void
clawt_condition_leaf_set(JsonObject *out, ClawtConditionResult result,
                         const gchar *why, JsonObject *value)
{
	leaf_set(out, result, why, value);
}

JsonObject *
clawt_condition_leaf_ask(ClawtConditionContext *ctx, const gchar *kind,
                         JsonObject *fields, GError **error)
{
	return ask(ctx, kind, fields, error);
}

gboolean
clawt_condition_leaf_run(ClawtConditionContext *ctx, const gchar *const *argv,
                         guint timeout, gboolean already_wrapped,
                         gint *out_exit, gchar **out_stdout, GError **error)
{
	return run_argv(ctx, argv, timeout, already_wrapped, out_exit,
	                out_stdout, error);
}

gboolean
clawt_condition_leaf_same_agent(JsonObject *fields, ClawtConditionContext *ctx)
{
	return same_agent(fields, ctx);
}
