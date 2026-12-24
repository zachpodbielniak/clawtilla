/*
 * routine.c - Conditional routine arguments and the text they print
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The verbs stay in main.c. This file is the part a test can call
 * without a daemon: flags and a YAML file become the IPC object, and a
 * fixture reply becomes the lines `routine test`, `routine history` and
 * `routine list` print.
 */

#include <clawtilla.h>
#include "routine.h"

#include "yaml-parser.h"
#include "yaml-node.h"
#include "config/clawt-yaml-json.h"

#include <string.h>

/* How much of one leaf value is printed. A page of stdout is not a column. */
#define CLAWT_CLI_VALUE_CAP (80)

/*
 * @storage must hold 13 entries and stay alive until the context is
 * freed. g_option_context_add_main_entries() keeps the pointer; a
 * table built on this function's stack is gone by the time parse runs.
 */
static GOptionContext *
change_context(GOptionEntry *storage,
               gchar       **agent,
               gchar       **every,
               gchar       **when_text,
               gchar       **instructions,
               gchar       **fire,
               gchar       **cooldown,
               gchar       **expires,
               gchar       **file,
               gint         *max_runs,
               gboolean     *conditional,
               gboolean     *once,
               gboolean     *license)
{
	GOptionEntry options[] = {
		{ "agent", 0, 0, G_OPTION_ARG_STRING, agent,
		  "Which agent the routine runs on (add; overrides a "
		  "positional agent and the file)", "AGENT" },
		{ "conditional", 0, 0, G_OPTION_ARG_NONE, conditional,
		  "Check by code, and wake the agent only when the "
		  "condition holds", NULL },
		{ "every", 0, 0, G_OPTION_ARG_STRING, every,
		  "How often to check: 30s, 5m, 1h, 2d, or seconds", "DURATION" },
		{ "when", 0, 0, G_OPTION_ARG_STRING, when_text,
		  "The condition tree, as YAML or as a JSON object", "TREE" },
		{ "instructions", 0, 0, G_OPTION_ARG_STRING, instructions,
		  "What the agent is asked when the routine fires", "TEXT" },
		{ "fire", 0, 0, G_OPTION_ARG_STRING, fire,
		  "on_change (default) or while_true", "MODE" },
		{ "cooldown", 0, 0, G_OPTION_ARG_STRING, cooldown,
		  "Minimum gap between wakes, as a duration", "DURATION" },
		{ "max-runs-per-day", 0, 0, G_OPTION_ARG_INT, max_runs,
		  "At most this many wakes per local day (0 means no cap)",
		  "N" },
		{ "once", 0, 0, G_OPTION_ARG_NONE, once,
		  "Switch the routine off after it wakes once", NULL },
		{ "expires", 0, 0, G_OPTION_ARG_STRING, expires,
		  "Last local day it may wake, YYYY-MM-DD", "DATE" },
		{ "file", 0, 0, G_OPTION_ARG_FILENAME, file,
		  "One routine mapping; flags and key=value override it",
		  "FILE" },
		{ "license", 0, 0, G_OPTION_ARG_NONE, license,
		  "Print the license", NULL },
		{ NULL }
	};
	GOptionContext *context;

	memcpy(storage, options, sizeof(options));

	context = g_option_context_new(
		"add|set - one routine, simple or conditional");
	g_option_context_set_help_enabled(context, FALSE);
	g_option_context_add_main_entries(context, storage, NULL);
	g_option_context_set_description(context,
		"A conditional routine is checked by code. The agent runs only\n"
		"when the condition holds, so a check that finds nothing costs\n"
		"no turn. --when is one tree: YAML, or JSON when it starts with\n"
		"{. --file is one routine mapping (or a document whose routines:\n"
		"list holds exactly one). Flags override key=value, which\n"
		"override the file. The operator's CLI is not capped by\n"
		"tools.schedule_min_minutes; an agent's own tools are.\n"
		"\n"
		"Examples:\n"
		"  clawtilla routine add gate --agent researcher --conditional \\\n"
		"      --every 10m --when 'kind: command\n"
		"      command: echo' --instructions 'Look.'\n"
		"  clawtilla routine add gate --agent researcher --conditional \\\n"
		"      --every 10m --when '{\"kind\":\"command\",\"command\":\"true\"}' \\\n"
		"      --fire while_true --cooldown 1h --max-runs-per-day 3 --once \\\n"
		"      --expires 2026-12-01 --instructions 'Look.'\n"
		"  clawtilla routine add gate --agent researcher --file routine.yaml\n"
		"  clawtilla routine add standup chief schedule=weekdays at=09:00 \\\n"
		"      instructions='Summarise.'\n"
		"  clawtilla routine set gate --every 30m --fire on_change\n"
		"  clawtilla routine test gate\n"
		"  clawtilla routine history gate --limit 20\n");

	return context;
}

