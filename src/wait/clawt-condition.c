/*
 * clawt-condition.c - The condition tree: parse, validate, fire, permission
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The leaves and the walk live in clawt-condition-eval.c.  This file is
 * the type, the two wire formats, and the rules that do not need a
 * computer: durations, dates, the firing decision, and who may read the
 * fleet.
 */

#include "clawtilla.h"
#include "wait/clawt-condition-private.h"
#include "config/clawt-yaml-json.h"

#include "yaml-parser.h"
#include "yaml-generator.h"
#include "yaml-node.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ── Enums ───────────────────────────────────────────────────────── */

/*
 * g_once_init_enter still takes a volatile gsize in the pattern GLib's
 * own enum registration uses, and that discards a qualifier.  The same
 * pragma covers it in clawt-enums.c.  It is pushed so the rest of this
 * file still hears the warning.
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdiscarded-qualifiers"

GType
clawt_routine_kind_get_type(void)
{
	static volatile gsize once = 0;

	if (g_once_init_enter(&once)) {
		static const GEnumValue values[] = {
			{ CLAWT_ROUTINE_KIND_SIMPLE, "CLAWT_ROUTINE_KIND_SIMPLE",
			  "simple" },
			{ CLAWT_ROUTINE_KIND_CONDITIONAL,
			  "CLAWT_ROUTINE_KIND_CONDITIONAL", "conditional" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("ClawtRoutineKind", values);

		g_once_init_leave(&once, type);
	}

	return once;
}

GType
clawt_routine_notify_get_type(void)
{
	static volatile gsize once = 0;

	if (g_once_init_enter(&once)) {
		static const GEnumValue values[] = {
			{ CLAWT_ROUTINE_NOTIFY_FULL, "CLAWT_ROUTINE_NOTIFY_FULL",
			  "full" },
			{ CLAWT_ROUTINE_NOTIFY_SUMMARY,
			  "CLAWT_ROUTINE_NOTIFY_SUMMARY", "summary" },
			{ CLAWT_ROUTINE_NOTIFY_NONE, "CLAWT_ROUTINE_NOTIFY_NONE",
			  "none" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("ClawtRoutineNotify", values);

		g_once_init_leave(&once, type);
	}

	return once;
}

GType
clawt_routine_fire_get_type(void)
{
	static volatile gsize once = 0;

	if (g_once_init_enter(&once)) {
		static const GEnumValue values[] = {
			{ CLAWT_ROUTINE_FIRE_ON_CHANGE,
			  "CLAWT_ROUTINE_FIRE_ON_CHANGE", "on_change" },
			{ CLAWT_ROUTINE_FIRE_WHILE_TRUE,
			  "CLAWT_ROUTINE_FIRE_WHILE_TRUE", "while_true" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("ClawtRoutineFire", values);

		g_once_init_leave(&once, type);
	}

	return once;
}

GType
clawt_condition_result_get_type(void)
{
	static volatile gsize once = 0;

	if (g_once_init_enter(&once)) {
		static const GEnumValue values[] = {
			{ CLAWT_CONDITION_TRUE, "CLAWT_CONDITION_TRUE", "true" },
			{ CLAWT_CONDITION_FALSE, "CLAWT_CONDITION_FALSE", "false" },
			{ CLAWT_CONDITION_ERROR, "CLAWT_CONDITION_ERROR", "error" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("ClawtConditionResult", values);

		g_once_init_leave(&once, type);
	}

	return once;
}

#pragma GCC diagnostic pop

const gchar *
clawt_condition_result_nick(ClawtConditionResult result)
{
	GEnumClass *klass = g_type_class_ref(CLAWT_TYPE_CONDITION_RESULT);
	GEnumValue *value = g_enum_get_value(klass, (gint)result);
	const gchar *nick = (value != NULL) ? value->value_nick : "error";

	g_type_class_unref(klass);

	return nick;
}

gboolean
clawt_condition_result_from_nick(const gchar          *nick,
                                 ClawtConditionResult *out)
{
	gint value = 0;

	if (!clawt_enum_from_nick(CLAWT_TYPE_CONDITION_RESULT, nick, &value))
		return FALSE;

	*out = (ClawtConditionResult)value;

	return TRUE;
}

/* ── Leaf table ──────────────────────────────────────────────────── */

typedef struct {
	gchar    *kind;
	gboolean  available;
	gboolean (*validate)(JsonObject *fields, const gchar *path, GError **error);
	void     (*evaluate)(ClawtConditionContext *ctx, JsonObject *fields,
	                     const gchar *path, JsonObject *prior,
	                     JsonObject *out_leaf, JsonObject *out_prior);
} LeafRow;

