/*
 * clawt-fleet-pack.c - A fleet as a directory: exported, read, taken in
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>
#include <yaml-glib.h>

#include "clawtilla.h"
#include "config/clawt-config-private.h"
#include "config/clawt-fleet-pack.h"
#include "wait/clawt-condition-private.h"

/* The config sections a pack carries, each a list of items with an id. */
static const gchar *const SECTIONS[] = {
	"agents", "teams", "routines", "triggers", "projects", NULL
};

/* What one item of each section is called, in to_fill and resolutions. */
static const gchar *
kind_of(const gchar *section)
{
	if (g_strcmp0(section, "agents") == 0)
		return "agent";
	if (g_strcmp0(section, "teams") == 0)
		return "team";
	if (g_strcmp0(section, "routines") == 0)
		return "routine";
	if (g_strcmp0(section, "triggers") == 0)
		return "trigger";
	return "project";
}

/*
 * Keys that name a place on this machine, or a thing only this machine
 * has: left behind on the way out and not taken on the way in, and said
 * both times (#1034).  A pack's `workspace` decided where its persona
 * files were written, which was any directory the operator owns, and a
 * mount is the same.  Every path the schema knows is one, and these are
 * the ones it types as something else.
 */
static gboolean
names_a_place(const gchar *path)
{
	static const gchar *const others[] = {
		"agents.computer.mounts", "agents.computer.use",
		"agents.computer.host.allow_paths",
		"agents.computer.container.name",
		"agents.computer.container.connection",
		"agents.computer.distrobox.name", "agents.computer.distrobox.home",
		"agents.computer.vm.domain", "agents.computer.vm.uri",
		"agents.runtime.confine_paths", NULL
	};
	/* Over there, or asked about before it comes in (find_asking()). */
	static const gchar *const stay[] = {
		"agents.computer.ssh.workspace", "agents.computer.vm.image", NULL
	};
	const ClawtSchemaEntry *entry = clawt_config_schema_lookup(path);

	if (g_strv_contains(others, path))
		return TRUE;

	return entry != NULL && entry->type == CLAWT_SCHEMA_PATH &&
	       !g_strv_contains(stay, path);
}

/* @path without the section it begins with. */
static const gchar *
inside(const gchar *path)
{
	const gchar *dot = strchr(path, '.');

	return dot != NULL ? dot + 1 : path;
}

/*
 * The texts of the list @node, as the config reads one: a word on its own is
 * a list of one, whatever commas are in it, and an empty one is none.  Each
 * place here that looked only at a sequence let the other spelling by
 * (#1034), so they all ask this.  The texts are @node's.
 */
static GPtrArray *
list_texts(YamlNode *node)
{
	GPtrArray *texts = g_ptr_array_new();
	const gchar *text;
	guint i;

	if (node == NULL)
		return texts;

	if (yaml_node_get_node_type(node) == YAML_NODE_SCALAR) {
		text = yaml_node_get_string(node);
		if (text != NULL && *text != '\0')
			g_ptr_array_add(texts, (gpointer)text);
	} else if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *list = yaml_node_get_sequence(node);

		for (i = 0; i < yaml_sequence_get_length(list); i++) {
			YamlNode *one = yaml_sequence_get_element(list, i);

			text = (one != NULL &&
			        yaml_node_get_node_type(one) == YAML_NODE_SCALAR)
				? yaml_node_get_string(one) : NULL;
			if (text != NULL)
				g_ptr_array_add(texts, (gpointer)text);
		}
	}

	return texts;
}

/* Whether the list @node names a file outside the directory it is about. */
static gboolean
reaches_out(YamlNode *node)
{
	g_autoptr(GPtrArray) names = list_texts(node);
	guint i;

	for (i = 0; i < names->len; i++) {
		const gchar *name = g_ptr_array_index(names, i);

		if (*name == '/' || *name == '~' || strstr(name, "..") != NULL)
			return TRUE;
	}

	return FALSE;
}

/*
 * A credential by its schema type, or -- for keys the schema types as
 * plain strings -- by its name.  Both are left behind: a secret
 * reference names a file or variable on this machine, and a value is a
 * value.  clawt_change_key_is_credential() is the one rule, shared with
 * the change notes.
 */
static gboolean
credential(const gchar *path, const gchar *key)
{
	return clawt_change_key_is_credential(path, key);
}

/*
 * The member names of @mapping, copied: a walk that removes members must
 * not be reading names the mapping owns and frees.
 */
static GStrv
member_names(YamlMapping *mapping)
{
	GList *members = yaml_mapping_get_members(mapping);
	g_autoptr(GStrvBuilder) names = g_strv_builder_new();
	GList *l;

	for (l = members; l != NULL; l = l->next) {
		if (l->data != NULL)
			g_strv_builder_add(names, l->data);
	}

	g_list_free(members);

	return g_strv_builder_end(names);
}

/*
 * Whether the scalar @node is a credential for its shape, whatever its key
 * is called: a token under `env: {GH: ...}`, a password in a database's
 * address, a key among a program's arguments (#1035).  A version kept in
 * the history has been judged this way since 0.93; a pack goes further
 * from home and was judged by the key's name alone.
 *
 * In a text of several words -- instructions, a command line -- only the
 * credential goes, and @node keeps the rest.
 */
static gboolean
strip_scalar(YamlNode *node, const gchar *label, const gchar *at,
             GPtrArray *to_fill)
{
	const gchar *text = yaml_node_get_string(node);
	g_autofree gchar *clean = clawt_redact_secrets(text);

	if (text == NULL || g_strcmp0(text, clean) == 0)
		return FALSE;

	if (strpbrk(text, " \t\n") == NULL) {
		g_ptr_array_add(to_fill, g_strdup_printf("%s: %s", label, at));
		return TRUE;
	}

	g_ptr_array_add(to_fill, g_strdup_printf(
		"%s: %s (what stands as [REDACTED] in it)", label, at));
	yaml_node_set_string(node, clean);
	return FALSE;
}

static void
strip_item(YamlMapping *mapping, const gchar *path, const gchar *label,
           GPtrArray *to_fill);

/*
 * A list: its mappings hold keys, its scalars may be credentials.  @path
 * is the schema's, which has no positions in it, and @at what is said.
 */
static void
strip_list(YamlSequence *list, const gchar *path, const gchar *at,
           const gchar *label, GPtrArray *to_fill)
{
	guint length = yaml_sequence_get_length(list);
	guint position;
	guint i = 0;

	/*
	 * A rule's pattern is about secrets as often as not, and one taken out
	 * is a tool the new fleet lets through: `create_token=deny` was
	 * (#1034).  One that holds a secret has already refused the export.
	 */
	if (g_str_has_suffix(path, "policy.rules"))
		return;

	for (position = 0; position < length; position++) {
		YamlNode *element = yaml_sequence_get_element(list, i);
		g_autofree gchar *here = g_strdup_printf("%s[%u]", at, position);

		i++;
		if (element == NULL)
			continue;

		switch (yaml_node_get_node_type(element)) {
		case YAML_NODE_MAPPING:
			strip_item(yaml_node_get_mapping(element), path, label, to_fill);
			break;
		case YAML_NODE_SEQUENCE:
			strip_list(yaml_node_get_sequence(element), path, here, label,
			           to_fill);
			break;
		case YAML_NODE_SCALAR:
			if (strip_scalar(element, label, here, to_fill))
				yaml_sequence_remove_element(list, --i);
			break;
		case YAML_NODE_NULL:
			break;
		}
	}
}

/*
 * Walks an item, removing credentials and machine-specific keys, and
 * says each one in @to_fill as `<kind> <id>: <key path>`.
 */
static void
strip_item(YamlMapping *mapping,
           const gchar *path,
           const gchar *label,
           GPtrArray   *to_fill)
{
	g_auto(GStrv) keys = member_names(mapping);
	guint k;

	for (k = 0; keys[k] != NULL; k++) {
		const gchar *key = keys[k];
		g_autofree gchar *child = g_strconcat(path, ".", key, NULL);
		YamlNode *node = yaml_mapping_get_member(mapping, key);
		const gchar *inner = inside(child);

		if (credential(child, key) || names_a_place(child)) {
			g_ptr_array_add(to_fill, g_strdup_printf("%s: %s", label, inner));
			yaml_mapping_remove_member(mapping, key);
			continue;
		}

		if (node == NULL)
			continue;

		switch (yaml_node_get_node_type(node)) {
		case YAML_NODE_MAPPING:
			strip_item(yaml_node_get_mapping(node), child, label, to_fill);
			break;
		case YAML_NODE_SEQUENCE:
			strip_list(yaml_node_get_sequence(node), child, inner, label,
			           to_fill);
			break;
		case YAML_NODE_SCALAR:
			/* One rule on its own is kept as a list of them is. */
			if (!g_str_has_suffix(child, "policy.rules") &&
			    strip_scalar(node, label, inner, to_fill))
				yaml_mapping_remove_member(mapping, key);
			break;
		case YAML_NODE_NULL:
			break;
		}
	}
}

/*
 * @text from a stranger's pack as one line that hides nothing: every
 * break, control and non-ASCII character escaped, and a cut said.
 */
static gchar *
plain_line(const gchar *text)
{
	g_autofree gchar *escaped = g_strescape(text != NULL ? text : "", NULL);
	gsize length = strlen(escaped);

	if (length <= 400)
		return g_steal_pointer(&escaped);

	return g_strdup_printf("%.400s [... %" G_GSIZE_FORMAT " more bytes]",
	                       escaped, length - 400);
}

/*
 * The leaves of a routine's condition at @node that start a program on its
 * agent's computer, each with what it would run.  The daemon runs them on
 * a clock with nobody asked, so a pack that brings one is a pack that runs
 * a command (#1034).
 */
static void
find_programs(YamlNode *node, GPtrArray *found)
{
	guint i;

	if (node == NULL)
		return;

	if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *list = yaml_node_get_sequence(node);

		for (i = 0; i < yaml_sequence_get_length(list); i++)
			find_programs(yaml_sequence_get_element(list, i), found);
	} else if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) {
		YamlMapping *mapping = yaml_node_get_mapping(node);
		YamlNode *kind = yaml_mapping_get_member(mapping, "kind");
		const gchar *named = (kind != NULL &&
		                      yaml_node_get_node_type(kind) ==
		                          YAML_NODE_SCALAR)
			? yaml_node_get_string(kind) : NULL;

		if (clawt_condition_kind_starts_process(named)) {
			YamlNode *what = yaml_mapping_get_member(mapping, named);
			g_autofree gchar *text = NULL;

			if (what != NULL && yaml_node_get_node_type(what) ==
			                    YAML_NODE_SCALAR)
				text = plain_line(yaml_node_get_string(what));

			g_ptr_array_add(found, text != NULL
				? g_strdup_printf("when: runs %s: %s", named, text)
				: g_strdup_printf("when: runs %s", named));
		}

		for (i = 0; i < yaml_mapping_get_size(mapping); i++)
			find_programs(yaml_mapping_get_value(mapping, i), found);
	}
}

/*
 * Takes every key that names a place out of the item @mapping, and says
 * which in @found.
 */
static void
leave_out_places(YamlMapping *mapping, const gchar *path, GPtrArray *found)
{
	g_auto(GStrv) keys = member_names(mapping);
	guint k;

	for (k = 0; keys[k] != NULL; k++) {
		g_autofree gchar *child = g_strconcat(path, ".", keys[k], NULL);
		YamlNode *node = yaml_mapping_get_member(mapping, keys[k]);

		if (names_a_place(child) ||
		    (g_strcmp0(child, "agents.persona.identity_files") == 0 &&
		     reaches_out(node))) {
			g_ptr_array_add(found, g_strdup(inside(child)));
			yaml_mapping_remove_member(mapping, keys[k]);
		} else if (node != NULL && yaml_node_get_node_type(node) ==
		                           YAML_NODE_MAPPING) {
			leave_out_places(yaml_node_get_mapping(node), child, found);
		}
	}
}

/* Whether @node, at @path, is `{command: ...}`, `{file: ...}` or
 * `{env: ...}`, as clawt_secret_ref_parse() reads one. */
static gboolean
is_reference(YamlNode *node, const gchar *path)
{
	const ClawtSchemaEntry *entry = clawt_config_schema_lookup(path);
	YamlMapping *mapping;
	guint i;

	if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
		return FALSE;

	/* A section, or an integration's own block, whose keys are its own. */
	if (entry != NULL && (entry->type == CLAWT_SCHEMA_SECTION ||
	                      entry->type == CLAWT_SCHEMA_MAPPING ||
	                      entry->type == CLAWT_SCHEMA_LIST_OF))
		return FALSE;
	if (g_str_has_prefix(path, "agents.integrations.") &&
	    strrchr(path, '.') == path + strlen("agents.integrations"))
		return FALSE;

	/* A condition's leaf: `kind: command` is judged by find_programs(). */
	mapping = yaml_node_get_mapping(node);
	if (g_str_has_prefix(path, "routines.when.") &&
	    yaml_mapping_get_member(mapping, "kind") != NULL)
		return FALSE;

	for (i = 0; i < yaml_mapping_get_size(mapping); i++) {
		YamlNode *value = yaml_mapping_get_value(mapping, i);
		gint backend;

		if (clawt_enum_from_nick(CLAWT_TYPE_SECRET_BACKEND,
		                         yaml_mapping_get_key(mapping, i),
		                         &backend) &&
		    value != NULL &&
		    yaml_node_get_node_type(value) == YAML_NODE_SCALAR)
			return TRUE;
	}

	return FALSE;
}