gchar *
clawt_cli_routine_change_help(void)
{
	gchar *agent = NULL;
	gchar *every = NULL;
	gchar *when_text = NULL;
	gchar *instructions = NULL;
	gchar *fire = NULL;
	gchar *cooldown = NULL;
	gchar *expires = NULL;
	gchar *file = NULL;
	gint max_runs = -1;
	gboolean conditional = FALSE;
	gboolean once = FALSE;
	gboolean license = FALSE;
	GOptionEntry storage[13];
	GOptionContext *context;
	gchar *help;

	context = change_context(storage, &agent, &every, &when_text,
	                         &instructions, &fire, &cooldown, &expires,
	                         &file, &max_runs, &conditional, &once,
	                         &license);
	help = g_option_context_get_help(context, TRUE, NULL);
	g_option_context_free(context);
	g_free(agent);
	g_free(every);
	g_free(when_text);
	g_free(instructions);
	g_free(fire);
	g_free(cooldown);
	g_free(expires);
	g_free(file);

	return help;
}

/* A tree from YAML or from a JSON object, already validated. */
static JsonNode *
condition_from_text(const gchar *text, GError **error)
{
	g_autofree gchar *trimmed = NULL;
	g_autoptr(ClawtCondition) tree = NULL;

	if (text == NULL)
		text = "";

	trimmed = g_strdup(text);
	g_strstrip(trimmed);

	if (trimmed[0] == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "when: a condition is a mapping");
		return NULL;
	}

	if (trimmed[0] == '{') {
		g_autoptr(JsonParser) parser = json_parser_new();

		if (!json_parser_load_from_data(parser, trimmed, -1, error))
			return NULL;

		tree = clawt_condition_parse_json(json_parser_get_root(parser),
		                                  "when", error);
	} else {
		tree = clawt_condition_parse_yaml(trimmed, error);
	}

	if (tree == NULL)
		return NULL;

	if (!clawt_condition_validate(tree, "when", error))
		return NULL;

	return clawt_condition_to_json(tree);
}

/* @node is a JSON object already. Re-parsed so a bad regex is refused here. */
static gboolean
set_when_node(JsonObject *payload, JsonNode *node, GError **error)
{
	g_autoptr(ClawtCondition) tree = NULL;
	JsonNode *stored;

	tree = clawt_condition_parse_json(node, "when", error);

	if (tree == NULL)
		return FALSE;

	if (!clawt_condition_validate(tree, "when", error))
		return FALSE;

	stored = clawt_condition_to_json(tree);
	json_object_set_member(payload, "when", stored);

	return TRUE;
}

static gboolean
set_when_text(JsonObject *payload, const gchar *text, GError **error)
{
	JsonNode *node;

	node = condition_from_text(text, error);

	if (node == NULL)
		return FALSE;

	json_object_set_member(payload, "when", node);

	return TRUE;
}

static gboolean
apply_member(JsonObject *payload, const gchar *key, JsonNode *node,
             GError **error)
{
	g_autofree gchar *schema_key = NULL;
	const ClawtSchemaEntry *entry;

	schema_key = g_strdup_printf("routines.%s", key);
	entry = clawt_config_schema_lookup(schema_key);

	if (entry == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "'%s' is not something a routine holds", key);
		return FALSE;
	}

	if (entry->type == CLAWT_SCHEMA_MAPPING) {
		if (!JSON_NODE_HOLDS_OBJECT(node)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s: a condition is a mapping", key);
			return FALSE;
		}

		return set_when_node(payload, node, error);
	}

	json_object_set_member(payload, key, json_node_copy(node));

	return TRUE;
}