static GPtrArray *leaf_rows = NULL;   /* LeafRow*, extras and overrides */
static GMutex leaf_lock;

static void
leaf_row_free(gpointer data)
{
	LeafRow *row = data;

	g_free(row->kind);
	g_free(row);
}

void
clawt_condition_ensure_leaves(void)
{
	static gsize once = 0;

	if (g_once_init_enter(&once)) {
		leaf_rows = g_ptr_array_new_with_free_func(leaf_row_free);
		g_once_init_leave(&once, 1);
	}
}

/* Filled by clawt-condition-eval.c.  Declared here so a build of this
 * file alone still names it; the definition is the leaf table. */
void clawt_condition_register_builtins(void);

static void
ensure_builtins(void)
{
	static gsize once = 0;

	clawt_condition_ensure_leaves();

	if (g_once_init_enter(&once)) {
		clawt_condition_register_builtins();
		g_once_init_leave(&once, 1);
	}
}

void
clawt_condition_register_leaf(const ClawtLeafOps *ops)
{
	LeafRow *row;
	guint i;

	g_return_if_fail(ops != NULL);
	g_return_if_fail(ops->kind != NULL);
	g_return_if_fail(ops->validate != NULL);
	g_return_if_fail(ops->evaluate != NULL);

	clawt_condition_ensure_leaves();
	g_mutex_lock(&leaf_lock);

	for (i = 0; i < leaf_rows->len; i++) {
		LeafRow *old = g_ptr_array_index(leaf_rows, i);

		if (g_strcmp0(old->kind, ops->kind) != 0)
			continue;

		old->available = ops->available;
		old->validate = ops->validate;
		old->evaluate = ops->evaluate;
		g_mutex_unlock(&leaf_lock);

		return;
	}

	row = g_new0(LeafRow, 1);
	row->kind = g_strdup(ops->kind);
	row->available = ops->available;
	row->validate = ops->validate;
	row->evaluate = ops->evaluate;
	g_ptr_array_add(leaf_rows, row);
	g_mutex_unlock(&leaf_lock);
}

gboolean
clawt_condition_leaf_ops(const gchar *kind, ClawtLeafOps *out)
{
	guint i;

	if (kind == NULL || out == NULL)
		return FALSE;

	ensure_builtins();
	g_mutex_lock(&leaf_lock);

	for (i = 0; i < leaf_rows->len; i++) {
		LeafRow *row = g_ptr_array_index(leaf_rows, i);

		if (g_strcmp0(row->kind, kind) != 0)
			continue;

		out->kind = row->kind;
		out->available = row->available;
		out->validate = row->validate;
		out->evaluate = row->evaluate;
		g_mutex_unlock(&leaf_lock);

		return TRUE;
	}

	g_mutex_unlock(&leaf_lock);

	return FALSE;
}

const ClawtLeafOps *
clawt_condition_leaf_lookup(const gchar *kind)
{
	static ClawtLeafOps published;
	guint i;

	if (kind == NULL)
		return NULL;

	ensure_builtins();
	g_mutex_lock(&leaf_lock);

	for (i = 0; i < leaf_rows->len; i++) {
		LeafRow *row = g_ptr_array_index(leaf_rows, i);

		if (g_strcmp0(row->kind, kind) != 0)
			continue;

		/*
		 * One static slot.  A caller holds the pointer only for the
		 * call it is in; the row itself stays in the table.
		 */
		published.kind = row->kind;
		published.available = row->available;
		published.validate = row->validate;
		published.evaluate = row->evaluate;
		g_mutex_unlock(&leaf_lock);

		return &published;
	}

	g_mutex_unlock(&leaf_lock);

	return NULL;
}

gchar *
clawt_condition_leaf_kinds(void)
{
	GString *joined;
	guint i;

	ensure_builtins();
	joined = g_string_new(NULL);
	g_mutex_lock(&leaf_lock);

	for (i = 0; i < leaf_rows->len; i++) {
		LeafRow *row = g_ptr_array_index(leaf_rows, i);

		if (joined->len > 0)
			g_string_append(joined, ", ");

		g_string_append(joined, row->kind);
	}

	g_mutex_unlock(&leaf_lock);

	return g_string_free(joined, FALSE);
}

/* ── The tree ────────────────────────────────────────────────────── */

/*
 * Whatever its kind, a leaf's agent is its `agent` field, and nothing
 * else in a tree has that name -- so the tree is walked as JSON, without
 * a list of the kinds that have one.
 */