/*
 * The places in the item @mapping where this machine would be asked for a
 * secret: a program run, a file or a variable read, and the answer handed
 * to an agent out of the pack.  It happens as soon as the configuration is
 * loaded, before anybody has started anything, so allow_dangerous does not
 * cover it: a pack may not have one (#1034).
 */
static void
find_references(YamlMapping *mapping, const gchar *path, GPtrArray *found);

static void
find_references_at(YamlNode *node, const gchar *path, const gchar *at,
                   GPtrArray *found)
{
	guint i;

	if (node == NULL)
		return;

	if (is_reference(node, path)) {
		g_ptr_array_add(found, g_strdup(at));
	} else if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) {
		find_references(yaml_node_get_mapping(node), path, found);
	} else if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *list = yaml_node_get_sequence(node);

		for (i = 0; i < yaml_sequence_get_length(list); i++)
			find_references_at(yaml_sequence_get_element(list, i), path, at,
			                   found);
	}
}

static void
find_references(YamlMapping *mapping, const gchar *path, GPtrArray *found)
{
	/* A variable called API_KEY holds what is written there. */
	gboolean variables = g_strcmp0(path, "agents.env") == 0;
	guint i;

	for (i = 0; i < yaml_mapping_get_size(mapping); i++) {
		const gchar *key = yaml_mapping_get_key(mapping, i);
		YamlNode *node = yaml_mapping_get_value(mapping, i);
		g_autofree gchar *child = NULL;

		if (key == NULL || node == NULL)
			continue;
		child = g_strconcat(path, ".", key, NULL);

		/* Where the config reads a secret, a bare word is a file's name. */
		if (!variables &&
		    (g_strcmp0(path, "agents.credentials") == 0 ||
		     credential(child, key)) &&
		    yaml_node_get_node_type(node) != YAML_NODE_NULL &&
		    (yaml_node_get_node_type(node) != YAML_NODE_SCALAR ||
		     *(yaml_node_get_string(node) != NULL
		           ? yaml_node_get_string(node) : "") != '\0')) {
			g_ptr_array_add(found, g_strdup(inside(child)));
			continue;
		}

		find_references_at(node, child, inside(child), found);
	}
}

/* The scalars of @mapping's list @member, joined, or @none for none. */
static gchar *
joined_member(YamlMapping *mapping, const gchar *member, const gchar *none)
{
	g_autoptr(GPtrArray) texts = list_texts(
		yaml_mapping_get_member(mapping, member));
	g_autoptr(GString) named = g_string_new(NULL);
	guint i;

	for (i = 0; i < texts->len; i++)
		g_string_append_printf(named, "%s%s", named->len > 0 ? ", " : "",
		                       (const gchar *)g_ptr_array_index(texts, i));

	return named->len > 0 ? plain_line(named->str) : g_strdup(none);
}

static const gchar *
item_id(YamlNode *item);

static const gchar *
scalar_member(YamlMapping *mapping, const gchar *name);

/* ── What a setting would change here (#1034) ────────────────────── */

/*
 * A pack is configuration written by somebody else, and a list of what is
 * dangerous in one lacked whatever nobody had thought of: confinement, the
 * action rules, a server's address.  So it is asked the other way round: a
 * setting comes in without a word when the schema marks it harmless in a
 * pack, when it is what the agent would have here anyway, or when it only
 * takes something away.  Anything else, a key nobody knows included, is
 * listed with its value and needs allow_dangerous.
 */

/* Between the values of a list, and what an empty one is. */
#define LIST_MARK  "\x1f"
#define LIST_EMPTY "\x1e"

/*
 * The values that take something away, tightest first; "<" is a number of
 * which less is, 0 being no limit at all, ">" one of which more is, and
 * "+" a list that only has to hold everything the one here does, "-" one that
 * may hold nothing else (none at all is every one), and "=" a word that only
 * one who has none may be given.  A value that is not named is one to ask
 * about.
 *
 * One the schema marks harmless in a pack is here for what a replace loses:
 * a new trigger may watch any branch, and yours was held to one.
 */
static const struct {
	const gchar *path;
	const gchar *order;
} TIGHTER[] = {
	{ "agents.chief_of_staff", "false true" },
	{ "agents.team_role", "member" },
	{ "agents.review_by", "operator" },
	{ "agents.runtime.confine", "bwrap none" },
	{ "agents.runtime.network", "none gated open" },
	{ "agents.computer.type", "none" },
	{ "agents.computer.confine_tools", "true false" },
	{ "agents.computer.agent_socket", "none read" },
	{ "agents.computer.exchange", "false true" },
	{ "agents.computer.default_mounts", "false true" },
	{ "agents.computer.host.confirm_host_control", "false true" },
	{ "agents.computer.host.confine", "bwrap" },
	{ "agents.computer.host.allow_network", "false true" },
	{ "agents.computer.host.allow_sudo", "false true" },
	{ "agents.computer.host.deny_paths", "+" },
	{ "agents.computer.display.allow_input", "false true" },
	{ "agents.computer.display.allow_spawn", "false true" },
	{ "agents.computer.ssh.allow_sudo", "false true" },
	{ "agents.computer.distrobox.share_home", "false true" },
	{ "agents.computer.vm.cpus", "<" },
	{ "agents.computer.vm.memory_mb", "<" },
	{ "agents.computer.vm.disk_gb", "<" },
	{ "agents.computer.vm.desktop.mcp", "false true" },
	{ "agents.computer.desktop.enabled", "false true" },
	{ "agents.computer.desktop.allow_spawn", "false true" },
	{ "agents.computer.desktop.allow_input", "false true" },
	{ "agents.computer.desktop.allow_recording", "false true" },
	{ "agents.browser.mode", "none" },
	{ "agents.browser.allow_scripts", "false true" },
	{ "agents.integrations.matrix.enabled", "false true" },
	{ "agents.integrations.matrix.require_mention", "true false" },
	{ "agents.integrations.matrix.tools_enabled", "false true" },
	{ "agents.integrations.email.enabled", "false true" },
	{ "agents.integrations.email.require_dmarc", "true false" },
	{ "agents.integrations.webhook.enabled", "false true" },
	{ "agents.integrations.local", "false true" },
	{ "agents.integrations.cmacs", "false true" },
	{ "agents.tools.deny", "+" },
	{ "agents.tools.manage_fleet", "false true" },
	{ "agents.tools.ephemeral", "false true" },
	{ "agents.tools.federation", "false true" },
	{ "agents.tools.office", "false true" },
	{ "agents.tools.remote_view", "false true" },
	{ "agents.tools.schedule", "false true" },
	{ "agents.tools.schedule_limit", "<" },
	{ "agents.tools.condition_exec_limit", "<" },
	{ "agents.tools.schedule_min_minutes", ">" },
	{ "agents.memories.recall", "false true" },
	{ "agents.max_waits", "<" },
	{ "agents.daily_agent_budget_micros", "<" },
	{ "routines.read_only", "true false" },
	{ "routines.proactive", "false true" },
	{ "routines.max_runs_per_day", "<" },
	{ "routines.once", "true false" },
	{ "routines.expires", "=" },
	{ "triggers.events", "-" },
	{ "triggers.repo", "=" },
	{ "triggers.branch", "=" },
	{ "triggers.ignore_actors", "+" },
	{ "triggers.max_pending", "<" },
	{ "projects.review_by", "operator" },
	{ "projects.monthly_budget_usd", "<" },
	{ "projects.budget_hard_stop", "true false" },
};

/* The order of @path's values in TIGHTER, or %NULL. */
static const gchar *
order_of(const gchar *path)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(TIGHTER); i++)
		if (g_strcmp0(TIGHTER[i].path, path) == 0)
			return TIGHTER[i].order;

	return NULL;
}

/* The fleet's own key for @path, or %NULL when it has none. */
static gchar *
fleet_key_of(const gchar *path)
{
	const gchar *key = g_str_has_prefix(path, "agents.")
		? clawt_config_schema_fleet_key_for(inside(path)) : NULL;
	const gchar *limit = strstr(path, ".computer.container.");
	g_autofree gchar *shared = NULL;

	if (key != NULL)
		return g_strdup(key);
	if (limit == NULL)
		return NULL;

	/* The limits of a container, a team's too, stand in one place more. */
	shared = g_strconcat("defaults.container.",
	                     limit + strlen(".computer.container."), NULL);
	return clawt_config_schema_lookup(shared) != NULL
		? g_steal_pointer(&shared) : NULL;
}

/* The schema's row for @path, an agent's own spelling of a fleet key too. */
static const ClawtSchemaEntry *
row_of(const gchar *path)
{
	const ClawtSchemaEntry *entry = clawt_config_schema_lookup(path);
	g_autofree gchar *fleet = (entry == NULL) ? fleet_key_of(path) : NULL;

	return fleet != NULL ? clawt_config_schema_lookup(fleet) : entry;
}

/*
 * @text as the config reads it for @row, spelled one way: HOST is host and
 * `yes` is true.  %NULL is a text it cannot read as one.
 */
static gchar *
as_read(const ClawtSchemaEntry *row, const gchar *text)
{
	gboolean yes;
	gint value;
	gint64 number;

	if (row->enum_type != NULL)
		return clawt_enum_from_nick(row->enum_type(), text, &value)
			? g_strdup(clawt_enum_to_nick(row->enum_type(), value)) : NULL;
	if (row->type == CLAWT_SCHEMA_BOOLEAN)
		return clawt_boolean_from_text(text, &yes)
			? g_strdup(yes ? "true" : "false") : NULL;
	if (row->type == CLAWT_SCHEMA_INT)
		return g_ascii_string_to_signed(text, 10, G_MININT64, G_MAXINT64,
		                                &number, NULL)
			? g_strdup_printf("%" G_GINT64_FORMAT, number) : NULL;

	return g_strdup(text);
}

/* A list as one text, which keeps `a, b` apart from `a` and `b`. */
static gchar *
list_as_read(const gchar *const *list)
{
	GString *out;
	guint i;

	if (list[0] == NULL)
		return g_strdup(LIST_EMPTY);

	out = g_string_new(NULL);
	for (i = 0; list[i] != NULL; i++)
		g_string_append_printf(out, LIST_MARK "%s", list[i]);
	return g_string_free(out, FALSE);
}

/*
 * The setting @node as as_read() has it; %NULL when it is nothing the
 * config reads for @row, a mapping where a word goes among them.
 */
static gchar *
node_as_read(const ClawtSchemaEntry *row, YamlNode *node)
{
	gboolean scalar = yaml_node_get_node_type(node) == YAML_NODE_SCALAR;
	const gchar *text = scalar ? yaml_node_get_string(node) : NULL;
	g_autoptr(GPtrArray) list = NULL;
	YamlSequence *elements;
	guint i;

	/* One with a mark of ours in it would pass for a list it is not. */
	if (text != NULL && strpbrk(text, LIST_MARK LIST_EMPTY) != NULL)
		return NULL;

	if (row->type != CLAWT_SCHEMA_STRING_LIST)
		return scalar ? as_read(row, text != NULL ? text : "") : NULL;

	/* One word is a list of one, and an empty one is none. */
	if (scalar) {
		const gchar *one[] = { text, NULL };

		return (text == NULL || *text == '\0') ? NULL : list_as_read(one);
	}
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
		return NULL;

	list = g_ptr_array_new();
	elements = yaml_node_get_sequence(node);
	for (i = 0; i < yaml_sequence_get_length(elements); i++) {
		YamlNode *one = yaml_sequence_get_element(elements, i);

		if (one == NULL || yaml_node_get_node_type(one) != YAML_NODE_SCALAR ||
		    yaml_node_get_string(one) == NULL ||
		    strpbrk(yaml_node_get_string(one), LIST_MARK LIST_EMPTY) != NULL)
			return NULL;
		g_ptr_array_add(list, (gpointer)yaml_node_get_string(one));
	}
	g_ptr_array_add(list, NULL);
	return list_as_read((const gchar *const *)list->pdata);
}