JsonNode *
clawt_cli_scalar_node(ClawtSchemaType type, const gchar *key,
                      const gchar *text, GError **error)
{
	JsonNode *node;
	gboolean flag = FALSE;
	gint64 number = 0;

	if (type == CLAWT_SCHEMA_BOOLEAN) {
		if (!clawt_boolean_from_text(text, &flag)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s is true or false, not '%s'", key, text);
			return NULL;
		}

		node = json_node_new(JSON_NODE_VALUE);
		json_node_set_boolean(node, flag);
		return node;
	}

	if (!g_ascii_string_to_signed(text, 10, G_MININT64, G_MAXINT64,
	                              &number, NULL)) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is a whole number, not '%s'", key, text);
		return NULL;
	}

	node = json_node_new(JSON_NODE_VALUE);
	json_node_set_int(node, number);
	return node;
}

static gboolean
apply_text_member(JsonObject *payload, const gchar *key, const gchar *value,
                  GError **error)
{
	g_autofree gchar *schema_key = NULL;
	const ClawtSchemaEntry *entry;

	schema_key = g_strdup_printf("routines.%s", key);
	entry = clawt_config_schema_lookup(schema_key);

	if (entry == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "'%s' is not something a routine holds", key);
		return FALSE;
	}

	switch (entry->type) {
	case CLAWT_SCHEMA_BOOLEAN:
	case CLAWT_SCHEMA_INT: {
		JsonNode *node = clawt_cli_scalar_node(entry->type, key, value,
		                                       error);

		if (node == NULL)
			return FALSE;

		json_object_set_member(payload, key, node);
		break;
	}

	case CLAWT_SCHEMA_MAPPING:
		return set_when_text(payload, value, error);

	default:
		json_object_set_string_member(payload, key, value);
		break;
	}

	return TRUE;
}

/*
 * One routine mapping. A document that is the whole config, with a
 * routines: list and no id of its own, unwraps when that list holds
 * exactly one routine.
 */
static gboolean
load_routine_file(JsonObject *payload, const gchar *path, GError **error)
{
	g_autofree gchar *text = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(JsonNode) json = NULL;
	JsonObject *root;
	GList *members;
	GList *l;
	YamlNode *yaml_root;

	if (!g_file_get_contents(path, &text, NULL, error))
		return FALSE;

	parser = yaml_parser_new();

	if (!yaml_parser_load_from_data(parser, text, -1, error))
		return FALSE;

	yaml_root = yaml_parser_get_root(parser);

	if (yaml_root == NULL ||
	    yaml_node_get_node_type(yaml_root) != YAML_NODE_MAPPING) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a routine file is one mapping");
		return FALSE;
	}

	/* Quoted text stays text, as the daemon's own loader keeps it. */
	json = clawt_config_json_from_yaml(yaml_root);

	if (json == NULL || !JSON_NODE_HOLDS_OBJECT(json)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a routine file is one mapping");
		return FALSE;
	}

	root = json_node_get_object(json);

	if (json_object_has_member(root, "routines") &&
	    !json_object_has_member(root, "id")) {
		JsonArray *list = json_object_get_array_member(root, "routines");
		guint n = (list != NULL) ? json_array_get_length(list) : 0;

		if (n != 1 ||
		    !JSON_NODE_HOLDS_OBJECT(json_array_get_element(list, 0))) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_INVALID_ARGUMENT,
			                    "the file must hold exactly one routine");
			return FALSE;
		}

		root = json_array_get_object_element(list, 0);
	}

	members = json_object_get_members(root);

	for (l = members; l != NULL; l = l->next) {
		const gchar *key = l->data;

		if (!apply_member(payload, key,
		                  json_object_get_member(root, key), error)) {
			g_list_free(members);
			return FALSE;
		}
	}

	g_list_free(members);

	return TRUE;
}