static gboolean
rename_agent_in(JsonNode *node, const gchar *from, const gchar *to)
{
	gboolean changed = FALSE;

	if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *array = json_node_get_array(node);
		guint i;

		for (i = 0; i < json_array_get_length(array); i++)
			changed |= rename_agent_in(json_array_get_element(array, i),
			                           from, to);
	} else if (JSON_NODE_HOLDS_OBJECT(node)) {
		JsonObject *object = json_node_get_object(node);
		g_autoptr(GList) names = json_object_get_members(object);
		GList *l;

		for (l = names; l != NULL; l = l->next) {
			JsonNode *value = json_object_get_member(object, l->data);

			if (!JSON_NODE_HOLDS_VALUE(value)) {
				changed |= rename_agent_in(value, from, to);
			} else if (g_strcmp0(l->data, "agent") == 0 &&
			           json_node_get_value_type(value) == G_TYPE_STRING &&
			           g_strcmp0(json_node_get_string(value), from) == 0) {
				json_object_set_string_member(object, "agent", to);
				changed = TRUE;
			}
		}
	}

	return changed;
}

gchar *
clawt_condition_text_rename_agent(const gchar *text, const gchar *from,
                                  const gchar *to)
{
	g_autoptr(JsonNode) tree = NULL;

	g_return_val_if_fail(from != NULL && to != NULL, NULL);

	tree = text != NULL ? json_from_string(text, NULL) : NULL;

	if (tree == NULL || !rename_agent_in(tree, from, to))
		return NULL;

	return json_to_string(tree, FALSE);
}

static void
condition_free(ClawtCondition *self)
{
	g_free(self->kind);
	g_clear_pointer(&self->fields, json_object_unref);

	if (self->children != NULL)
		g_ptr_array_unref(self->children);

	g_free(self);
}

ClawtCondition *
clawt_condition_ref(ClawtCondition *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	g_atomic_int_inc(&self->ref_count);

	return self;
}

void
clawt_condition_unref(ClawtCondition *self)
{
	if (self == NULL)
		return;

	if (g_atomic_int_dec_and_test(&self->ref_count))
		condition_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtCondition, clawt_condition,
                    clawt_condition_ref, clawt_condition_unref)

static ClawtCondition *
condition_new(ClawtConditionOp op)
{
	ClawtCondition *self = g_new0(ClawtCondition, 1);

	self->ref_count = 1;
	self->op = op;
	self->for_n = 1;
	self->children = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_condition_unref);

	return self;
}

static void
fail_at(GError **error, const gchar *path, const gchar *what)
{
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
	            "%s: %s", path != NULL ? path : "when", what);
}

static gboolean
object_only(JsonObject *object, const gchar *const *allowed,
            const gchar *path, GError **error)
{
	g_autoptr(GList) members = json_object_get_members(object);
	GList *l;

	for (l = members; l != NULL; l = l->next) {
		const gchar *name = l->data;
		guint i;
		gboolean known = FALSE;

		for (i = 0; allowed[i] != NULL; i++) {
			if (g_strcmp0(name, allowed[i]) == 0) {
				known = TRUE;
				break;
			}
		}

		if (!known) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "%s.%s: unknown field", path, name);
			return FALSE;
		}
	}

	return TRUE;
}

static ClawtCondition *
parse_object(JsonObject *object, const gchar *path, guint depth,
             GError **error);

static gboolean
parse_children(JsonObject *object, const gchar *key, const gchar *path,
               ClawtCondition *parent, guint depth, GError **error)
{
	JsonNode *node = json_object_get_member(object, key);
	JsonArray *array;
	guint i;
	guint n;

	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node)) {
		fail_at(error, path, "must be a list");
		return FALSE;
	}

	array = json_node_get_array(node);
	n = json_array_get_length(array);

	if (n == 0) {
		fail_at(error, path, "needs at least one condition");
		return FALSE;
	}

	for (i = 0; i < n; i++) {
		g_autofree gchar *child_path = g_strdup_printf("%s[%u]", path, i);
		JsonNode *element = json_array_get_element(array, i);
		ClawtCondition *child;

		if (element == NULL || !JSON_NODE_HOLDS_OBJECT(element)) {
			fail_at(error, child_path, "a condition is a mapping");
			return FALSE;
		}

		child = parse_object(json_node_get_object(element), child_path,
		                     depth + 1, error);

		if (child == NULL)
			return FALSE;

		g_ptr_array_add(parent->children, child);
	}

	return TRUE;
}