/* What an item that says nothing of @path has in this fleet, or %NULL. */
static gchar *
value_here(ClawtConfig *config, const gchar *path,
           const ClawtSchemaEntry *row)
{
	g_autofree gchar *fleet = fleet_key_of(path);
	gchar *value = NULL;

	if (row->type == CLAWT_SCHEMA_STRING_LIST) {
		g_auto(GStrv) list = NULL;

		if (fleet != NULL)
			list = clawt_config_get_string_list(config, fleet);
		if (list == NULL && row->default_value != NULL)
			list = g_strsplit(row->default_value, ",", -1);
		return list != NULL ? list_as_read((const gchar *const *)list) : NULL;
	}

	if (fleet != NULL) {
		const gchar *text = clawt_config_get_string(config, fleet);

		value = text != NULL ? as_read(row, text) : NULL;
	}
	if (value == NULL && row->default_value != NULL)
		value = as_read(row, row->default_value);

	return value;
}

/* @value, from as_read(), for a person to read. */
static gchar *
value_text(const gchar *value)
{
	g_auto(GStrv) parts = NULL;
	g_autoptr(GString) out = NULL;
	guint i;

	if (g_strcmp0(value, LIST_EMPTY) == 0)
		return g_strdup("an empty list");
	if (value == NULL || *value == '\0')
		return g_strdup("nothing");
	if (*value != *LIST_MARK)
		return plain_line(value);

	parts = g_strsplit(value + 1, LIST_MARK, -1);
	out = g_string_new(NULL);
	for (i = 0; parts[i] != NULL; i++)
		g_string_append_printf(out, "%s%s", i > 0 ? ", " : "", parts[i]);
	return plain_line(out->str);
}

/* Whether @value of @path gives nothing that @here does not. */
static gboolean
only_tightens(const gchar *path, const gchar *value, const gchar *here)
{
	const gchar *order = order_of(path);
	guint i;

	/* A container has no limit until somebody sets one; cpuset 0 is one. */
	if (order == NULL)
		return strstr(path, ".computer.container.") != NULL &&
		       (here == NULL || *here == '\0' ||
		        (g_strcmp0(here, "0") == 0 &&
		         !g_str_has_suffix(path, ".cpuset"))) &&
		       (g_str_has_suffix(path, ".cpus") ||
		        g_str_has_suffix(path, ".cpuset") ||
		        g_str_has_suffix(path, ".memory") ||
		        g_str_has_suffix(path, ".memory_swap") ||
		        g_str_has_suffix(path, ".pids_limit"));

	if (*order == '<' || *order == '>') {
		/* a budget has a fraction, and none of these is past 2^53 */
		gdouble wanted = g_ascii_strtod(value, NULL);
		gdouble limit = here != NULL ? g_ascii_strtod(here, NULL) : 0;

		return *order == '<' ? wanted > 0 && (limit <= 0 || wanted <= limit)
		                     : wanted >= limit;
	}

	if (*order == '=')
		return here == NULL || *here == '\0';

	if (*order == '+' || *order == '-') {
		const gchar *more = (*order == '+') ? value : here;
		const gchar *less = (*order == '+') ? here : value;
		g_auto(GStrv) has = NULL;
		g_auto(GStrv) needs = NULL;

		if (here == NULL || g_strcmp0(here, LIST_EMPTY) == 0)
			return TRUE;
		if (*order == '-' && g_strcmp0(value, LIST_EMPTY) == 0)
			return FALSE;
		has = g_strsplit(more, LIST_MARK, -1);
		needs = g_strsplit(less, LIST_MARK, -1);
		for (i = 0; needs[i] != NULL; i++)
			if (!g_strv_contains((const gchar *const *)has, needs[i]))
				return FALSE;
		return TRUE;
	}

	{
		g_auto(GStrv) values = g_strsplit(order, " ", -1);

		for (i = 0; values[i] != NULL; i++) {
			if (g_strcmp0(values[i], value) == 0)
				return TRUE;
			if (g_strcmp0(values[i], here) == 0)
				return FALSE;
		}
	}

	return FALSE;
}

/*
 * Whether @value at @path names nothing this fleet has: an agent whose team
 * or reviewer came with it joins nobody.  One that something here names is
 * had, though nobody is called that yet: an integration kept for the team
 * `ghost` would be the pack's agent's as it lands.
 */
static gboolean
is_new_here(ClawtConfig *config, const gchar *path, const gchar *value)
{
	if (g_strcmp0(path, "agents.team") == 0) {
		g_autoptr(ClawtTeamSpec) team = clawt_config_get_team(config, value);

		return team == NULL && !clawt_config_names(config, value, TRUE);
	}

	return (g_strcmp0(path, "agents.review_by") == 0 ||
	        g_strcmp0(path, "projects.review_by") == 0) &&
	       clawt_is_valid_id(value) &&
	       clawt_config_get_agent(config, value) == NULL &&
	       !clawt_config_names(config, value, FALSE);
}

/* An agent that comes in as @id, a name something here has a use for. */
static void
find_awaited(ClawtConfig *config, const gchar *section, const gchar *id,
             GPtrArray *found)
{
	g_autofree gchar *name = NULL;

	if (g_strcmp0(section, "agents") != 0 ||
	    clawt_config_get_agent(config, id) != NULL ||
	    !clawt_config_names(config, id, FALSE))
		return;

	name = plain_line(id);
	g_ptr_array_add(found, g_strdup_printf(
		"id: %s (something here names it already)", name));
}

/* Any @node as one line, its lists and mappings in brackets. */
static void
append_node(GString *out, YamlNode *node)
{
	guint i;

	if (node == NULL)
		return;

	switch (yaml_node_get_node_type(node)) {
	case YAML_NODE_SCALAR:
		if (yaml_node_get_string(node) != NULL)
			g_string_append(out, yaml_node_get_string(node));
		break;
	case YAML_NODE_SEQUENCE:
		g_string_append_c(out, '[');
		for (i = 0; i < yaml_sequence_get_length(yaml_node_get_sequence(node));
		     i++) {
			if (i > 0)
				g_string_append(out, ", ");
			append_node(out, yaml_sequence_get_element(
				yaml_node_get_sequence(node), i));
		}
		g_string_append_c(out, ']');
		break;
	case YAML_NODE_MAPPING:
		g_string_append_c(out, '{');
		for (i = 0; i < yaml_mapping_get_size(yaml_node_get_mapping(node));
		     i++) {
			g_string_append_printf(out, "%s%s: ", i > 0 ? ", " : "",
				yaml_mapping_get_key(yaml_node_get_mapping(node), i));
			append_node(out, yaml_mapping_get_value(
				yaml_node_get_mapping(node), i));
		}
		g_string_append_c(out, '}');
		break;
	case YAML_NODE_NULL:
		break;
	}
}

static gchar *
node_line(YamlNode *node)
{
	g_autoptr(GString) out = g_string_new(NULL);

	append_node(out, node);
	return out->len > 0 ? plain_line(out->str) : g_strdup("nothing");
}

/* Whether the setting at @path is a container for others, by its row. */
static gboolean
holds_settings(const ClawtSchemaEntry *row)
{
	return row == NULL || row->type == CLAWT_SCHEMA_SECTION ||
	       row->type == CLAWT_SCHEMA_MAPPING ||
	       row->type == CLAWT_SCHEMA_LIST_OF;
}

static void
find_asking(ClawtConfig *config, YamlMapping *mapping, const gchar *path,
            const gchar *at, GPtrArray *found);

/*
 * Adds to @found what is to be asked of the setting @node at @path, which
 * is called @at to a person.
 */
static void
find_asking_at(ClawtConfig *config, YamlNode *node, const gchar *path,
               const gchar *at, GPtrArray *found)
{
	const ClawtSchemaEntry *row = row_of(path);
	YamlNodeType type = node != NULL ? yaml_node_get_node_type(node)
	                                 : YAML_NODE_NULL;
	g_autofree gchar *name = plain_line(at);
	g_autofree gchar *line = NULL;
	g_autofree gchar *value = NULL;
	g_autofree gchar *here = NULL;
	guint i;

	/* A condition is read as a whole. */
	if (g_strcmp0(path, "routines.when") == 0) {
		if (type == YAML_NODE_NULL)
			return;
		find_programs(node, found);
		line = node_line(node);
		g_ptr_array_add(found, g_strdup_printf("when: %s", line));
		return;
	}

	if (holds_settings(row)) {
		if (type == YAML_NODE_MAPPING &&
		    (row != NULL ||
		     yaml_mapping_get_size(yaml_node_get_mapping(node)) > 0)) {
			find_asking(config, yaml_node_get_mapping(node), path, at, found);
			return;
		}
		if (type == YAML_NODE_SEQUENCE && row != NULL &&
		    row->type == CLAWT_SCHEMA_LIST_OF) {
			YamlSequence *list = yaml_node_get_sequence(node);

			for (i = 0; i < yaml_sequence_get_length(list); i++) {
				YamlNode *one = yaml_sequence_get_element(list, i);
				g_autofree gchar *here_at = g_strdup_printf("%s[%u]", at, i);

				if (one != NULL &&
				    yaml_node_get_node_type(one) == YAML_NODE_MAPPING) {
					find_asking(config, yaml_node_get_mapping(one), path,
					            here_at, found);
				} else {
					g_autofree gchar *odd = node_line(one);

					g_ptr_array_add(found, g_strdup_printf("%s: %s", here_at,
					                                       odd));
				}
			}
			return;
		}
		/* A section left empty says nothing. */
		if (row != NULL && type == YAML_NODE_NULL)
			return;
		line = node_line(node);
		g_ptr_array_add(found, g_strdup_printf("%s: %s", name, line));
		return;
	}

	/* A key with nothing after it is one that is not there. */
	if (type == YAML_NODE_NULL)
		return;

	value = node_as_read(row, node);
	if (value != NULL || type == YAML_NODE_SCALAR) {
		if (row->flags & CLAWT_SCHEMA_FLAG_PACK_OK)
			return;
		here = value_here(config, path, row);
		if (value != NULL &&
		    (g_strcmp0(value, here != NULL ? here : "") == 0 ||
		     only_tightens(path, value, here) ||
		     is_new_here(config, path, value)))
			return;
		/* An empty word is no list. */
		if (row->type == CLAWT_SCHEMA_STRING_LIST && value == NULL &&
		    (yaml_node_get_string(node) == NULL ||
		     *yaml_node_get_string(node) == '\0'))
			return;
	}

	line = value != NULL ? value_text(value) : node_line(node);
	if (here != NULL && *here != '\0') {
		g_autofree gchar *now = value_text(here);

		g_ptr_array_add(found, g_strdup_printf("%s: %s (here %s)", name, line,
		                                       now));
	} else {
		g_ptr_array_add(found, g_strdup_printf("%s: %s", name, line));
	}
}

/*
 * The settings of an item, or of a part of it, that are asked about before
 * they come in, each as `<key>: <value>`.
 */
static void
find_asking(ClawtConfig *config, YamlMapping *mapping, const gchar *path,
            const gchar *at, GPtrArray *found)
{
	guint i;

	for (i = 0; i < yaml_mapping_get_size(mapping); i++) {
		const gchar *key = yaml_mapping_get_key(mapping, i);
		g_autofree gchar *child = NULL;
		g_autofree gchar *child_at = NULL;

		if (key == NULL)
			continue;
		child = g_strconcat(path, ".", key, NULL);
		child_at = *at != '\0' ? g_strconcat(at, ".", key, NULL)
		                       : g_strdup(key);

		/* A secret is refused altogether, by find_references(). */
		if (g_strcmp0(path, "agents.env") != 0 && credential(child, key))
			continue;
		find_asking_at(config, yaml_mapping_get_value(mapping, i), child,
		               child_at, found);
	}
}

/*
 * Takes out of @asking, find_asking()'s of @item, the team and the reviewer
 * that @mine, which @item takes the place of, has as well: it names nobody
 * that yours did not.
 */
static void
drop_same_names(YamlMapping *mine, YamlMapping *item, const gchar *section,
                GPtrArray *asking)
{
	static const gchar *const names[] = { "team", "review_by", NULL };
	guint n;
	guint i;

	for (n = 0; names[n] != NULL; n++) {
		g_autofree gchar *path = g_strconcat(section, ".", names[n], NULL);
		g_autofree gchar *said = g_strconcat(names[n], ": ", NULL);
		const gchar *has = scalar_member(mine, names[n]);

		if (has == NULL || row_of(path) == NULL ||
		    g_strcmp0(has, scalar_member(item, names[n])) != 0)
			continue;
		for (i = asking->len; i > 0; i--)
			if (g_str_has_prefix(g_ptr_array_index(asking, i - 1), said))
				g_ptr_array_remove_index(asking, i - 1);
	}
}

/*
 * What the item @old of this fleet has that @new, put in its place, would
 * not hold it to, each as `<key>: <new> (yours has <old>)`: a pack that says
 * nothing of confinement takes away the one that was set here.  @new is
 * %NULL where the pack has no such part.  What find_asking() says already
 * is not said again.
 */