static gboolean
check_duration_key(JsonObject *payload, const gchar *key, GError **error)
{
	gint64 seconds = 0;
	const gchar *text;

	if (!json_object_has_member(payload, key))
		return TRUE;

	if (json_node_get_value_type(json_object_get_member(payload, key)) !=
	    G_TYPE_STRING) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s must be a duration (30s, 5m, 1h, 2d)", key);
		return FALSE;
	}

	text = json_object_get_string_member(payload, key);

	if (!clawt_condition_parse_duration(text, &seconds, error))
		return FALSE;

	return TRUE;
}

static const gchar *string_member(JsonObject *object, const gchar *key);

/*
 * FALSE, with a refusal naming @key, when @key is there and is not text
 * -- a number or a list a file gave it.  Absent is not this function's
 * business.
 */
static gboolean
text_member_present(JsonObject *payload, const gchar *key, GError **error)
{
	if (!json_object_has_member(payload, key) ||
	    string_member(payload, key) != NULL)
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
	            "the routine's %s must be text; quote it in the file "
	            "(%s: \"...\")", key, key);
	return FALSE;
}

static gboolean
finish_change(JsonObject *payload, gboolean adding, GError **error)
{
	const gchar *kind = NULL;
	const gchar *fire = NULL;
	gboolean has_when;
	gint year = 0;
	gint month = 0;
	gint day = 0;

	has_when = json_object_has_member(payload, "when");

	if (json_object_has_member(payload, "kind")) {
		if (json_node_get_value_type(json_object_get_member(payload,
		                                                    "kind")) !=
		    G_TYPE_STRING) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_INVALID_ARGUMENT,
			                    "kind is simple or conditional");
			return FALSE;
		}

		kind = json_object_get_string_member(payload, "kind");
	}

	if (kind != NULL &&
	    g_strcmp0(kind, "simple") != 0 &&
	    g_strcmp0(kind, "conditional") != 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "kind is simple or conditional");
		return FALSE;
	}

	if (g_strcmp0(kind, "simple") == 0 && has_when) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a simple routine cannot have when");
		return FALSE;
	}

	if (has_when && g_strcmp0(kind, "conditional") != 0) {
		json_object_set_string_member(payload, "kind", "conditional");
		kind = "conditional";
	}

	if (adding && g_strcmp0(kind, "conditional") == 0 && !has_when) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a conditional routine needs when");
		return FALSE;
	}

	if (!check_duration_key(payload, "every", error) ||
	    !check_duration_key(payload, "cooldown", error))
		return FALSE;

	if (json_object_has_member(payload, "expires")) {
		const gchar *expires;

		if (json_node_get_value_type(json_object_get_member(payload,
		                                                    "expires")) !=
		    G_TYPE_STRING) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_INVALID_ARGUMENT,
			                    "expires is a date, YYYY-MM-DD");
			return FALSE;
		}

		expires = json_object_get_string_member(payload, "expires");

		if (!clawt_condition_parse_date(expires, &year, &month, &day, error))
			return FALSE;
	}

	if (json_object_has_member(payload, "fire")) {
		if (json_node_get_value_type(json_object_get_member(payload,
		                                                    "fire")) !=
		    G_TYPE_STRING) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_INVALID_ARGUMENT,
			                    "fire is on_change or while_true");
			return FALSE;
		}

		fire = json_object_get_string_member(payload, "fire");

		if (g_strcmp0(fire, "on_change") != 0 &&
		    g_strcmp0(fire, "while_true") != 0) {
			g_set_error_literal(error, CLAWT_ERROR,
			                    CLAWT_ERROR_INVALID_ARGUMENT,
			                    "fire is on_change or while_true");
			return FALSE;
		}
	}

	/*
	 * Read as text, never as whatever the file made it (VENTURE #829):
	 * `id: 2024` in a routine file is a YAML integer, and
	 * json_object_get_string_member() answers NULL for one -- which
	 * the check then indexed, and the CLI died.  Named, so it can be
	 * quoted.
	 */
	if (!text_member_present(payload, "id", error))
		return FALSE;

	if (string_member(payload, "id") == NULL ||
	    string_member(payload, "id")[0] == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "a routine needs an id");
		return FALSE;
	}

	if (!text_member_present(payload, "agent", error))
		return FALSE;

	if (adding &&
	    (string_member(payload, "agent") == NULL ||
	     string_member(payload, "agent")[0] == '\0')) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "routine add needs an agent");
		return FALSE;
	}

	return TRUE;
}