static gboolean
parse_for(JsonObject *object, const gchar *path, gint *out_n,
          gboolean *out_set, GError **error)
{
	JsonNode *node;
	gint64 value;

	*out_n = 1;
	*out_set = FALSE;

	if (!json_object_has_member(object, "for"))
		return TRUE;

	node = json_object_get_member(object, "for");

	if (node == NULL || json_node_get_value_type(node) != G_TYPE_INT64) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "%s.for: must be a whole number", path);
		return FALSE;
	}

	value = json_node_get_int(node);

	/*
	 * G_MAXINT is the gint the streak is stored in.  2147483648 used to
	 * pass this check and wrap negative, and a negative streak reports
	 * TRUE on the first check.
	 */
	if (value < 1 || value > (gint64)CLAWT_CONDITION_FOR_MAX) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "%s.for: must be from 1 to %d", path,
		            CLAWT_CONDITION_FOR_MAX);
		return FALSE;
	}

	*out_n = (gint)value;
	*out_set = TRUE;

	return TRUE;
}

static ClawtCondition *
parse_object(JsonObject *object, const gchar *path, guint depth,
             GError **error)
{
	gboolean has_all;
	gboolean has_any;
	gboolean has_not;
	gboolean has_kind;
	gint which;
	ClawtCondition *self;

	/*
	 * Before any field is read.  Depth 12 is the leaf under eleven
	 * `not`s; the twelfth `not` would put its child past the cap, and
	 * that child is not parsed.
	 */
	if (depth > CLAWT_CONDITION_MAX_DEPTH) {
		g_autofree gchar *what = g_strdup_printf(
			"is nested more than %d conditions deep",
			CLAWT_CONDITION_MAX_DEPTH);

		fail_at(error, path, what);
		return NULL;
	}

	has_all = json_object_has_member(object, "all");
	has_any = json_object_has_member(object, "any");
	has_not = json_object_has_member(object, "not");
	has_kind = json_object_has_member(object, "kind");
	which = (has_all ? 1 : 0) + (has_any ? 1 : 0) +
	        (has_not ? 1 : 0) + (has_kind ? 1 : 0);

	if (which != 1) {
		fail_at(error, path,
		        "needs exactly one of all, any, not or kind");
		return NULL;
	}

	if (has_all || has_any) {
		const gchar *key = has_all ? "all" : "any";
		g_autofree gchar *child_path = g_strdup_printf("%s.%s", path, key);
		static const gchar *const allowed[] = { "all", "any", NULL };

		/*
		 * A combinator carries only its own key.  `for` is a leaf's.
		 */
		if (!object_only(object, allowed, path, error))
			return NULL;

		self = condition_new(has_all ? CLAWT_CONDITION_OP_ALL
		                             : CLAWT_CONDITION_OP_ANY);

		if (!parse_children(object, key, child_path, self, depth, error)) {
			clawt_condition_unref(self);
			return NULL;
		}

		return self;
	}

	if (has_not) {
		JsonNode *node = json_object_get_member(object, "not");
		g_autofree gchar *child_path = g_strdup_printf("%s.not", path);
		ClawtCondition *child;
		static const gchar *const allowed[] = { "not", NULL };

		if (!object_only(object, allowed, path, error))
			return NULL;

		if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node)) {
			fail_at(error, child_path, "a condition is a mapping");
			return NULL;
		}

		child = parse_object(json_node_get_object(node), child_path,
		                     depth + 1, error);

		if (child == NULL)
			return NULL;

		self = condition_new(CLAWT_CONDITION_OP_NOT);
		g_ptr_array_add(self->children, child);

		return self;
	}

	{
		JsonNode *kind_node = json_object_get_member(object, "kind");
		const gchar *kind;

		if (kind_node == NULL ||
		    json_node_get_value_type(kind_node) != G_TYPE_STRING) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "%s.kind: must be a string", path);
			return NULL;
		}

		kind = json_node_get_string(kind_node);

		if (kind == NULL || *kind == '\0') {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "%s.kind: must name a leaf", path);
			return NULL;
		}

		self = condition_new(CLAWT_CONDITION_OP_LEAF);
		self->kind = g_strdup(kind);
		self->fields = json_object_ref(object);

		if (!parse_for(object, path, &self->for_n, &self->for_set, error)) {
			clawt_condition_unref(self);
			return NULL;
		}

		return self;
	}
}