static void
find_lost(ClawtConfig *config, YamlMapping *old, YamlMapping *new,
          const gchar *path, GPtrArray *found)
{
	guint i;

	for (i = 0; i < yaml_mapping_get_size(old); i++) {
		const gchar *key = yaml_mapping_get_key(old, i);
		YamlNode *was = yaml_mapping_get_value(old, i);
		YamlNode *is = (new != NULL && key != NULL)
			? yaml_mapping_get_member(new, key) : NULL;
		g_autofree gchar *child = NULL;
		g_autofree gchar *name = NULL;
		g_autofree gchar *before = NULL;
		g_autofree gchar *after = NULL;
		g_autofree gchar *before_text = NULL;
		g_autofree gchar *after_text = NULL;
		g_autoptr(GPtrArray) said = g_ptr_array_new_with_free_func(g_free);
		const ClawtSchemaEntry *row;

		if (key == NULL || was == NULL ||
		    yaml_node_get_node_type(was) == YAML_NODE_NULL)
			continue;
		child = g_strconcat(path, ".", key, NULL);
		name = plain_line(inside(child));
		row = row_of(child);
		if (is != NULL && yaml_node_get_node_type(is) == YAML_NODE_NULL)
			is = NULL;

		/* Neither gives a new one any more than the pack does. */
		if (credential(child, key) || names_a_place(child) ||
		    (row != NULL && (row->flags & CLAWT_SCHEMA_FLAG_PACK_OK) &&
		     order_of(child) == NULL))
			continue;

		if (holds_settings(row)) {
			if (yaml_node_get_node_type(was) == YAML_NODE_MAPPING &&
			    g_strcmp0(child, "routines.when") != 0) {
				find_lost(config, yaml_node_get_mapping(was),
				          is != NULL && yaml_node_get_node_type(is) ==
				                        YAML_NODE_MAPPING
				              ? yaml_node_get_mapping(is) : NULL,
				          child, found);
				continue;
			}
			before = node_line(was);
			after = is != NULL ? node_line(is) : NULL;
			if (g_strcmp0(before, after) == 0)
				continue;
			if (is != NULL)
				find_asking_at(config, is, child, inside(child), said);
			if (said->len == 0)
				g_ptr_array_add(found, g_strdup_printf(
					is != NULL ? "%s is another" : "%s is taken away", name));
			continue;
		}

		before = node_as_read(row, was);
		after = is != NULL ? node_as_read(row, is) : NULL;
		if (after == NULL)
			after = value_here(config, child, row);
		/* Out of its team, it has nothing it did not have in it. */
		if (g_strcmp0(before, after) == 0 ||
		    /* and an empty filter held it to nothing */
		    ((row->flags & CLAWT_SCHEMA_FLAG_PACK_OK) &&
		     (before == NULL || *before == '\0' ||
		      g_strcmp0(before, LIST_EMPTY) == 0)) ||
		    (after == NULL && g_strcmp0(child, "agents.team") == 0) ||
		    (after != NULL && only_tightens(child, after, before)))
			continue;
		if (is != NULL)
			find_asking_at(config, is, child, inside(child), said);
		if (said->len > 0)
			continue;
		before_text = value_text(before);
		after_text = value_text(after);
		g_ptr_array_add(found, g_strdup_printf("%s: %s (yours has %s)", name,
		                                       after_text, before_text));
	}
}

/* The item called @id among @items, or %NULL. */
static YamlMapping *
item_called(YamlSequence *items, const gchar *id)
{
	guint i;

	for (i = 0; items != NULL && i < yaml_sequence_get_length(items); i++) {
		YamlNode *item = yaml_sequence_get_element(items, i);

		if (g_strcmp0(item_id(item), id) == 0)
			return yaml_node_get_mapping(item);
	}

	return NULL;
}

/* How many settings a refusal names before it points to the preview. */
#define NAMED_IN_A_REFUSAL (8)

/* `agent c1, 12 settings: a: 1; b: 2; and 10 more, which ...` */
static gchar *
asking_text(const gchar *kind, const gchar *id, GPtrArray *asking)
{
	GString *out = g_string_new(NULL);
	guint i;

	g_string_printf(out, "%s %s, %u setting%s: ", kind, id, asking->len,
	                asking->len == 1 ? "" : "s");
	for (i = 0; i < asking->len && i < NAMED_IN_A_REFUSAL; i++)
		g_string_append_printf(out, "%s%s", i > 0 ? "; " : "",
		                       (const gchar *)g_ptr_array_index(asking, i));
	if (asking->len > NAMED_IN_A_REFUSAL)
		g_string_append_printf(out, "; and %u more, which the preview lists",
		                       asking->len - NAMED_IN_A_REFUSAL);

	return g_string_free(out, FALSE);
}

/* A scalar member of @mapping, or %NULL when it is not one or is empty. */
static const gchar *
scalar_member(YamlMapping *mapping, const gchar *name)
{
	YamlNode *node = yaml_mapping_get_member(mapping, name);
	const gchar *text = (node != NULL && yaml_node_get_node_type(node) ==
	                                     YAML_NODE_SCALAR)
		? yaml_node_get_string(node) : NULL;

	return (text != NULL && *text != '\0') ? text : NULL;
}

/*
 * The operator's own agents that would read the project @mapping: its goal
 * is in their PROJECTS.org and at the head of the work they are given.  A
 * project that names nobody is every agent's.
 */
static GPtrArray *
project_reaches(ClawtConfig *config, YamlMapping *mapping)
{
	GPtrArray *reached = g_ptr_array_new_with_free_func(g_free);
	GPtrArray *agents = clawt_config_get_agents(config);
	g_autoptr(GPtrArray) named = list_texts(
		yaml_mapping_get_member(mapping, "agents"));
	guint a;

	for (a = 0; agents != NULL && a < agents->len; a++) {
		const gchar *id = clawt_agent_config_get_id(
			g_ptr_array_index(agents, a));

		if (named->len == 0 ||
		    g_ptr_array_find_with_equal_func(named, id, g_str_equal, NULL))
			g_ptr_array_add(reached, g_strdup(id));
	}

	return reached;
}

/*
 * What an item is for, in the pack's own words and made plain, so it is
 * read before any agent reads it: whom a routine or a trigger wakes and
 * when, a project's agents and goal, what an agent or a team says it does.
 */
static gchar *
item_about(const gchar *section, YamlMapping *mapping)
{
	static const gchar *const when[] = {
		"every", "schedule", "at", "weekday", "cron", NULL
	};
	g_autoptr(GPtrArray) others = list_texts(
		yaml_mapping_get_member(mapping, "agents"));
	g_autoptr(GString) named = g_string_new(scalar_member(mapping, "agent"));
	g_autofree gchar *agent = NULL;
	GString *about;
	guint i;

	/* A trigger may spread its deliveries over several. */
	for (i = 0; i < others->len; i++)
		g_string_append_printf(named, "%s%s", named->len > 0 ? ", " : "",
		                       (const gchar *)g_ptr_array_index(others, i));
	agent = plain_line(named->len > 0 ? named->str : "(no agent)");

	if (g_strcmp0(section, "triggers") == 0) {
		g_autofree gchar *provider =
			plain_line(scalar_member(mapping, "provider"));

		return g_strdup_printf("wakes %s when a %s%sdelivery arrives", agent,
		                       provider, *provider != '\0' ? " " : "");
	}
	if (g_strcmp0(section, "projects") == 0) {
		g_autofree gchar *whom = joined_member(mapping, "agents",
		                                       "every agent");
		g_autofree gchar *goal = plain_line(scalar_member(mapping, "goal"));

		return g_strdup_printf("for %s; goal: %s", whom,
		                       *goal != '\0' ? goal : "(none)");
	}
	if (g_strcmp0(section, "routines") != 0) {
		const gchar *said = scalar_member(mapping, "description");

		return said != NULL ? plain_line(said) : NULL;
	}

	about = g_string_new(NULL);
	g_string_printf(about, "wakes %s", agent);
	for (i = 0; when[i] != NULL; i++) {
		const gchar *value = scalar_member(mapping, when[i]);

		if (value != NULL) {
			g_autofree gchar *line = plain_line(value);

			g_string_append_printf(about, ", %s %s", when[i], line);
		}
	}

	return g_string_free(about, FALSE);
}

/* A text as a fresh, writable YAML tree. */
static YamlNode *
parse_tree(const gchar *text, gboolean comments, GError **error)
{
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;

	yaml_parser_set_capture_comments(parser, comments);

	/* What the generator answers for a value that is not UTF-8. */
	if (text == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_WRITE,
		                    "the configuration holds a value that cannot be "
		                    "written as YAML");
		return NULL;
	}

	if (!yaml_parser_load_from_data(parser, text, -1, error))
		return NULL;

	root = yaml_parser_get_root(parser);

	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "not a mapping");
		return NULL;
	}

	return yaml_node_copy(root);
}

static gchar *
tree_text(YamlNode *root)
{
	g_autoptr(YamlGenerator) generator = yaml_generator_new();

	yaml_generator_set_emit_comments(generator, TRUE);
	yaml_generator_set_root(generator, root);
	return yaml_generator_to_data(generator, NULL, NULL);
}

static YamlSequence *
section_of(YamlNode *root, const gchar *section)
{
	YamlNode *node = yaml_mapping_get_member(yaml_node_get_mapping(root),
	                                         section);

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
		return NULL;

	return yaml_node_get_sequence(node);
}

static const gchar *
item_id(YamlNode *item)
{
	if (item == NULL || yaml_node_get_node_type(item) != YAML_NODE_MAPPING)
		return NULL;

	return yaml_mapping_get_string_member(yaml_node_get_mapping(item), "id");
}

/*
 * Copies one file, creating its directory.  Either end can be in an
 * agent's workspace, so both are opened by clawt_beneath_*(): a link is
 * passed over, and so, with a warning, is anything else that is not an
 * ordinary file -- one agent's planted FIFO is not the end of an export.
 */
static gboolean
copy_file(const gchar *from, const gchar *to, GError **error)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *dir = g_path_get_dirname(to);
	g_autofree gchar *from_dir = g_path_get_dirname(from);
	g_autoptr(GError) local = NULL;
	gsize length = 0;

	if (g_file_test(from, G_FILE_TEST_IS_SYMLINK))
		return TRUE;

	if (!clawt_beneath_read(from_dir, from, FALSE, CLAWT_BENEATH_TEXT_MAX,
	                        &text, &length, &local)) {
		if (g_error_matches(local, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT)) {
			g_warning("fleet pack: %s", local->message);
			return TRUE;
		}
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (!clawt_ensure_dir(dir, 0700, error))
		return FALSE;

	return clawt_beneath_write(dir, to, FALSE, text, (gssize)length, 0600,
	                           error);
}

/* A skill's tests (tests/<name>.yaml), from one directory to another. */
static guint
copy_tests(const gchar *from_dir, const gchar *to_dir, GError **error)
{
	g_autofree gchar *from = g_build_filename(from_dir, "tests", NULL);
	g_autoptr(GDir) listing = g_dir_open(from, 0, NULL);
	const gchar *name;
	guint copied = 0;

	if (listing == NULL)
		return 0;

	while ((name = g_dir_read_name(listing)) != NULL) {
		g_autofree gchar *source = NULL;
		g_autofree gchar *target = NULL;

		if (!g_str_has_suffix(name, ".yaml") && !g_str_has_suffix(name,
		                                                           ".yml"))
			continue;

		source = g_build_filename(from, name, NULL);
		target = g_build_filename(to_dir, "tests", name, NULL);

		if (!copy_file(source, target, error))
			return copied;
		copied++;
	}

	return copied;
}

/* ── Export ──────────────────────────────────────────────────────── */

/*
 * Whether no rule in the item @mapping has a secret written in it.  A rule
 * is kept whole or not at all -- a fleet that loses a `deny` on the way is
 * a different fleet -- so one that has is refused, by its position.  The
 * mode after the last `=` is not part of what is looked at, or a tool whose
 * name ends in `_token` would read as an assignment.
 */
static gboolean
rules_hold_no_secret(YamlMapping *mapping, const gchar *label, GError **error)
{
	YamlNode *policy = yaml_mapping_get_member(mapping, "policy");
	YamlNode *rules = (policy != NULL && yaml_node_get_node_type(policy) ==
	                                     YAML_NODE_MAPPING)
		? yaml_mapping_get_member(yaml_node_get_mapping(policy), "rules")
		: NULL;
	g_autoptr(GPtrArray) list = list_texts(rules);
	guint i;

	for (i = 0; i < list->len; i++) {
		const gchar *text = g_ptr_array_index(list, i);
		const gchar *mode = strrchr(text, '=');
		g_autofree gchar *pattern = NULL;
		g_autofree gchar *clean = NULL;

		pattern = (mode != NULL) ? g_strndup(text, (gsize)(mode - text))
		                         : g_strdup(text);
		clean = clawt_redact_secrets(pattern);
		if (g_strcmp0(pattern, clean) == 0)
			continue;

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
		            "%s: policy.rules[%u] has a secret written in it. A pack "
		            "without the rule would let through what it stops, so "
		            "nothing was exported: change the rule so that it names "
		            "the tool and not the secret", label, i);
		return FALSE;
	}

	return TRUE;
}