static gint
asked(gint argc, gchar **argv)
{
	gint i;

	for (i = 0; i < argc; i++) {
		if (g_strcmp0(argv[i], "--help") == 0 || g_strcmp0(argv[i], "-h") == 0)
			return CLAWT_CLI_ROUTINE_HELP;

		if (g_strcmp0(argv[i], "--license") == 0)
			return CLAWT_CLI_ROUTINE_LICENSE;
	}

	return CLAWT_CLI_ROUTINE_OK;
}

gint
clawt_cli_routine_change_payload(gint          argc,
                                 gchar       **argv,
                                 JsonNode    **out_payload,
                                 const gchar **out_method,
                                 GError      **error)
{
	g_autofree gchar *agent = NULL;
	g_autofree gchar *every = NULL;
	g_autofree gchar *when_text = NULL;
	g_autofree gchar *instructions = NULL;
	g_autofree gchar *fire = NULL;
	g_autofree gchar *cooldown = NULL;
	g_autofree gchar *expires = NULL;
	g_autofree gchar *file = NULL;
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(JsonObject) payload = NULL;
	g_autoptr(GPtrArray) owned = NULL;
	g_autofree gchar **parse_argv = NULL;
	gboolean adding;
	gboolean conditional = FALSE;
	gboolean once = FALSE;
	gboolean license = FALSE;
	gint max_runs = -1;
	gint parse_argc;
	gint asked_for;
	gint i;
	gint n;
	GOptionEntry storage[13];
	const gchar *positional_id = NULL;
	const gchar *positional_agent = NULL;

	g_return_val_if_fail(out_payload != NULL, -1);
	g_return_val_if_fail(out_method != NULL, -1);

	asked_for = asked(argc, argv);

	if (asked_for != CLAWT_CLI_ROUTINE_OK)
		return asked_for;

	if (argc < 3 ||
	    (g_strcmp0(argv[2], "add") != 0 && g_strcmp0(argv[2], "set") != 0)) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "routine add or routine set");
		return -1;
	}

	adding = g_strcmp0(argv[2], "add") == 0;
	context = change_context(storage, &agent, &every, &when_text,
	                         &instructions, &fire, &cooldown, &expires,
	                         &file, &max_runs, &conditional, &once,
	                         &license);

	/*
	 * Copies, not the caller's argv: parse permutes, and the caller's
	 * strings may be literals. The copies live in @owned until return.
	 */
	owned = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(owned, g_strdup("clawtilla"));

	for (i = 3; i < argc; i++)
		g_ptr_array_add(owned, g_strdup(argv[i]));

	parse_argv = g_new0(gchar *, owned->len + 1);

	for (n = 0; n < (gint)owned->len; n++)
		parse_argv[n] = g_ptr_array_index(owned, (guint)n);

	parse_argc = (gint)owned->len;

	if (!g_option_context_parse(context, &parse_argc, &parse_argv, error))
		return -1;

	if (license)
		return CLAWT_CLI_ROUTINE_LICENSE;

	payload = json_object_new();

	if (file != NULL && !load_routine_file(payload, file, error))
		return -1;

	/* Leftovers: the id, an agent on add, and key=value. Options are gone. */
	for (i = 1; i < parse_argc; i++) {
		g_auto(GStrv) parts = NULL;
		const gchar *arg = parse_argv[i];

		if (strchr(arg, '=') == NULL) {
			if (positional_id == NULL)
				positional_id = arg;
			else if (adding && positional_agent == NULL)
				positional_agent = arg;
			else {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				            "'%s' is not key=value", arg);
				return -1;
			}

			continue;
		}

		parts = g_strsplit(arg, "=", 2);

		if (parts[0] == NULL || parts[0][0] == '\0' || parts[1] == NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "'%s' is not key=value", arg);
			return -1;
		}

		if (!apply_text_member(payload, parts[0], parts[1], error))
			return -1;
	}

	if (instructions != NULL)
		json_object_set_string_member(payload, "instructions", instructions);

	if (every != NULL)
		json_object_set_string_member(payload, "every", every);

	if (fire != NULL)
		json_object_set_string_member(payload, "fire", fire);

	if (cooldown != NULL)
		json_object_set_string_member(payload, "cooldown", cooldown);

	if (expires != NULL)
		json_object_set_string_member(payload, "expires", expires);

	if (max_runs >= 0)
		json_object_set_int_member(payload, "max_runs_per_day", max_runs);

	if (once)
		json_object_set_boolean_member(payload, "once", TRUE);

	if (conditional)
		json_object_set_string_member(payload, "kind", "conditional");

	if (when_text != NULL && !set_when_text(payload, when_text, error))
		return -1;

	if (positional_id != NULL)
		json_object_set_string_member(payload, "id", positional_id);

	if (adding && agent == NULL && positional_agent != NULL)
		json_object_set_string_member(payload, "agent", positional_agent);

	if (agent != NULL)
		json_object_set_string_member(payload, "agent", agent);

	if (!finish_change(payload, adding, error))
		return -1;

	*out_method = adding ? "routine.add" : "routine.update";
	*out_payload = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(*out_payload, payload);

	return CLAWT_CLI_ROUTINE_OK;
}