ClawtCondition *
clawt_condition_parse_json(JsonNode *node, const gchar *path, GError **error)
{
	const gchar *at = (path != NULL && *path != '\0') ? path : "when";

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node) ||
	    json_node_get_object(node) == NULL) {
		fail_at(error, at, "a condition is a mapping");
		return NULL;
	}

	return parse_object(json_node_get_object(node), at, 1, error);
}

static JsonNode *
to_json_node(ClawtCondition *self)
{
	JsonNode *node = json_node_new(JSON_NODE_OBJECT);
	JsonObject *object = json_object_new();
	JsonArray *array;
	guint i;

	json_node_set_object(node, object);
	json_object_unref(object);

	if (self->op == CLAWT_CONDITION_OP_LEAF) {
		g_autoptr(GList) members = json_object_get_members(self->fields);
		GList *l;

		for (l = members; l != NULL; l = l->next) {
			const gchar *name = l->data;

			json_object_set_member(
				object, name,
				json_node_copy(json_object_get_member(self->fields, name)));
		}

		json_object_set_string_member(object, "kind", self->kind);

		if (self->for_set)
			json_object_set_int_member(object, "for", self->for_n);

		return node;
	}

	array = json_array_new();

	for (i = 0; i < self->children->len; i++) {
		json_array_add_element(
			array, to_json_node(g_ptr_array_index(self->children, i)));
	}

	if (self->op == CLAWT_CONDITION_OP_NOT) {
		json_object_set_member(object, "not",
		                       json_array_get_element(array, 0) != NULL
		                       ? json_node_copy(json_array_get_element(array, 0))
		                       : json_node_new(JSON_NODE_NULL));
		json_array_unref(array);
	} else {
		JsonNode *list = json_node_new(JSON_NODE_ARRAY);

		json_node_set_array(list, array);
		json_array_unref(array);
		json_object_set_member(
			object,
			self->op == CLAWT_CONDITION_OP_ALL ? "all" : "any",
			list);
	}

	return node;
}

JsonNode *
clawt_condition_to_json(ClawtCondition *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return to_json_node(self);
}

ClawtCondition *
clawt_condition_parse_yaml(const gchar *yaml, GError **error)
{
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(JsonNode) json = NULL;
	YamlNode *root;

	if (yaml == NULL) {
		fail_at(error, "when", "a condition is a mapping");
		return NULL;
	}

	/*
	 * Before the parser is built.  A document past the cap is refused
	 * as text; nothing in it is turned into a node.
	 */
	if (strlen(yaml) > CLAWT_CONDITION_WHEN_MAX) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "when is larger than 64 KiB; it was refused before "
		            "parsing");
		return NULL;
	}

	parser = yaml_parser_new();

	if (!yaml_parser_load_from_data(parser, yaml, -1, error))
		return NULL;

	root = yaml_parser_get_root(parser);

	if (root == NULL) {
		fail_at(error, "when", "a condition is a mapping");
		return NULL;
	}

	/* Quoted text stays text: `command: 'true'` is a command. */
	json = clawt_config_json_from_yaml(root);

	return clawt_condition_parse_json(json, "when", error);
}

gchar *
clawt_condition_to_yaml(ClawtCondition *self, GError **error)
{
	g_autoptr(JsonNode) json = NULL;
	g_autoptr(YamlNode) yaml = NULL;
	g_autoptr(YamlGenerator) generator = NULL;

	g_return_val_if_fail(self != NULL, NULL);

	json = clawt_condition_to_json(self);
	yaml = clawt_config_yaml_from_json(json);
	generator = yaml_generator_new();
	yaml_generator_set_root(generator, yaml);

	return yaml_generator_to_data(generator, NULL, error);
}

gchar *
clawt_condition_mapping_to_yaml(JsonNode *node, GError **error)
{
	g_autoptr(YamlNode) yaml = NULL;
	g_autoptr(YamlGenerator) generator = NULL;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "a routine document is a mapping");
		return NULL;
	}

	/*
	 * Same converter as the tree.  yaml_node_from_json_node() would
	 * write the string "true" as a plain scalar, and the load would
	 * read a boolean.
	 */
	yaml = clawt_config_yaml_from_json(node);
	generator = yaml_generator_new();
	yaml_generator_set_root(generator, yaml);

	return yaml_generator_to_data(generator, NULL, error);
}