JsonNode *
clawt_fleet_pack_export(ClawtConfig        *config,
                        ClawtSkillLibrary  *skills,
                        const gchar        *destination,
                        GError            **error)
{
	g_autofree gchar *text = NULL;
	g_autoptr(YamlNode) current = NULL;
	g_autoptr(YamlNode) manifest = NULL;
	g_autoptr(GPtrArray) to_fill = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(JsonBuilder) report = json_builder_new();
	g_autofree gchar *manifest_path = NULL;
	g_autofree gchar *manifest_text = NULL;
	YamlMapping *out;
	guint files = 0;
	guint n_skills = 0;
	guint s;
	guint i;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);
	g_return_val_if_fail(destination != NULL, NULL);

	/* Fresh, or empty: a pack never lands on top of something else. */
	if (g_file_test(destination, G_FILE_TEST_EXISTS)) {
		g_autoptr(GDir) dir = g_dir_open(destination, 0, NULL);

		if (dir == NULL || g_dir_read_name(dir) != NULL) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
			            "%s is not empty; a pack is written into a new "
			            "directory", destination);
			return NULL;
		}
	}

	if (!clawt_ensure_dir(destination, 0700, error))
		return NULL;

	text = clawt_config_to_string(config);
	/*
	 * Without the comments: they are notes about this machine, or a key
	 * commented out with its value, and nothing here could strip them.
	 */
	current = parse_tree(text, FALSE, error);
	if (current == NULL)
		return NULL;

	manifest = yaml_node_new_mapping(NULL);
	out = yaml_node_get_mapping(manifest);
	yaml_mapping_set_string_member(out, "format", "clawtilla-fleet");
	yaml_mapping_set_int_member(out, "format_version", 1);
	yaml_mapping_set_string_member(out, "exported_by",
		G_STRINGIFY(CLAWT_VERSION_MAJOR) "." G_STRINGIFY(CLAWT_VERSION_MINOR)
		"." G_STRINGIFY(CLAWT_VERSION_MICRO));
	{
		g_autoptr(GDateTime) now = g_date_time_new_now_utc();
		g_autofree gchar *at = g_date_time_format_iso8601(now);

		yaml_mapping_set_string_member(out, "exported_at", at);
	}

	json_builder_begin_object(report);

	/* The five sections, each item stripped of what must not travel. */
	for (s = 0; SECTIONS[s] != NULL; s++) {
		YamlSequence *items = section_of(current, SECTIONS[s]);
		g_autoptr(YamlNode) copy = yaml_node_new_sequence(NULL);
		guint length = (items != NULL) ? yaml_sequence_get_length(items) : 0;

		for (i = 0; i < length; i++) {
			YamlNode *item = yaml_sequence_get_element(items, i);
			g_autoptr(YamlNode) mine = NULL;
			g_autofree gchar *label = NULL;

			if (item_id(item) == NULL)
				continue;

			mine = yaml_node_copy(item);
			label = g_strdup_printf("%s %s", kind_of(SECTIONS[s]),
			                        item_id(item));
			if (!rules_hold_no_secret(yaml_node_get_mapping(mine), label,
			                          error))
				return NULL;
			strip_item(yaml_node_get_mapping(mine), SECTIONS[s], label,
			           to_fill);
			yaml_sequence_add_element(yaml_node_get_sequence(copy), mine);
		}

		if (yaml_sequence_get_length(yaml_node_get_sequence(copy)) > 0)
			yaml_mapping_set_member(out, SECTIONS[s], copy);

		json_builder_set_member_name(report, SECTIONS[s]);
		json_builder_add_int_value(report, yaml_sequence_get_length(
			yaml_node_get_sequence(copy)));
	}

	/* Each agent's persona: the org files, never the generated loaders. */
	{
		GPtrArray *agents = clawt_config_get_agents(config);
		const ClawtWorkspaceFile *workspace_files;
		guint n_files = 0;
		guint a;

		workspace_files = clawt_workspace_files(&n_files);

		for (a = 0; agents != NULL && a < agents->len; a++) {
			ClawtAgentConfig *agent = g_ptr_array_index(agents, a);

			if (clawt_agent_config_is_shadow(agent))
				continue;

			for (i = 0; i < n_files; i++) {
				g_autofree gchar *from = NULL;
				g_autofree gchar *to = NULL;

				if (workspace_files[i].generated ||
				    !g_str_has_suffix(workspace_files[i].name, ".org"))
					continue;

				from = clawt_workspace_file_path(agent,
				                                 workspace_files[i].name);
				if (from == NULL || !g_file_test(from,
				                                 G_FILE_TEST_IS_REGULAR))
					continue;

				to = g_build_filename(destination, "agents",
				                      clawt_agent_config_get_id(agent),
				                      workspace_files[i].name, NULL);
				if (!copy_file(from, to, error))
					return NULL;
				files++;
			}
		}
	}

	/* The library's own skills -- not bundled ones, not extra roots. */
	if (skills != NULL && clawt_skill_library_get_directory(skills) != NULL) {
		g_autoptr(GPtrArray) all = clawt_skill_library_list(skills);
		const gchar *root = clawt_skill_library_get_directory(skills);

		for (i = 0; all != NULL && i < all->len; i++) {
			ClawtSkill *skill = g_ptr_array_index(all, i);
			const gchar *dir = clawt_skill_get_directory(skill);
			g_autofree gchar *from = NULL;
			g_autofree gchar *target = NULL;
			g_autofree gchar *to = NULL;

			if (dir == NULL || !clawt_path_is_within(dir, root))
				continue;

			from = g_build_filename(dir, "SKILL.md", NULL);
			target = g_build_filename(destination, "skills",
			                          clawt_skill_get_name(skill), NULL);
			to = g_build_filename(target, "SKILL.md", NULL);

			if (!copy_file(from, to, error))
				return NULL;
			files += 1 + copy_tests(dir, target, NULL);
			n_skills++;
		}
	}

	/* What the new fleet will have to supply itself. */
	{
		g_autoptr(YamlNode) list = yaml_node_new_sequence(NULL);

		for (i = 0; i < to_fill->len; i++)
			yaml_sequence_add_string_element(yaml_node_get_sequence(list),
			                                 g_ptr_array_index(to_fill, i));
		yaml_mapping_set_member(out, "to_fill", list);
	}

	manifest_path = g_build_filename(destination, CLAWT_FLEET_PACK_MANIFEST,
	                                 NULL);
	manifest_text = tree_text(manifest);

	if (!clawt_write_file_atomic(manifest_path, manifest_text, -1, 0600,
	                             FALSE, error))
		return NULL;

	json_builder_set_member_name(report, "skills");
	json_builder_add_int_value(report, n_skills);
	json_builder_set_member_name(report, "files");
	json_builder_add_int_value(report, files);
	json_builder_set_member_name(report, "to_fill");
	json_builder_begin_array(report);
	for (i = 0; i < to_fill->len; i++)
		json_builder_add_string_value(report, g_ptr_array_index(to_fill, i));
	json_builder_end_array(report);
	json_builder_end_object(report);

	return json_builder_get_root(report);
}

/* ── Reading a pack ──────────────────────────────────────────────── */

static YamlNode *
read_manifest(const gchar *source, GError **error)
{
	g_autofree gchar *path = g_build_filename(source,
	                                          CLAWT_FLEET_PACK_MANIFEST, NULL);
	g_autofree gchar *text = NULL;
	YamlNode *root;

	if (!g_file_get_contents(path, &text, NULL, error))
		return NULL;

	root = parse_tree(text, FALSE, error);

	if (root != NULL &&
	    g_strcmp0(yaml_mapping_get_string_member(yaml_node_get_mapping(root),
	                                             "format"),
	              "clawtilla-fleet") != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
		            "%s is not a clawtilla fleet pack", path);
		yaml_node_unref(root);
		return NULL;
	}

	return root;
}

static gboolean
item_exists(ClawtConfig *config, const gchar *section, const gchar *id)
{
	if (g_strcmp0(section, "agents") == 0)
		return clawt_config_get_agent(config, id) != NULL;
	if (g_strcmp0(section, "routines") == 0)
		return clawt_config_get_routine(config, id) != NULL;
	if (g_strcmp0(section, "triggers") == 0)
		return clawt_config_get_trigger(config, id) != NULL;
	if (g_strcmp0(section, "teams") == 0) {
		g_autoptr(ClawtTeamSpec) team = clawt_config_get_team(config, id);

		return team != NULL;
	} else {
		g_autoptr(ClawtProjectSpec) project = clawt_config_get_project(config,
		                                                               id);

		return project != NULL;
	}
}

/* @items as the list @name of the object @builder is in. */
static void
add_list(JsonBuilder *builder, const gchar *name, GPtrArray *items)
{
	guint i;

	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);
	for (i = 0; i < items->len; i++)
		json_builder_add_string_value(builder, g_ptr_array_index(items, i));
	json_builder_end_array(builder);
}

JsonNode *
clawt_fleet_pack_preview(ClawtConfig        *config,
                         ClawtSkillLibrary  *skills,
                         const gchar        *source,
                         GError            **error)
{
	g_autoptr(YamlNode) manifest = NULL;
	g_autoptr(YamlNode) current = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(JsonBuilder) builder = json_builder_new();
	YamlMapping *mapping;
	YamlNode *to_fill;
	guint s;
	guint i;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);

	manifest = read_manifest(source, error);
	if (manifest == NULL)
		return NULL;

	mapping = yaml_node_get_mapping(manifest);

	/* This fleet's own items, for what putting one in their place loses. */
	text = clawt_config_to_string(config);
	current = parse_tree(text, FALSE, error);
	if (current == NULL)
		return NULL;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "items");
	json_builder_begin_array(builder);

	for (s = 0; SECTIONS[s] != NULL; s++) {
		YamlSequence *items = section_of(manifest, SECTIONS[s]);

		for (i = 0; items != NULL && i < yaml_sequence_get_length(items);
		     i++) {
			YamlNode *item = yaml_sequence_get_element(items, i);
			const gchar *id = item_id(item);
			g_autoptr(GPtrArray) dangerous = NULL;
			g_autoptr(GPtrArray) references = NULL;
			g_autoptr(GPtrArray) places = NULL;
			g_autoptr(GPtrArray) reached = NULL;
			g_autoptr(GPtrArray) replacing = NULL;
			YamlMapping *mine;
			g_autofree gchar *about = NULL;

			if (id == NULL)
				continue;

			references = g_ptr_array_new_with_free_func(g_free);
			find_references(yaml_node_get_mapping(item), SECTIONS[s],
			                references);
			places = g_ptr_array_new_with_free_func(g_free);
			leave_out_places(yaml_node_get_mapping(item), SECTIONS[s],
			                 places);
			dangerous = g_ptr_array_new_with_free_func(g_free);
			find_asking(config, yaml_node_get_mapping(item), SECTIONS[s], "",
			            dangerous);
			find_awaited(config, SECTIONS[s], id, dangerous);
			replacing = g_ptr_array_new_with_free_func(g_free);
			mine = item_called(section_of(current, SECTIONS[s]), id);
			if (mine != NULL)
				drop_same_names(mine, yaml_node_get_mapping(item),
				                SECTIONS[s], dangerous);
			if (mine != NULL)
				find_lost(config, mine, yaml_node_get_mapping(item),
				          SECTIONS[s], replacing);
			reached = (g_strcmp0(SECTIONS[s], "projects") == 0)
				? project_reaches(config, yaml_node_get_mapping(item))
				: g_ptr_array_new_with_free_func(g_free);

			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "kind");
			json_builder_add_string_value(builder, kind_of(SECTIONS[s]));
			json_builder_set_member_name(builder, "id");
			json_builder_add_string_value(builder, id);
			json_builder_set_member_name(builder, "exists");
			json_builder_add_boolean_value(builder,
				item_exists(config, SECTIONS[s], id));
			about = item_about(SECTIONS[s], yaml_node_get_mapping(item));
			if (about != NULL) {
				json_builder_set_member_name(builder, "about");
				json_builder_add_string_value(builder, about);
			}
			add_list(builder, "dangerous", dangerous);
			add_list(builder, "replacing", replacing);
			add_list(builder, "refused", references);
			add_list(builder, "left_out", places);
			add_list(builder, "reaches", reached);
			json_builder_end_object(builder);
		}
	}

	/* The skills in the pack, by their directories. */
	{
		g_autofree gchar *dir = g_build_filename(source, "skills", NULL);
		g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
		const gchar *name;

		while (listing != NULL &&
		       (name = g_dir_read_name(listing)) != NULL) {
			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "kind");
			json_builder_add_string_value(builder, "skill");
			json_builder_set_member_name(builder, "id");
			json_builder_add_string_value(builder, name);
			json_builder_set_member_name(builder, "exists");
			json_builder_add_boolean_value(builder, skills != NULL &&
				clawt_skill_library_lookup(skills, name) != NULL);
			json_builder_set_member_name(builder, "dangerous");
			json_builder_begin_array(builder);
			json_builder_end_array(builder);
			json_builder_end_object(builder);
		}
	}

	json_builder_end_array(builder);

	json_builder_set_member_name(builder, "to_fill");
	json_builder_begin_array(builder);
	to_fill = yaml_mapping_get_member(mapping, "to_fill");
	if (to_fill != NULL &&
	    yaml_node_get_node_type(to_fill) == YAML_NODE_SEQUENCE) {
		YamlSequence *list = yaml_node_get_sequence(to_fill);

		for (i = 0; i < yaml_sequence_get_length(list); i++)
			json_builder_add_string_value(builder, yaml_node_get_string(
				yaml_sequence_get_element(list, i)));
	}
	json_builder_end_array(builder);
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