static gboolean
parse_limit(const gchar *text, gint64 *limit, GError **error)
{
	gchar *end = NULL;
	gint64 value;

	value = g_ascii_strtoll(text, &end, 10);

	if (end == text || *end != '\0') {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "'%s' is not a limit", text);
		return FALSE;
	}

	if (value < 0) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "limit cannot be negative");
		return FALSE;
	}

	*limit = value;

	return TRUE;
}

gboolean
clawt_cli_routine_history_payload(gint       argc,
                                  gchar    **argv,
                                  JsonNode **out_payload,
                                  GError   **error)
{
	g_autoptr(JsonBuilder) builder = NULL;
	const gchar *id = NULL;
	gint64 limit = -1;
	gint i;

	g_return_val_if_fail(out_payload != NULL, FALSE);

	for (i = 3; i < argc; i++) {
		const gchar *arg = argv[i];

		if (g_strcmp0(arg, "--limit") == 0) {
			if (i + 1 >= argc) {
				g_set_error_literal(error, CLAWT_ERROR,
				                    CLAWT_ERROR_INVALID_ARGUMENT,
				                    "--limit needs a number");
				return FALSE;
			}

			i++;

			if (!parse_limit(argv[i], &limit, error))
				return FALSE;
		} else if (g_str_has_prefix(arg, "--limit=")) {
			if (!parse_limit(arg + strlen("--limit="), &limit, error))
				return FALSE;
		} else if (g_str_has_prefix(arg, "-")) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "unknown option '%s'", arg);
			return FALSE;
		} else if (id == NULL) {
			id = arg;
		} else {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "routine history takes one id");
			return FALSE;
		}
	}

	if (id == NULL || id[0] == '\0') {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		                    "Usage: clawtilla routine history <id> [--limit N]");
		return FALSE;
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "id");
	json_builder_add_string_value(builder, id);

	/* 0 and absent both mean the checks the daemon keeps. */
	if (limit > 0) {
		json_builder_set_member_name(builder, "limit");
		json_builder_add_int_value(builder, limit);
	}

	json_builder_end_object(builder);
	*out_payload = json_builder_get_root(builder);

	return TRUE;
}

static const gchar *
string_member(JsonObject *object, const gchar *key)
{
	if (object == NULL || !json_object_has_member(object, key))
		return NULL;

	if (json_node_get_value_type(json_object_get_member(object, key)) !=
	    G_TYPE_STRING)
		return NULL;

	return json_object_get_string_member(object, key);
}

static gboolean
bool_member(JsonObject *object, const gchar *key, gboolean fallback)
{
	if (object == NULL || !json_object_has_member(object, key))
		return fallback;

	if (json_node_get_value_type(json_object_get_member(object, key)) !=
	    G_TYPE_BOOLEAN)
		return fallback;

	return json_object_get_boolean_member(object, key);
}

