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
 * Keys that name this machine rather than the fleet: left behind, and
 * said so.  An agent's `workspace` is a path here; on the new machine
 * the default under defaults.workspace_root is the right one.
 */
static gboolean
machine_specific(const gchar *path)
{
	return g_strcmp0(path, "agents.workspace") == 0;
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
		const gchar *inner = strchr(child, '.') + 1;

		if (credential(child, key) || machine_specific(child)) {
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
			if (strip_scalar(node, label, inner, to_fill))
				yaml_mapping_remove_member(mapping, key);
			break;
		case YAML_NODE_NULL:
			break;
		}
	}
}

/* Whether a scalar reads as "on" -- false, 0, no and empty do not. */
static gboolean
truthy(YamlNode *node)
{
	const gchar *text;

	if (node == NULL)
		return FALSE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return TRUE;

	text = yaml_node_get_string(node);

	return text != NULL && *text != '\0' &&
	       g_ascii_strcasecmp(text, "false") != 0 &&
	       g_ascii_strcasecmp(text, "no") != 0 && g_strcmp0(text, "0") != 0;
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

/* The dangerous settings an item turns on, as key paths. */
static void
find_dangerous(YamlMapping *mapping,
               const gchar *path,
               GPtrArray   *found)
{
	g_auto(GStrv) keys = member_names(mapping);
	guint k;

	for (k = 0; keys[k] != NULL; k++) {
		const gchar *key = keys[k];
		g_autofree gchar *child = g_strconcat(path, ".", key, NULL);
		YamlNode *node = yaml_mapping_get_member(mapping, key);
		const ClawtSchemaEntry *entry = clawt_config_schema_lookup(child);

		if (entry != NULL && (entry->flags & CLAWT_SCHEMA_FLAG_DANGEROUS) &&
		    entry->type != CLAWT_SCHEMA_SECTION && truthy(node))
			g_ptr_array_add(found, g_strdup(strchr(child, '.') + 1));

		if (node != NULL && yaml_node_get_node_type(node) ==
		                    YAML_NODE_MAPPING)
			find_dangerous(yaml_node_get_mapping(node), child, found);
	}

	/* A host computer is the host: that is the widening in itself. */
	if (g_strcmp0(path, "agents") == 0) {
		YamlNode *computer = yaml_mapping_get_member(mapping, "computer");

		if (computer != NULL &&
		    yaml_node_get_node_type(computer) == YAML_NODE_MAPPING &&
		    g_strcmp0(yaml_mapping_get_string_member(
		                  yaml_node_get_mapping(computer), "type"),
		              "host") == 0)
			g_ptr_array_add(found, g_strdup("computer.type: host"));
	}

	if (g_strcmp0(path, "routines") == 0)
		find_programs(yaml_mapping_get_member(mapping, "when"), found);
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
 * Whom a routine or a trigger wakes and when, for the preview; %NULL for
 * the other kinds.
 */
static gchar *
item_about(const gchar *section, YamlMapping *mapping)
{
	static const gchar *const when[] = {
		"every", "schedule", "at", "weekday", "cron", NULL
	};
	YamlNode *others = yaml_mapping_get_member(mapping, "agents");
	g_autoptr(GString) named = g_string_new(scalar_member(mapping, "agent"));
	g_autofree gchar *agent = NULL;
	GString *about;
	guint i;

	/* A trigger may spread its deliveries over several. */
	if (others != NULL &&
	    yaml_node_get_node_type(others) == YAML_NODE_SEQUENCE) {
		YamlSequence *list = yaml_node_get_sequence(others);

		for (i = 0; i < yaml_sequence_get_length(list); i++) {
			YamlNode *one = yaml_sequence_get_element(list, i);

			if (one != NULL &&
			    yaml_node_get_node_type(one) == YAML_NODE_SCALAR)
				g_string_append_printf(named, "%s%s",
				                       named->len > 0 ? ", " : "",
				                       yaml_node_get_string(one));
		}
	}
	agent = plain_line(named->len > 0 ? named->str : "(no agent)");

	if (g_strcmp0(section, "triggers") == 0) {
		g_autofree gchar *provider =
			plain_line(scalar_member(mapping, "provider"));

		return g_strdup_printf("wakes %s when a %s%sdelivery arrives", agent,
		                       provider, *provider != '\0' ? " " : "");
	}
	if (g_strcmp0(section, "routines") != 0)
		return NULL;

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

JsonNode *
clawt_fleet_pack_preview(ClawtConfig        *config,
                         ClawtSkillLibrary  *skills,
                         const gchar        *source,
                         GError            **error)
{
	g_autoptr(YamlNode) manifest = NULL;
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
			g_autofree gchar *about = NULL;
			guint d;

			if (id == NULL)
				continue;

			dangerous = g_ptr_array_new_with_free_func(g_free);
			find_dangerous(yaml_node_get_mapping(item), SECTIONS[s],
			               dangerous);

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
			json_builder_set_member_name(builder, "dangerous");
			json_builder_begin_array(builder);
			for (d = 0; d < dangerous->len; d++)
				json_builder_add_string_value(builder,
				                              g_ptr_array_index(dangerous, d));
			json_builder_end_array(builder);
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

	for (s = 0; manifest != NULL && SECTIONS[s] != NULL; s++) {
		YamlSequence *items = section_of(manifest, SECTIONS[s]);
		const gchar *kind = kind_of(SECTIONS[s]);

		for (i = 0; items != NULL && i < yaml_sequence_get_length(items);
		     i++) {
			const gchar *id = item_id(yaml_sequence_get_element(items, i));

			if (id != NULL &&
			    g_strcmp0(resolution_for(resolutions, kind, id,
			                  item_exists(config, SECTIONS[s], id)),
			              "skip") == 0)
				g_ptr_array_add(skipped, g_strdup_printf("%s:%s", kind, id));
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
			const gchar *as;

			if (id == NULL)
				continue;

			what = resolution_for(resolutions, kind, id,
			                      item_exists(config, SECTIONS[s], id));

			if (g_strcmp0(what, "skip") == 0)
				continue;

			/* Nothing comes in that widens what agents may do, unasked. */
			dangerous = g_ptr_array_new_with_free_func(g_free);
			find_dangerous(yaml_node_get_mapping(item), SECTIONS[s],
			               dangerous);
			if (dangerous->len > 0 && !allow_dangerous) {
				g_autofree gchar *keys = NULL;

				g_ptr_array_add(dangerous, NULL);
				keys = g_strjoinv(", ", (gchar **)dangerous->pdata);
				g_ptr_array_add(refused, g_strdup_printf("%s %s (%s)", kind,
				                                         id, keys));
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

	if (refused->len > 0) {
		g_autofree gchar *list = NULL;

		g_ptr_array_add(refused, NULL);
		list = g_strjoinv("; ", (gchar **)refused->pdata);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
		            "these would turn on dangerous settings or run programs, so nothing was "
		            "taken in: %s. Import with allow_dangerous to take them "
		            "anyway, or skip them", list);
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
	staging = g_build_filename(root, ".clawt-import-XXXXXX", NULL);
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
 * The skill @name out of the pack at @from, in place of the one there is.
 * That one is moved aside into @staging and goes with it; when the new one
 * does not come in after all, it is moved back.
 */
static gboolean
swap_skill_in(ClawtSkillLibrary *skills, const gchar *from,
              const gchar *name, gboolean replace, const gchar *staging,
              GError **error)
{
	const gchar *root = clawt_skill_library_get_directory(skills);
	g_autofree gchar *mine = clawt_skill_directory_for(root, name);
	g_autofree gchar *held = g_strconcat(staging, "/", name, ".old", NULL);
	ClawtSkill *imported;

	if (replace && g_rename(mine, held) != 0) {
		gint saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "%s could not be moved aside: %s", mine,
		            g_strerror(saved));
		clawt_remove_tree(staging, root, NULL);
		return FALSE;
	}

	imported = clawt_skill_library_import(skills, from, "fleet pack", error);
	if (imported != NULL) {
		copy_tests(from, clawt_skill_get_directory(imported), NULL);
		return TRUE;
	}

	if (replace) {
		clawt_remove_tree(mine, root, NULL);
		if (g_rename(held, mine) != 0) {
			/* It is all there is of it, so @staging stays. */
			g_prefix_error(error, "%s is yours, and could not be moved "
			               "back: ", held);
			return FALSE;
		}
		clawt_skill_library_scan(skills);
	}
	clawt_remove_tree(staging, root, NULL);

	return FALSE;
}

gboolean
clawt_fleet_pack_install_files(ClawtConfig        *config,
                               ClawtSkillLibrary  *skills,
                               const gchar        *source,
                               GPtrArray          *taken,
                               JsonObject         *resolutions,
                               GError            **error)
{
	g_autofree gchar *skills_dir = g_build_filename(source, "skills", NULL);
	g_autofree gchar *staging = NULL;
	guint i;

	g_return_val_if_fail(CLAWT_IS_CONFIG(config), FALSE);

	/* First, so a skill that will not load leaves no persona file either. */
	if (skills != NULL && g_file_test(skills_dir, G_FILE_TEST_IS_DIR)) {
		staging = stage_skills(skills, skills_dir, resolutions, error);
		if (staging == NULL)
			return FALSE;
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

			if (g_strcmp0(what, "skip") != 0)
				ok = swap_skill_in(skills, from, name,
				                   g_strcmp0(what, "replace") == 0,
				                   staging, error);
		}

		/* When it failed, swap_skill_in() has seen to it. */
		if (ok)
			clawt_remove_tree(staging,
			                  clawt_skill_library_get_directory(skills),
			                  NULL);
		return ok;
	}

	return TRUE;
}

/* ── What a client says of it ────────────────────────────────────── */

/* The strings of @object's list @name after @before, or nothing. */
static void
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
	append_list(out, item, "dangerous", "; dangerous: ");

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
	g_string_append(out, " Agents, routines and triggers are held and skills "
	                     "disabled until you turn them on.");

	return g_string_free(out, FALSE);
}