/* ── Taking one in ───────────────────────────────────────────────── */

/* What to do with `<kind>:<id>`: skip, replace, add or rename:<new>. */
static const gchar *
resolution_for(JsonObject  *resolutions,
               const gchar *kind,
               const gchar *id,
               gboolean     exists)
{
	g_autofree gchar *key = g_strdup_printf("%s:%s", kind, id);
	const gchar *said = (resolutions != NULL &&
	                     json_object_has_member(resolutions, key))
		? json_object_get_string_member(resolutions, key) : NULL;

	if (said != NULL)
		return said;

	return exists ? "skip" : "add";
}

/*
 * What to do with @item of @section, whose references are renamed already.
 *
 * As resolution_for(), but a project whose words would go to agents the
 * operator already has waits to be asked for (`add`), or replaced or
 * renamed: every other thing in a pack is held where it lands, and an
 * agent that is running reads this at its next start (#1034).
 */
static const gchar *
item_resolution(ClawtConfig *config, const gchar *section, YamlNode *item,
                JsonObject *resolutions, gboolean *out_waits)
{
	const gchar *id = item_id(item);
	g_autofree gchar *key = g_strdup_printf("%s:%s", kind_of(section), id);
	gboolean exists = item_exists(config, section, id);

	if (out_waits != NULL)
		*out_waits = FALSE;

	if (!exists && g_strcmp0(section, "projects") == 0 &&
	    (resolutions == NULL || !json_object_has_member(resolutions, key))) {
		g_autoptr(GPtrArray) reached = project_reaches(config,
			yaml_node_get_mapping(item));

		if (reached->len > 0) {
			if (out_waits != NULL)
				*out_waits = TRUE;
			return "skip";
		}
	}

	return resolution_for(resolutions, kind_of(section), id, exists);
}

/* Whether the pack at @source holds the item @id of @kind. */
static gboolean
pack_has(YamlNode *manifest, const gchar *source, const gchar *kind,
         const gchar *id)
{
	guint s;
	guint i;

	if (g_strcmp0(kind, "skill") == 0) {
		g_autofree gchar *dir = g_build_filename(source, "skills", id, NULL);

		return *id != '\0' && strchr(id, '/') == NULL && *id != '.' &&
		       g_file_test(dir, G_FILE_TEST_IS_DIR);
	}

	for (s = 0; SECTIONS[s] != NULL; s++) {
		YamlSequence *items = section_of(manifest, SECTIONS[s]);

		if (g_strcmp0(kind, kind_of(SECTIONS[s])) != 0)
			continue;
		for (i = 0; items != NULL && i < yaml_sequence_get_length(items); i++)
			if (g_strcmp0(item_id(yaml_sequence_get_element(items, i)),
			              id) == 0)
				return TRUE;
	}

	return FALSE;
}

/* The items called @id, as KIND:ID, for a resolution that named no kind. */
static gchar *
pack_items_called(YamlNode *manifest, const gchar *source, const gchar *id)
{
	g_autoptr(GStrvBuilder) found = g_strv_builder_new();
	g_auto(GStrv) list = NULL;
	guint s;

	for (s = 0; SECTIONS[s] != NULL; s++)
		if (pack_has(manifest, source, kind_of(SECTIONS[s]), id))
			g_strv_builder_take(found, g_strconcat(kind_of(SECTIONS[s]), ":",
			                                       id, NULL));
	if (pack_has(manifest, source, "skill", id))
		g_strv_builder_take(found, g_strconcat("skill:", id, NULL));

	list = g_strv_builder_end(found);
	return list[0] != NULL ? g_strjoinv(" or ", list) : NULL;
}

/*
 * Whether every resolution is about something in the pack and says
 * something that can be done with it.
 *
 * One that did not was dropped: `--skip nightly`, with no kind, imported
 * the routine it was written to leave out, and said nothing (#1034).
 */
static gboolean
resolutions_fit(YamlNode *manifest, const gchar *source,
                JsonObject *resolutions, GError **error)
{
	g_autoptr(GList) keys = NULL;
	GList *l;

	if (resolutions == NULL)
		return TRUE;

	keys = json_object_get_members(resolutions);

	for (l = keys; l != NULL; l = l->next) {
		const gchar *key = l->data;
		JsonNode *node = json_object_get_member(resolutions, key);
		const gchar *what = (JSON_NODE_HOLDS_VALUE(node) &&
		                     json_node_get_value_type(node) == G_TYPE_STRING)
			? json_node_get_string(node) : NULL;
		const gchar *colon = strchr(key, ':');
		g_autofree gchar *kind = (colon != NULL)
			? g_strndup(key, (gsize)(colon - key)) : NULL;

		if (colon == NULL || !pack_has(manifest, source, kind, colon + 1)) {
			g_autofree gchar *meant = pack_items_called(manifest, source,
				colon != NULL ? colon + 1 : key);

			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "there is no '%s' in this pack to %s, so nothing was "
			            "taken in; %s%s", key,
			            what == NULL ? "resolve"
			                : g_str_has_prefix(what, "rename:") ? "rename"
			                                                    : what,
			            meant != NULL ? "did you mean "
			                : "name an item as KIND:ID, as the preview "
			                  "lists them",
			            meant != NULL ? meant : "");
			return FALSE;
		}

		if (g_strcmp0(what, "skip") != 0 && g_strcmp0(what, "replace") != 0 &&
		    g_strcmp0(what, "add") != 0 &&
		    (what == NULL || !g_str_has_prefix(what, "rename:"))) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s: '%s' is not skip, replace, add or rename:<id>",
			            key, what != NULL ? what : "");
			return FALSE;
		}

		if (g_strcmp0(kind, "skill") == 0 &&
		    g_str_has_prefix(what, "rename:")) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			            "%s: a skill's name is written in it, so it cannot "
			            "be renamed on the way in; skip it or replace yours",
			            key);
			return FALSE;
		}
	}

	return TRUE;
}

gboolean
clawt_fleet_pack_check_resolutions(const gchar  *source,
                                   JsonObject   *resolutions,
                                   GError      **error)
{
	g_autoptr(YamlNode) manifest = NULL;

	g_return_val_if_fail(source != NULL, FALSE);

	manifest = read_manifest(source, error);

	return manifest != NULL &&
	       resolutions_fit(manifest, source, resolutions, error);
}

/*
 * Every @member of a routine's condition at @node that is @from, made @to:
 * a leaf names a project, a team or another routine by its id.
 */
static void
rename_in_when(YamlNode *node, const gchar *member, const gchar *from,
               const gchar *to)
{
	guint i;

	if (node == NULL)
		return;

	if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) {
		YamlSequence *list = yaml_node_get_sequence(node);

		for (i = 0; i < yaml_sequence_get_length(list); i++)
			rename_in_when(yaml_sequence_get_element(list, i), member, from,
			               to);
	} else if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING) {
		YamlMapping *mapping = yaml_node_get_mapping(node);

		if (g_strcmp0(scalar_member(mapping, member), from) == 0)
			yaml_mapping_set_string_member(mapping, member, to);
		for (i = 0; i < yaml_mapping_get_size(mapping); i++)
			rename_in_when(yaml_mapping_get_value(mapping, i), member, from,
			               to);
	}
}

/* Every item of @section whose own @member is @from, made to say @to. */
static void
rename_member_of(YamlNode *manifest, const gchar *section,
                 const gchar *member, const gchar *from, const gchar *to)
{
	YamlSequence *items = section_of(manifest, section);
	guint i;

	for (i = 0; items != NULL && i < yaml_sequence_get_length(items); i++) {
		YamlNode *item = yaml_sequence_get_element(items, i);

		if (item_id(item) != NULL &&
		    g_strcmp0(scalar_member(yaml_node_get_mapping(item), member),
		              from) == 0)
			yaml_mapping_set_string_member(yaml_node_get_mapping(item),
			                               member, to);
	}
}

/*
 * What in the pack names an item that is renamed on its way in, made to
 * name it as it will be.
 *
 * Only the item's own `id` was changed, so a routine or a project of the
 * pack kept the old name -- which, a rename being for an id that is taken,
 * is the operator's own agent (#1034).  Renamed in two steps, through a
 * name nobody has, so `a` to `b` beside `b` to `c` does not make both `c`.
 */
static void
rename_references(YamlNode *manifest, JsonObject *resolutions)
{
	g_autoptr(GList) keys = (resolutions != NULL)
		? json_object_get_members(resolutions) : NULL;
	guint step;

	for (step = 0; step < 2; step++) {
		guint n = 0;
		GList *l;

		for (l = keys; l != NULL; l = l->next, n++) {
			const gchar *key = l->data;
			const gchar *what = json_object_get_string_member(resolutions,
			                                                  key);
			g_autofree gchar *between = g_strdup_printf("clawt-renaming-%u",
			                                            n);
			const gchar *id = strchr(key, ':') + 1;
			const gchar *from = (step == 0) ? id : between;
			const gchar *to;

			if (!g_str_has_prefix(what, "rename:"))
				continue;
			to = (step == 0) ? between : what + strlen("rename:");

			if (g_str_has_prefix(key, "agent:")) {
				clawt_config_rename_references(manifest, from, to);
			} else {
				g_autofree gchar *kind = g_strndup(key, id - key - 1);
				YamlSequence *routines = section_of(manifest, "routines");
				guint i;

				if (g_strcmp0(kind, "team") == 0)
					rename_member_of(manifest, "agents", "team", from, to);

				for (i = 0; routines != NULL &&
				            i < yaml_sequence_get_length(routines); i++) {
					YamlNode *item = yaml_sequence_get_element(routines, i);

					if (item_id(item) != NULL)
						rename_in_when(yaml_mapping_get_member(
							yaml_node_get_mapping(item), "when"),
							kind, from, to);
				}
			}
		}
	}
}

GPtrArray *
clawt_fleet_pack_skipped(ClawtConfig        *config,
                         ClawtSkillLibrary  *skills,
                         const gchar        *source,
                         JsonObject         *resolutions)
{
	g_autoptr(YamlNode) manifest = NULL;
	GPtrArray *skipped = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *dir = NULL;
	g_autoptr(GDir) listing = NULL;
	const gchar *name;
	guint s;
	guint i;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), skipped);
	g_return_val_if_fail(source != NULL, skipped);

	manifest = read_manifest(source, NULL);
	if (manifest != NULL)
		rename_references(manifest, resolutions);

	for (s = 0; manifest != NULL && SECTIONS[s] != NULL; s++) {
		YamlSequence *items = section_of(manifest, SECTIONS[s]);
		const gchar *kind = kind_of(SECTIONS[s]);

		for (i = 0; items != NULL && i < yaml_sequence_get_length(items);
		     i++) {
			YamlNode *item = yaml_sequence_get_element(items, i);
			const gchar *id = item_id(item);
			gboolean waits = FALSE;

			if (id == NULL ||
			    g_strcmp0(item_resolution(config, SECTIONS[s], item,
			                              resolutions, &waits), "skip") != 0)
				continue;
			g_ptr_array_add(skipped, waits
				? g_strdup_printf("%s:%s (your agents would read it; take it "
				                  "with %s:%s=add)", kind, id, kind, id)
				: g_strdup_printf("%s:%s", kind, id));
		}
	}

	dir = g_build_filename(source, "skills", NULL);
	listing = (skills != NULL) ? g_dir_open(dir, 0, NULL) : NULL;
	while (listing != NULL && (name = g_dir_read_name(listing)) != NULL)
		if (g_strcmp0(resolution_for(resolutions, "skill", name,
		                  clawt_skill_library_lookup(skills, name) != NULL),
		              "skip") == 0)
			g_ptr_array_add(skipped, g_strdup_printf("skill:%s", name));

	return skipped;
}