static gchar *
format_us(JsonObject *object, const gchar *key)
{
	GDateTime *local;
	gint64 at;

	if (object == NULL || !json_object_has_member(object, key))
		return g_strdup("?");

	if (json_node_get_value_type(json_object_get_member(object, key)) !=
	    G_TYPE_INT64)
		return g_strdup("?");

	at = json_object_get_int_member(object, key);
	local = g_date_time_new_from_unix_local(at / G_USEC_PER_SEC);

	if (local == NULL)
		return g_strdup("?");

	{
		gchar *text = g_date_time_format(local, "%a %d %b %H:%M");

		g_date_time_unref(local);

		return (text != NULL) ? text : g_strdup("?");
	}
}

static gchar *
scalar_text(JsonNode *node)
{
	gchar *text = NULL;
	gchar *p;

	if (node == NULL)
		return g_strdup("");

	if (JSON_NODE_HOLDS_VALUE(node)) {
		if (json_node_get_value_type(node) == G_TYPE_STRING)
			text = g_strdup(json_node_get_string(node));
		else if (json_node_get_value_type(node) == G_TYPE_BOOLEAN)
			text = g_strdup(json_node_get_boolean(node) ? "true" : "false");
		else if (json_node_get_value_type(node) == G_TYPE_INT64)
			text = g_strdup_printf("%" G_GINT64_FORMAT,
			                       json_node_get_int(node));
		else if (json_node_get_value_type(node) == G_TYPE_DOUBLE)
			text = clawt_number_to_text(json_node_get_double(node));
	}

	if (text == NULL) {
		g_autoptr(JsonGenerator) generator = json_generator_new();

		json_generator_set_root(generator, node);
		text = json_generator_to_data(generator, NULL);
	}

	if (text == NULL)
		text = g_strdup("");

	for (p = text; *p != '\0'; p++) {
		if (*p == '\n' || *p == '\r' || *p == '\t')
			*p = ' ';
	}

	if (strlen(text) > CLAWT_CLI_VALUE_CAP) {
		g_autofree gchar *head = clawt_utf8_cap(text,
		                                        CLAWT_CLI_VALUE_CAP - 3);

		g_free(text);
		text = g_strconcat(head, "...", NULL);
	}

	return text;
}

static void
append_value(GString *out, JsonNode *node)
{
	JsonObject *value;
	GList *members;
	GList *l;

	if (node == NULL)
		return;

	if (!JSON_NODE_HOLDS_OBJECT(node)) {
		g_autofree gchar *text = scalar_text(node);

		g_string_append_printf(out, "  %s", text);
		return;
	}

	value = json_node_get_object(node);
	members = json_object_get_members(value);

	for (l = members; l != NULL; l = l->next) {
		g_autofree gchar *text = NULL;

		text = scalar_text(json_object_get_member(value, l->data));
		g_string_append_printf(out, "  %s=%s", (const gchar *)l->data, text);
	}

	g_list_free(members);
}

static void
append_leaves(GString *out, JsonObject *check)
{
	JsonArray *leaves;
	guint i;

	if (check == NULL || !json_object_has_member(check, "leaves"))
		return;

	if (!JSON_NODE_HOLDS_ARRAY(json_object_get_member(check, "leaves")))
		return;

	leaves = json_object_get_array_member(check, "leaves");

	for (i = 0; i < json_array_get_length(leaves); i++) {
		JsonObject *leaf;
		const gchar *error;

		if (!JSON_NODE_HOLDS_OBJECT(json_array_get_element(leaves, i)))
			continue;

		leaf = json_array_get_object_element(leaves, i);
		g_string_append_printf(out, "  %s  %s  %s",
		                       string_member(leaf, "path") != NULL
		                           ? string_member(leaf, "path") : "?",
		                       string_member(leaf, "kind") != NULL
		                           ? string_member(leaf, "kind") : "?",
		                       string_member(leaf, "result") != NULL
		                           ? string_member(leaf, "result") : "?");

		if (json_object_has_member(leaf, "value"))
			append_value(out, json_object_get_member(leaf, "value"));

		error = string_member(leaf, "error");

		if (error != NULL)
			g_string_append_printf(out, "  error=%s", error);

		g_string_append_c(out, '\n');
	}
}