JsonNode *
clawt_condition_mapping_from_yaml(const gchar *yaml, GError **error)
{
	g_autoptr(YamlParser) parser = NULL;
	JsonNode *json;
	YamlNode *root;

	if (yaml == NULL || *yaml == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "a routine document is a mapping");
		return NULL;
	}

	parser = yaml_parser_new();

	if (!yaml_parser_load_from_data(parser, yaml, -1, error))
		return NULL;

	root = yaml_parser_get_root(parser);

	if (root == NULL ||
	    yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "a routine document is a mapping");
		return NULL;
	}

	json = clawt_config_json_from_yaml(root);

	if (json == NULL || !JSON_NODE_HOLDS_OBJECT(json)) {
		g_clear_pointer(&json, json_node_unref);
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "a routine document is a mapping");
		return NULL;
	}

	return json;
}

ClawtCondition *
clawt_condition_from_routine(ClawtRoutine *routine, GError **error)
{
	g_autoptr(JsonNode) node = NULL;

	g_return_val_if_fail(routine != NULL, NULL);

	if (!clawt_routine_has_key(routine, "when"))
		return NULL;

	node = clawt_routine_get_json(routine, "when");

	if (node == NULL) {
		fail_at(error, "when", "could not be read");
		return NULL;
	}

	return clawt_condition_parse_json(node, "when", error);
}

/* ── Validate ────────────────────────────────────────────────────── */

/*
 * Validates @self and its children.  @negated: @self sits under an odd
 * number of nots.
 */
static gboolean
validate_tree(ClawtCondition *self, const gchar *path, gboolean negated,
              GError **error)
{
	guint i;

	if (self->op == CLAWT_CONDITION_OP_LEAF) {
		ClawtLeafOps ops;

		if (!clawt_condition_leaf_ops(self->kind, &ops)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "%s.kind: unknown leaf '%s'", path, self->kind);
			return FALSE;
		}

		if (!ops.validate(self->fields, path, error))
			return FALSE;

		return !negated ||
		       clawt_condition_leaf_valid_negated(self->kind, self->fields,
		                                          path, error);
	}

	if (self->op == CLAWT_CONDITION_OP_NOT)
		negated = !negated;

	for (i = 0; i < self->children->len; i++) {
		g_autofree gchar *child = NULL;
		const gchar *key = "not";

		if (self->op == CLAWT_CONDITION_OP_ALL)
			key = "all";
		else if (self->op == CLAWT_CONDITION_OP_ANY)
			key = "any";

		if (self->op == CLAWT_CONDITION_OP_NOT)
			child = g_strdup_printf("%s.%s", path, key);
		else
			child = g_strdup_printf("%s.%s[%u]", path, key, i);

		if (!validate_tree(g_ptr_array_index(self->children, i), child,
		                   negated, error))
			return FALSE;
	}

	return TRUE;
}

gboolean
clawt_condition_validate(ClawtCondition *self, const gchar *path,
                         GError **error)
{
	g_return_val_if_fail(self != NULL, FALSE);

	return validate_tree(self, (path != NULL) ? path : "when", FALSE,
	                     error);
}

/* ── Duration and date ───────────────────────────────────────────── */

gboolean
clawt_condition_parse_duration(const gchar *text, gint64 *out_seconds,
                               GError **error)
{
	gchar *end = NULL;
	gdouble number;
	gint64 scale = 1;

	if (out_seconds != NULL)
		*out_seconds = 0;

	if (text == NULL || *text == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "a duration is needed (30s, 5m, 1h, 2d)");
		return FALSE;
	}

	number = g_ascii_strtod(text, &end);

	/* strtod reads `nan` and `inf` too, and neither is a length. */
	if (end == text || !isfinite(number) || number < 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "'%s' is not a duration", text);
		return FALSE;
	}

	if (*end == '\0')
		scale = 1;
	else if (g_strcmp0(end, "s") == 0)
		scale = 1;
	else if (g_strcmp0(end, "m") == 0)
		scale = 60;
	else if (g_strcmp0(end, "h") == 0)
		scale = 60 * 60;
	else if (g_strcmp0(end, "d") == 0)
		scale = 60 * 60 * 24;
	else {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "'%s' is not a duration (30s, 5m, 1h, 2d)", text);
		return FALSE;
	}

	/*
	 * Callers multiply this into microseconds and add it to the time, so
	 * the bound is one that sum can hold.
	 */
	if (number * (gdouble)scale > (gdouble)CLAWT_CONDITION_DURATION_MAX) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "'%s' is longer than a duration may be", text);
		return FALSE;
	}

	if (out_seconds != NULL)
		*out_seconds = (gint64)(number * (gdouble)scale);

	return TRUE;
}