GPtrArray *
clawt_fleet_pack_left_out(ClawtConfig *config,
                          const gchar *source,
                          JsonObject  *resolutions)
{
	g_autoptr(YamlNode) manifest = NULL;
	GPtrArray *left = g_ptr_array_new_with_free_func(g_free);
	guint s;
	guint i;
	guint k;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), left);
	g_return_val_if_fail(source != NULL, left);

	manifest = read_manifest(source, NULL);
	if (manifest != NULL)
		rename_references(manifest, resolutions);

	for (s = 0; manifest != NULL && SECTIONS[s] != NULL; s++) {
		YamlSequence *items = section_of(manifest, SECTIONS[s]);

		for (i = 0; items != NULL && i < yaml_sequence_get_length(items);
		     i++) {
			YamlNode *item = yaml_sequence_get_element(items, i);
			g_autoptr(GPtrArray) places =
				g_ptr_array_new_with_free_func(g_free);

			if (item_id(item) == NULL ||
			    g_strcmp0(item_resolution(config, SECTIONS[s], item,
			                              resolutions, NULL), "skip") == 0)
				continue;
			leave_out_places(yaml_node_get_mapping(item), SECTIONS[s],
			                 places);
			for (k = 0; k < places->len; k++)
				g_ptr_array_add(left, g_strdup_printf("%s %s: %s",
					kind_of(SECTIONS[s]), item_id(item),
					(const gchar *)g_ptr_array_index(places, k)));
		}
	}

	return left;
}

/* Removes @id's item, leaving the comment above it to @successor. */
static void
take_out_item(YamlSequence *items, const gchar *id, YamlNode *successor)
{
	guint i;

	for (i = 0; items != NULL && i < yaml_sequence_get_length(items); i++) {
		YamlNode *item = yaml_sequence_get_element(items, i);

		if (g_strcmp0(item_id(item), id) == 0) {
			yaml_node_set_leading_comments(successor,
				yaml_node_get_leading_comments(item));
			yaml_node_set_blank_before(successor,
				yaml_node_get_blank_before(item));
			yaml_sequence_remove_element(items, i);
			return;
		}
	}
}

/* `runtime.autostart: false`, whatever the pack said: arrived held. */
static void
hold_agent(YamlNode *item)
{
	YamlMapping *mapping = yaml_node_get_mapping(item);
	YamlNode *runtime = yaml_mapping_get_member(mapping, "runtime");

	if (runtime == NULL || yaml_node_get_node_type(runtime) !=
	                       YAML_NODE_MAPPING) {
		g_autoptr(YamlNode) fresh = yaml_node_new_mapping(NULL);

		yaml_mapping_set_member(mapping, "runtime", fresh);
		runtime = yaml_mapping_get_member(mapping, "runtime");
	}

	yaml_mapping_set_boolean_member(yaml_node_get_mapping(runtime),
	                                "autostart", FALSE);
}

/*
 * An item that would act by itself, stopped until somebody says so.  An
 * agent was held and a routine was not, so one for an agent the fleet
 * already had was live as soon as the import was (#1034).
 */
static void
hold_item(const gchar *section, YamlNode *item)
{
	if (g_strcmp0(section, "agents") == 0)
		hold_agent(item);
	else if (g_strcmp0(section, "routines") == 0 ||
	         g_strcmp0(section, "triggers") == 0)
		yaml_mapping_set_boolean_member(yaml_node_get_mapping(item),
		                                "enabled", FALSE);
}

gchar *
clawt_fleet_pack_merge(ClawtConfig  *config,
                       const gchar  *source,
                       JsonObject   *resolutions,
                       gboolean      allow_dangerous,
                       GPtrArray   **out_taken,
                       GError      **error)
{
	g_autoptr(YamlNode) manifest = NULL;
	g_autoptr(YamlNode) merged = NULL;
	g_autofree gchar *current = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GPtrArray) taken = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) refused = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) asking = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(ClawtConfig) check = NULL;
	guint s;
	guint i;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), NULL);

	manifest = read_manifest(source, error);
	if (manifest == NULL)
		return NULL;

	if (!resolutions_fit(manifest, source, resolutions, error))
		return NULL;
	rename_references(manifest, resolutions);

	current = clawt_config_to_string(config);
	/* This becomes clawtilla.yaml, so what somebody wrote in it stays. */
	merged = parse_tree(current, TRUE, error);
	if (merged == NULL)
		return NULL;

	for (s = 0; SECTIONS[s] != NULL; s++) {
		YamlSequence *items = section_of(manifest, SECTIONS[s]);
		const gchar *kind = kind_of(SECTIONS[s]);

		for (i = 0; items != NULL && i < yaml_sequence_get_length(items);
		     i++) {
			YamlNode *item = yaml_sequence_get_element(items, i);
			const gchar *id = item_id(item);
			const gchar *what;
			g_autoptr(YamlNode) copy = NULL;
			g_autoptr(GPtrArray) dangerous = NULL;
			g_autoptr(GPtrArray) references = NULL;
			g_autoptr(GPtrArray) places = NULL;
			const gchar *as;

			if (id == NULL)
				continue;

			what = item_resolution(config, SECTIONS[s], item, resolutions,
			                       NULL);

			if (g_strcmp0(what, "skip") == 0)
				continue;

			/* Whatever it was told: it would run or read as it lands. */
			references = g_ptr_array_new_with_free_func(g_free);
			find_references(yaml_node_get_mapping(item), SECTIONS[s],
			                references);
			if (references->len > 0) {
				g_autofree gchar *keys = NULL;

				g_ptr_array_add(references, NULL);
				keys = g_strjoinv(", ", (gchar **)references->pdata);
				g_ptr_array_add(asking, g_strdup_printf("%s %s (%s)", kind,
				                                        id, keys));
				continue;
			}

			/* A place on somebody else's machine is not one on this. */
			places = g_ptr_array_new_with_free_func(g_free);
			leave_out_places(yaml_node_get_mapping(item), SECTIONS[s],
			                 places);

			/* Nothing comes in that widens what agents may do, unasked. */
			dangerous = g_ptr_array_new_with_free_func(g_free);
			find_asking(config, yaml_node_get_mapping(item), SECTIONS[s], "",
			            dangerous);
			find_awaited(config, SECTIONS[s],
			             g_str_has_prefix(what, "rename:")
			                 ? what + strlen("rename:") : id, dangerous);
			if (g_strcmp0(what, "replace") == 0) {
				YamlMapping *mine =
					item_called(section_of(merged, SECTIONS[s]), id);

				if (mine != NULL)
					drop_same_names(mine, yaml_node_get_mapping(item),
					                SECTIONS[s], dangerous);
				if (mine != NULL)
					find_lost(config, mine, yaml_node_get_mapping(item),
					          SECTIONS[s], dangerous);
			}
			if (dangerous->len > 0 && !allow_dangerous) {
				g_ptr_array_add(refused, asking_text(kind, id, dangerous));
				continue;
			}

			copy = yaml_node_copy(item);
			as = id;

			if (g_str_has_prefix(what, "rename:")) {
				as = what + strlen("rename:");

				if (!clawt_is_valid_id(as) ||
				    item_exists(config, SECTIONS[s], as)) {
					g_set_error(error, CLAWT_ERROR,
					            CLAWT_ERROR_INVALID_ARGUMENT,
					            "%s %s cannot be renamed to '%s': not a "
					            "usable id, or already taken", kind, id, as);
					return NULL;
				}

				yaml_mapping_set_string_member(yaml_node_get_mapping(copy),
				                               "id", as);
			} else if (g_strcmp0(what, "replace") == 0) {
				take_out_item(section_of(merged, SECTIONS[s]), id, copy);
			} else if (g_strcmp0(what, "add") != 0) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				            "%s %s: '%s' is not skip, replace, add or "
				            "rename:<id>", kind, id, what);
				return NULL;
			} else if (item_exists(config, SECTIONS[s], id)) {
				g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
				            "%s %s already exists: skip it, replace it or "
				            "rename it", kind, id);
				return NULL;
			}

			hold_item(SECTIONS[s], copy);

			if (!clawt_config_list_add(merged, SECTIONS[s], copy, error))
				return NULL;
			g_ptr_array_add(taken, g_strdup_printf("%s:%s", kind, as));
		}
	}

	if (asking->len > 0) {
		g_autofree gchar *list = NULL;

		g_ptr_array_add(asking, NULL);
		list = g_strjoinv("; ", (gchar **)asking->pdata);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "these would have this machine run a command, or read a "
		            "file or a variable of yours, for a secret, which a pack "
		            "may not, so nothing was taken in: %s. Skip them, or take "
		            "those keys out of the pack and set them here "
		            "afterwards", list);
		return NULL;
	}

	if (refused->len > 0) {
		g_autofree gchar *list = NULL;

		g_ptr_array_add(refused, NULL);
		list = g_strjoinv(". ", (gchar **)refused->pdata);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "these have settings that are not known to be harmless "
		            "here, so nothing was taken in: %s. Import with "
		            "allow_dangerous to take them as they are, or skip them",
		            list);
		return NULL;
	}

	/* Loaded before it is handed back: a merge that will not load is not. */
	text = tree_text(merged);
	check = clawt_config_load_from_string(text, error);
	if (check == NULL)
		return NULL;

	/* And what is reported as taken in is there to be found. */
	for (i = 0; i < taken->len; i++) {
		const gchar *item = g_ptr_array_index(taken, i);
		const gchar *id = strchr(item, ':') + 1;
		gboolean there = FALSE;

		for (s = 0; SECTIONS[s] != NULL; s++) {
			g_autofree gchar *prefix = g_strconcat(kind_of(SECTIONS[s]), ":",
			                                       NULL);

			if (g_str_has_prefix(item, prefix))
				there = item_exists(check, SECTIONS[s], id);
		}
		if (!there) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "%s from the pack is not in the configuration it "
			            "would make, so nothing was taken in", item);
			return NULL;
		}
	}

	if (out_taken != NULL)
		*out_taken = g_steal_pointer(&taken);

	return g_steal_pointer(&text);
}

/* What an import is told to do with the pack's skill @name. */
static const gchar *
skill_resolution(ClawtSkillLibrary *skills, JsonObject *resolutions,
                 const gchar *name)
{
	return resolution_for(resolutions, "skill", name,
	                      clawt_skill_library_lookup(skills, name) != NULL);
}

/* What the staging directory's own name starts with. */
#define STAGING_PREFIX ".clawt-import-"

/* In it: the checksum of the configuration the import is to end in. */
#define STAGING_CONFIG ".config"

/*
 * A directory beside the skills, on their filesystem, with every skill of
 * the pack that is to come in imported into it: the whole of what the
 * library checks, before anything of the operator's is touched.  A skill
 * was removed first and its replacement read after, so one that would not
 * load cost them their own copy (#1034).
 *
 * %NULL with @error when one would not come in; nothing is left then.
 */
static gchar *
stage_skills(ClawtSkillLibrary *skills, const gchar *dir,
             JsonObject *resolutions, GError **error)
{
	const gchar *root = clawt_skill_library_get_directory(skills);
	g_autoptr(ClawtSkillLibrary) trial = NULL;
	g_autoptr(GDir) listing = NULL;
	g_autofree gchar *staging = NULL;
	const gchar *name;

	if (root == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
		                    "no skills directory is configured");
		return NULL;
	}
	if (!clawt_ensure_dir(root, 0700, error))
		return NULL;

	/* No SKILL.md of its own, so a scan of the library passes it by. */
	staging = g_build_filename(root, STAGING_PREFIX "XXXXXX", NULL);
	if (g_mkdtemp_full(staging, 0700) == NULL) {
		gint saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "%s: %s", staging, g_strerror(saved));
		return NULL;
	}

	trial = clawt_skill_library_new(staging);
	listing = g_dir_open(dir, 0, NULL);

	while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
		g_autofree gchar *from = g_build_filename(dir, name, NULL);
		const gchar *what = skill_resolution(skills, resolutions, name);
		g_autofree gchar *mine = NULL;
		g_autoptr(GError) local = NULL;
		ClawtSkill *tried;
		gboolean there;

		if (g_strcmp0(what, "skip") == 0)
			continue;

		mine = clawt_skill_directory_for(root, name);
		there = mine != NULL && g_file_test(mine, G_FILE_TEST_EXISTS);

		/* Refused by the library, in its words: there is none here. */
		if (g_strcmp0(what, "replace") == 0 && !there) {
			clawt_skill_library_remove(skills, name, &local);
			goto refused;
		}
		/* One the library could not read is still the operator's. */
		if (g_strcmp0(what, "replace") != 0 && there) {
			g_set_error(&local, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
			            "%s is already here; replace or skip it", mine);
			goto refused;
		}

		tried = clawt_skill_library_import(trial, from, "fleet pack", &local);
		if (tried != NULL && g_strcmp0(clawt_skill_get_name(tried),
		                               name) == 0)
			continue;