gchar *
clawt_cli_routine_format_test(JsonObject *reply)
{
	GString *out = g_string_new(NULL);
	const gchar *result;
	const gchar *problem;
	gboolean fired;

	result = string_member(reply, "result");
	problem = string_member(reply, "error");
	fired = bool_member(reply, "fired", FALSE);

	g_string_append_printf(out, "result: %s\n",
	                       result != NULL ? result : "?");

	if (problem != NULL)
		g_string_append_printf(out, "error: %s\n", problem);

	g_string_append_printf(out, "fired: %s\n", fired ? "true" : "false");

	if (!fired)
		g_string_append(out, "woke nobody\n");

	append_leaves(out, reply);

	return g_string_free(out, FALSE);
}

gchar *
clawt_cli_routine_format_history(JsonObject *reply)
{
	GString *out = g_string_new(NULL);
	JsonArray *checks;
	guint i;

	checks = (reply != NULL && json_object_has_member(reply, "checks") &&
	          JSON_NODE_HOLDS_ARRAY(json_object_get_member(reply, "checks")))
	    ? json_object_get_array_member(reply, "checks") : NULL;

	if (checks == NULL || json_array_get_length(checks) == 0) {
		g_string_append(out, "no checks\n");
		return g_string_free(out, FALSE);
	}

	for (i = 0; i < json_array_get_length(checks); i++) {
		JsonObject *check;
		g_autofree gchar *when = NULL;
		const gchar *result;
		const gchar *suppress;
		gboolean fired;

		if (!JSON_NODE_HOLDS_OBJECT(json_array_get_element(checks, i)))
			continue;

		check = json_array_get_object_element(checks, i);
		when = format_us(check, "at");
		result = string_member(check, "result");
		suppress = string_member(check, "suppress");
		fired = bool_member(check, "fired", FALSE);

		g_string_append_printf(out, "%s  %s", when,
		                       result != NULL ? result : "?");

		if (fired)
			g_string_append(out, "  fired");
		else if (suppress != NULL)
			g_string_append_printf(out, "  suppress: %s", suppress);

		g_string_append_c(out, '\n');
		append_leaves(out, check);
	}

	return g_string_free(out, FALSE);
}

gchar *
clawt_cli_routine_format_list_check(JsonObject *history)
{
	JsonArray *checks;
	JsonObject *newest = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *fire = NULL;
	g_autofree gchar *mark = NULL;
	const gchar *result;
	const gchar *suppress;
	guint i;
	guint n;

	checks = (history != NULL && json_object_has_member(history, "checks") &&
	          JSON_NODE_HOLDS_ARRAY(json_object_get_member(history, "checks")))
	    ? json_object_get_array_member(history, "checks") : NULL;
	n = (checks != NULL) ? json_array_get_length(checks) : 0;

	if (n == 0)
		return g_strdup("  check never  fire never\n");

	for (i = n; i > 0; i--) {
		JsonObject *check;

		if (!JSON_NODE_HOLDS_OBJECT(json_array_get_element(checks, i - 1)))
			continue;

		check = json_array_get_object_element(checks, i - 1);

		if (newest == NULL)
			newest = check;

		if (fire == NULL && bool_member(check, "fired", FALSE))
			fire = format_us(check, "at");
	}

	if (newest == NULL)
		return g_strdup("  check never  fire never\n");

	when = format_us(newest, "at");
	result = string_member(newest, "result");
	suppress = string_member(newest, "suppress");

	if (suppress != NULL)
		mark = g_strdup_printf("%s (%s)",
		                       result != NULL ? result : "?", suppress);
	else
		mark = g_strdup(result != NULL ? result : "?");

	if (fire == NULL)
		fire = g_strdup("never");

	return g_strdup_printf("  check %s %s  fire %s\n", when, mark, fire);
}