gboolean
clawt_condition_parse_date(const gchar *text, gint *out_year, gint *out_month,
                           gint *out_day, GError **error)
{
	gint year = 0;
	gint month = 0;
	gint day = 0;
	gchar extra = '\0';

	if (text == NULL ||
	    sscanf(text, "%d-%d-%d%c", &year, &month, &day, &extra) != 3 ||
	    year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "'%s' is not a date (YYYY-MM-DD)",
		            text != NULL ? text : "");
		return FALSE;
	}

	if (!g_date_valid_dmy((GDateDay)day, (GDateMonth)month, (GDateYear)year)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		            "'%s' is not a date", text);
		return FALSE;
	}

	if (out_year != NULL)
		*out_year = year;

	if (out_month != NULL)
		*out_month = month;

	if (out_day != NULL)
		*out_day = day;

	return TRUE;
}

/* ── Firing ──────────────────────────────────────────────────────── */

gboolean
clawt_condition_decide_fire(ClawtConditionResult result,
                            ClawtRoutineFire fire, gboolean was_true,
                            gint64 now_us, gint64 last_fire_us,
                            gint64 cooldown_us, gint fires_today,
                            gint max_per_day, gboolean expired,
                            gboolean locked_once,
                            const gchar **out_suppress)
{
	const gchar *why = NULL;

	if (out_suppress != NULL)
		*out_suppress = NULL;

	if (result != CLAWT_CONDITION_TRUE)
		return FALSE;

	if (expired)
		why = "expired";
	else if (locked_once)
		why = "locked";
	else if (max_per_day > 0 && fires_today >= max_per_day)
		why = "cap";
	else if (cooldown_us > 0 && last_fire_us > 0 &&
	         !clawt_clock_is_due(now_us + CLAWT_ROUTINE_TICK_SLACK_US,
	                             last_fire_us + cooldown_us, cooldown_us))
		why = "cooldown";
	else if (fire == CLAWT_ROUTINE_FIRE_ON_CHANGE && was_true)
		why = "edge";

	if (why != NULL) {
		if (out_suppress != NULL)
			*out_suppress = why;

		return FALSE;
	}

	return TRUE;
}

/* ── Who may read the fleet ──────────────────────────────────────── */

gboolean
clawt_condition_may_read_fleet(ClawtConfig *config, const gchar *agent_id,
                               GError **error)
{
	ClawtAgentConfig *agent;
	g_auto(GStrv) rules = NULL;
	const gchar *named;
	guint i;

	if (config == NULL || agent_id == NULL || *agent_id == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		                    "a fleet read needs an agent");
		return FALSE;
	}

	agent = clawt_config_get_agent(config, agent_id);

	if (agent == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
		            "there is no agent '%s'", agent_id);
		return FALSE;
	}

	if (clawt_agent_config_get_boolean(agent, "chief_of_staff"))
		return TRUE;

	if ((ClawtTeamRole)clawt_agent_config_get_enum(agent, "team_role") ==
	    CLAWT_TEAM_LEAD)
		return TRUE;

	named = clawt_config_get_string(config, "orchestration.chief_of_staff");

	if (named != NULL && g_strcmp0(named, agent_id) == 0)
		return TRUE;

	/*
	 * An explicit rule, not clawt_policy_mode_for(): that function's
	 * default is ALLOW, and a fleet read is not something silence grants.
	 * The agent's own rules, falling back to the fleet's, the same list
	 * every other policy read uses.
	 */
	rules = clawt_agent_config_get_string_list(agent, "policy.rules");

	for (i = 0; rules != NULL && rules[i] != NULL; i++) {
		g_autofree gchar *match = NULL;
		ClawtPolicyMode mode = CLAWT_POLICY_DENY;

		if (!clawt_policy_parse_rule(rules[i], &match, &mode, NULL))
			continue;

		if (g_strcmp0(match, "condition.fleet") == 0 &&
		    mode == CLAWT_POLICY_ALLOW)
			return TRUE;
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
	            "reading across the fleet needs condition.fleet=allow, "
	            "or the chief of staff, or a team lead");

	return FALSE;
}

gboolean
clawt_condition_context_may_fleet(ClawtConditionContext *self, GError **error)
{
	g_return_val_if_fail(self != NULL, FALSE);

	if (self->fleet_set) {
		if (self->allow_fleet)
			return TRUE;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "reading across the fleet needs condition.fleet=allow, "
		            "or the chief of staff, or a team lead");
		return FALSE;
	}

	if (self->routine_agents == NULL)
		return clawt_condition_may_read_fleet(NULL, self->agent_id, error);

	if (self->fleet_refusal != NULL) {
		if (error != NULL)
			*error = g_error_copy(self->fleet_refusal);
		return FALSE;
	}

	return TRUE;
}