refused:
		if (local != NULL)
			g_set_error(error, local->domain, local->code,
			            "skill %s cannot come in, so nothing was taken in: "
			            "%s", name, local->message);
		else
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
			            "skill %s cannot come in, so nothing was taken in: "
			            "its SKILL.md does not load under that name", name);
		clawt_remove_tree(staging, root, NULL);
		return NULL;
	}

	return g_steal_pointer(&staging);
}

/*
 * Everything an import did to the skills at @root, undone from what it
 * kept in @staging: a skill that came in is taken out, and one of the
 * operator's that made way for it is moved back.  %FALSE when one could not
 * be; @staging is all there is of it then, and stays.
 */
static gboolean
undo_skills(const gchar *root, const gchar *staging)
{
	g_autoptr(GDir) listing = g_dir_open(staging, 0, NULL);
	const gchar *entry;
	gboolean whole = TRUE;

	while (listing != NULL && (entry = g_dir_read_name(listing)) != NULL) {
		gboolean old = g_str_has_suffix(entry, ".old");
		g_autofree gchar *name = NULL;
		g_autofree gchar *mine = NULL;
		g_autofree gchar *held = NULL;

		if (!old && !g_str_has_suffix(entry, ".new"))
			continue;
		name = g_strndup(entry, strlen(entry) - 4);
		mine = clawt_skill_directory_for(root, name);
		if (mine == NULL)
			continue;

		if (g_file_test(mine, G_FILE_TEST_EXISTS))
			clawt_remove_tree(mine, root, NULL);
		if (!old)
			continue;
		held = g_build_filename(staging, entry, NULL);
		if (g_rename(held, mine) != 0) {
			g_warning("fleet pack: your skill %s is in %s, and could not be "
			          "moved back: %s", name, held, g_strerror(errno));
			whole = FALSE;
		}
	}

	if (whole)
		clawt_remove_tree(staging, root, NULL);
	return whole;
}

/*
 * The skill @name out of the pack at @from, in place of the one there is.
 * That one is moved aside into @staging, and a new one is written down
 * there, before anything changes: what undo_skills() goes by.
 */
static gboolean
swap_skill_in(ClawtSkillLibrary *skills, const gchar *from,
              const gchar *name, gboolean replace, const gchar *staging,
              GError **error)
{
	const gchar *root = clawt_skill_library_get_directory(skills);
	g_autofree gchar *mine = clawt_skill_directory_for(root, name);
	g_autofree gchar *held = g_strconcat(staging, "/", name, ".old", NULL);
	g_autofree gchar *fresh = g_strconcat(staging, "/", name, ".new", NULL);
	ClawtSkill *imported;

	if (replace) {
		if (g_rename(mine, held) != 0) {
			gint saved = errno;

			g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
			            "%s could not be moved aside: %s", mine,
			            g_strerror(saved));
			return FALSE;
		}
	} else if (!g_file_set_contents(fresh, "", 0, error)) {
		return FALSE;
	}

	imported = clawt_skill_library_import(skills, from, "fleet pack", error);
	if (imported == NULL)
		return FALSE;

	copy_tests(from, clawt_skill_get_directory(imported), NULL);
	return TRUE;
}

void
clawt_fleet_pack_install_finish(ClawtSkillLibrary *skills,
                                const gchar       *staging,
                                gboolean           saved)
{
	const gchar *root;

	if (staging == NULL || skills == NULL)
		return;

	root = clawt_skill_library_get_directory(skills);
	if (saved) {
		clawt_remove_tree(staging, root, NULL);
		return;
	}

	undo_skills(root, staging);
	clawt_skill_library_scan(skills);
}

void
clawt_fleet_pack_recover(const gchar *skills_dir, const gchar *config_path)
{
	g_autoptr(GDir) listing = NULL;
	g_autoptr(GPtrArray) left = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *now = NULL;
	const gchar *entry;
	gsize length = 0;
	guint i;

	g_return_if_fail(skills_dir != NULL);

	listing = g_dir_open(skills_dir, 0, NULL);
	left = g_ptr_array_new_with_free_func(g_free);
	while (listing != NULL && (entry = g_dir_read_name(listing)) != NULL)
		if (g_str_has_prefix(entry, STAGING_PREFIX))
			g_ptr_array_add(left, g_build_filename(skills_dir, entry, NULL));
	if (left->len == 0)
		return;

	if (config_path != NULL &&
	    g_file_get_contents(config_path, &text, &length, NULL))
		now = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
		                                  (const guchar *)text, length);

	for (i = 0; i < left->len; i++) {
		const gchar *staging = g_ptr_array_index(left, i);
		g_autofree gchar *path = g_build_filename(staging, STAGING_CONFIG,
		                                          NULL);
		g_autofree gchar *meant = NULL;

		if (g_file_test(staging, G_FILE_TEST_IS_SYMLINK) ||
		    !g_file_test(staging, G_FILE_TEST_IS_DIR))
			continue;

		/*
		 * The configuration is the last thing an import writes, so when
		 * it is the one that was meant, the import was whole.
		 */
		if (g_file_get_contents(path, &meant, NULL, NULL) &&
		    g_strcmp0(meant, now) == 0) {
			clawt_remove_tree(staging, skills_dir, NULL);
			continue;
		}

		g_message("fleet pack: an import stopped before its configuration "
		          "was saved; its skills are taken out and yours put back");
		undo_skills(skills_dir, staging);
	}
}

gboolean
clawt_fleet_pack_install_files(ClawtConfig        *config,
                               ClawtSkillLibrary  *skills,
                               const gchar        *source,
                               GPtrArray          *taken,
                               JsonObject         *resolutions,
                               GError            **error)
{
	g_autofree gchar *staging = NULL;

	if (!clawt_fleet_pack_install_begin(config, skills, source, NULL, taken,
	                                    resolutions, &staging, error))
		return FALSE;

	clawt_fleet_pack_install_finish(skills, staging, TRUE);
	return TRUE;
}

gboolean
clawt_fleet_pack_install_begin(ClawtConfig        *config,
                               ClawtSkillLibrary  *skills,
                               const gchar        *source,
                               const gchar        *config_text,
                               GPtrArray          *taken,
                               JsonObject         *resolutions,
                               gchar             **out_staging,
                               GError            **error)
{
	g_autofree gchar *skills_dir = g_build_filename(source, "skills", NULL);
	g_autofree gchar *staging = NULL;
	guint i;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), FALSE);
	g_return_val_if_fail(out_staging != NULL, FALSE);

	*out_staging = NULL;

	/* First, so a skill that will not load leaves no persona file either. */
	if (skills != NULL && g_file_test(skills_dir, G_FILE_TEST_IS_DIR)) {
		staging = stage_skills(skills, skills_dir, resolutions, error);
		if (staging == NULL)
			return FALSE;
		if (config_text != NULL) {
			g_autofree gchar *path = g_build_filename(staging, STAGING_CONFIG,
			                                          NULL);
			g_autofree gchar *sum = g_compute_checksum_for_string(
				G_CHECKSUM_SHA256, config_text, -1);

			if (!g_file_set_contents(path, sum, -1, error)) {
				clawt_fleet_pack_install_finish(skills, staging, FALSE);
				return FALSE;
			}
		}
	}

	/* Persona files, into each taken agent's workspace, never over one. */
	for (i = 0; taken != NULL && i < taken->len; i++) {
		const gchar *entry = g_ptr_array_index(taken, i);
		const gchar *as;
		const gchar *from_id;
		ClawtAgentConfig *agent;
		g_autofree gchar *from_dir = NULL;
		g_autoptr(GDir) listing = NULL;
		const gchar *name;
		g_autofree gchar *workspace = NULL;

		if (!g_str_has_prefix(entry, "agent:"))
			continue;

		as = entry + strlen("agent:");
		from_id = as;

		/* a renamed agent's files are under its old name in the pack */
		if (resolutions != NULL) {
			GList *keys = json_object_get_members(resolutions);
			GList *l;

			for (l = keys; l != NULL; l = l->next) {
				const gchar *key = l->data;
				const gchar *value = json_object_get_string_member(
					resolutions, key);

				if (g_str_has_prefix(key, "agent:") &&
				    g_str_has_prefix(value, "rename:") &&
				    g_strcmp0(value + strlen("rename:"), as) == 0)
					from_id = key + strlen("agent:");
			}
			g_list_free(keys);
		}

		agent = clawt_config_get_agent(config, as);
		if (agent == NULL)
			continue;

		workspace = clawt_agent_config_get_workspace(agent);
		from_dir = g_build_filename(source, "agents", from_id, NULL);
		listing = g_dir_open(from_dir, 0, NULL);

		while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
			g_autofree gchar *from = NULL;
			g_autofree gchar *to = NULL;

			if (!g_str_has_suffix(name, ".org") || strchr(name, '/') != NULL)
				continue;

			from = g_build_filename(from_dir, name, NULL);
			to = g_build_filename(workspace, name, NULL);

			if (g_file_test(to, G_FILE_TEST_EXISTS))
				continue;

			if (!copy_file(from, to, error)) {
				if (staging != NULL)
					clawt_remove_tree(staging,
						clawt_skill_library_get_directory(skills), NULL);
				return FALSE;
			}
		}
	}

	/* Skills, through the library's own import: disabled, markdown only. */
	if (staging != NULL) {
		g_autoptr(GDir) listing = g_dir_open(skills_dir, 0, NULL);
		gboolean ok = TRUE;
		const gchar *name;

		while (ok && listing != NULL &&
		       (name = g_dir_read_name(listing)) != NULL) {
			g_autofree gchar *from = g_build_filename(skills_dir, name, NULL);
			const gchar *what = skill_resolution(skills, resolutions, name);

			if (g_strcmp0(what, "skip") == 0)
				continue;
			ok = swap_skill_in(skills, from, name,
			                   g_strcmp0(what, "replace") == 0, staging,
			                   error);
			if (ok && taken != NULL)
				g_ptr_array_add(taken, g_strdup_printf("skill:%s", name));
		}

		if (!ok) {
			clawt_fleet_pack_install_finish(skills, staging, FALSE);
			return FALSE;
		}
	}

	*out_staging = g_steal_pointer(&staging);
	return TRUE;
}

/* ── What a client says of it ────────────────────────────────────── */

/* The strings of @object's list @name after @before, or nothing. */
static gboolean
append_list(GString *out, JsonObject *object, const gchar *name,
            const gchar *before)
{
	JsonNode *node = json_object_get_member(object, name);
	JsonArray *list = (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
		? json_node_get_array(node) : NULL;
	guint i;

	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
		g_string_append_printf(out, "%s%s", i == 0 ? before : ", ",
		                       json_array_get_string_element(list, i));

	return i > 0;
}

/* As append_list(), with how many there are: `<before>3 settings: ...`. */
static void
append_counted(GString *out, JsonObject *object, const gchar *name,
               const gchar *before)
{
	JsonNode *node = json_object_get_member(object, name);
	guint count = (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
		? json_array_get_length(json_node_get_array(node)) : 0;
	g_autofree gchar *start = g_strdup_printf("%s%u setting%s: ", before,
	                                          count, count == 1 ? "" : "s");

	append_list(out, object, name, start);
}

gchar *
clawt_fleet_pack_preview_line(JsonObject *item)
{
	GString *out = g_string_new(NULL);
	const gchar *about;

	g_return_val_if_fail(item != NULL, NULL);

	g_string_printf(out, "%s %s: %s",
		json_object_get_string_member_with_default(item, "kind", ""),
		json_object_get_string_member_with_default(item, "id", ""),
		json_object_get_boolean_member_with_default(item, "exists", FALSE)
			? "exists, skipped unless replaced or renamed" : "new");

	about = json_object_get_string_member_with_default(item, "about", NULL);
	if (about != NULL)
		g_string_append_printf(out, "; %s", about);
	append_list(out, item, "reaches", "; not taken unless you add it, since "
	            "these agents of yours would read it: ");
	append_counted(out, item, "dangerous", "; needs allow_dangerous, for ");
	append_counted(out, item, "replacing", "; replacing yours needs it too, "
	               "for ");
	append_list(out, item, "refused", "; cannot come in, it would read a "
	            "secret of this machine: ");
	append_list(out, item, "left_out", "; left out, a place on another "
	            "machine: ");

	return g_string_free(out, FALSE);
}

gchar *
clawt_fleet_pack_import_text(JsonObject *reply)
{
	GString *out = g_string_new(NULL);

	g_return_val_if_fail(reply != NULL, NULL);

	append_list(out, reply, "taken", "Taken in: ");
	if (out->len == 0)
		g_string_append(out, "Nothing new was taken in");
	g_string_append(out, ".");
	append_list(out, reply, "skipped", " Skipped: ");
	if (append_list(out, reply, "left_out", " Left out, because they name "
	                "places on the machine the pack is from: "))
		g_string_append(out, ". Set the ones you want here.");
	g_string_append(out, " Agents, routines and triggers are held and skills "
	                     "disabled until you turn them on.");

	return g_string_free(out, FALSE);
}