gboolean
clawt_condition_context_is_others_routine(ClawtConditionContext *self,
                                          const gchar *routine_id)
{
	const gchar *agent;

	if (self == NULL || self->routine_agents == NULL || routine_id == NULL)
		return FALSE;

	agent = g_hash_table_lookup(self->routine_agents, routine_id);

	return agent != NULL && g_strcmp0(agent, self->agent_id) != 0;
}

/* ── Context ─────────────────────────────────────────────────────── */

static void
context_free(ClawtConditionContext *self)
{
	g_free(self->agent_id);
	g_clear_error(&self->fleet_refusal);
	g_clear_pointer(&self->routine_agents, g_hash_table_unref);
	g_clear_object(&self->cancellable);
	g_free(self);
}

ClawtConditionContext *
clawt_condition_context_new(const gchar *agent_id)
{
	ClawtConditionContext *self = g_new0(ClawtConditionContext, 1);

	self->ref_count = 1;
	self->agent_id = g_strdup(agent_id != NULL ? agent_id : "");
	self->now_us = g_get_real_time();

	return self;
}

ClawtConditionContext *
clawt_condition_context_ref(ClawtConditionContext *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	g_atomic_int_inc(&self->ref_count);

	return self;
}

void
clawt_condition_context_unref(ClawtConditionContext *self)
{
	if (self == NULL)
		return;

	if (g_atomic_int_dec_and_test(&self->ref_count))
		context_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtConditionContext, clawt_condition_context,
                    clawt_condition_context_ref, clawt_condition_context_unref)

void
clawt_condition_context_set_command(ClawtConditionContext    *self,
                                    ClawtConditionCommandFunc func,
                                    gpointer                  user_data)
{
	g_return_if_fail(self != NULL);

	self->command = func;
	self->command_data = user_data;
}

void
clawt_condition_context_set_query(ClawtConditionContext  *self,
                                  ClawtConditionQueryFunc func,
                                  gpointer                user_data)
{
	g_return_if_fail(self != NULL);

	self->query = func;
	self->query_data = user_data;
}

void
clawt_condition_context_set_allow_fleet(ClawtConditionContext *self,
                                        gboolean allow)
{
	g_return_if_fail(self != NULL);

	self->fleet_set = TRUE;
	self->allow_fleet = allow;
}

void
clawt_condition_context_set_config(ClawtConditionContext *self,
                                   ClawtConfig *config)
{
	GPtrArray *routines;
	guint i;

	g_return_if_fail(self != NULL);

	g_clear_error(&self->fleet_refusal);
	g_clear_pointer(&self->routine_agents, g_hash_table_unref);

	if (config == NULL)
		return;

	/*
	 * Read here, not when a leaf asks.  The leaf is on a worker, minutes
	 * later perhaps, and any saved setting replaces the config under it:
	 * a pointer kept from here was freed memory by then, and even a
	 * reference would be to a tree the main loop edits in place.
	 */
	clawt_condition_may_read_fleet(config, self->agent_id,
	                               &self->fleet_refusal);

	self->routine_agents = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                             g_free, g_free);
	routines = clawt_config_get_routines(config);

	for (i = 0; routines != NULL && i < routines->len; i++) {
		ClawtRoutine *routine = g_ptr_array_index(routines, i);
		const gchar *id = clawt_routine_get_id(routine);
		const gchar *agent = clawt_routine_get_string(routine, "agent");

		if (id != NULL)
			g_hash_table_insert(self->routine_agents, g_strdup(id),
			                    g_strdup(agent != NULL ? agent : ""));
	}
}

void
clawt_condition_context_set_now(ClawtConditionContext *self, gint64 now_us)
{
	g_return_if_fail(self != NULL);

	self->now_us = now_us;
}

void
clawt_condition_context_set_cancellable(ClawtConditionContext *self,
                                        GCancellable *cancellable)
{
	g_return_if_fail(self != NULL);

	g_clear_object(&self->cancellable);

	if (cancellable != NULL)
		self->cancellable = g_object_ref(cancellable);
}

const gchar *
clawt_condition_context_get_agent(ClawtConditionContext *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->agent_id;
}

gint64
clawt_condition_context_get_now(ClawtConditionContext *self)
{
	g_return_val_if_fail(self != NULL, 0);

	return self->now_us;
}
