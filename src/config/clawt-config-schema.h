/*
 * clawt-config-schema.h - The single source of truth for configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every configuration option clawtilla understands is declared once, in the
 * table in clawt-config-schema.c.  Five things are generated from it:
 *
 *   - data/example-config.yaml   every option, its default, its comment
 *   - data/default-config.yaml   what `clawtilla --generate-config` prints
 *   - docs/configuration-options.org   the reference table
 *   - validation                 unknown and malformed keys, with line numbers
 *   - the canonical comments re-attached when the config is written back
 *
 * The alternative -- a hand-written YAML file, a hand-written docs table and
 * a hand-written validator, all describing the same options -- is three
 * things to keep in step and no way to notice when they drift.  Here a test
 * fails instead.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * ClawtSchemaType:
 * @CLAWT_SCHEMA_STRING: a string
 * @CLAWT_SCHEMA_BOOLEAN: true or false
 * @CLAWT_SCHEMA_INT: a whole number
 * @CLAWT_SCHEMA_DOUBLE: a fractional number
 * @CLAWT_SCHEMA_ENUM: one of a fixed set of nicknames
 * @CLAWT_SCHEMA_STRING_LIST: a sequence of strings
 * @CLAWT_SCHEMA_PATH: a filesystem path; "~" is expanded
 * @CLAWT_SCHEMA_SECRET: a secret reference, never a literal value
 * @CLAWT_SCHEMA_MAPPING: a free-form mapping whose keys we do not constrain
 * @CLAWT_SCHEMA_SECTION: a container for other options, not a value itself
 * @CLAWT_SCHEMA_LIST_OF: a sequence of mappings described by a sub-schema
 *
 * The kind of value an option holds.
 */
typedef enum {
    CLAWT_SCHEMA_SECTION = 0,
    CLAWT_SCHEMA_STRING,
    CLAWT_SCHEMA_BOOLEAN,
    CLAWT_SCHEMA_INT,
    CLAWT_SCHEMA_DOUBLE,
    CLAWT_SCHEMA_ENUM,
    CLAWT_SCHEMA_STRING_LIST,
    CLAWT_SCHEMA_PATH,
    CLAWT_SCHEMA_SECRET,
    CLAWT_SCHEMA_MAPPING,
    CLAWT_SCHEMA_LIST_OF
} ClawtSchemaType;

/**
 * ClawtSchemaFlags:
 * @CLAWT_SCHEMA_FLAG_NONE: nothing special
 * @CLAWT_SCHEMA_FLAG_REQUIRED: the config is invalid without it
 * @CLAWT_SCHEMA_FLAG_COMMENTED: written out commented in the starter config
 * @CLAWT_SCHEMA_FLAG_DANGEROUS: enabling it hands over real authority
 * @CLAWT_SCHEMA_FLAG_PER_AGENT: also valid inside an agent block
 * @CLAWT_SCHEMA_FLAG_INERT: parsed and stored, and nothing in this build reads it
 * @CLAWT_SCHEMA_FLAG_ARGV: a list of strings that is a command's argv
 * @CLAWT_SCHEMA_FLAG_AGENT_REF: its value, a value in its list, or a key
 *   of its mapping, may be an agent's id
 * @CLAWT_SCHEMA_FLAG_PORT: a number that is a port, 0 to 65535
 * @CLAWT_SCHEMA_FLAG_PACK_OK: harmless in a fleet pack, whatever its value
 * @CLAWT_SCHEMA_FLAG_TEAM_REF: its value, or a value in its list, is a team id
 *
 * @CLAWT_SCHEMA_FLAG_COMMENTED is what keeps `--generate-config` usable:
 * a starter file that set every option would be a wall of defaults, so
 * only the ones worth deciding immediately are left live.
 *
 * @CLAWT_SCHEMA_FLAG_DANGEROUS drives the extra warning text in the
 * generated config and the docs.  Handing an agent an unconfined host
 * should read like a decision, not a setting.
 *
 * @CLAWT_SCHEMA_FLAG_INERT is an admission rather than a behaviour.  An
 * audit found nine options that were accepted, saved, reported back as
 * set, and consulted by no code at all -- `rooms.max_hops` reached a
 * #ClawtRoom and every hop was still counted against the fleet limit,
 * and `agents.computer.container.network` reached the container object
 * and was never put in the podman request.  Deleting such a key would
 * be worse than keeping it: a config that sets one would gain an
 * "unknown configuration key" warning explaining nothing.  So the key
 * stays, its documentation says plainly that nothing reads it, and
 * clawt_config_load() warns naming it when somebody actually sets one.
 * Clearing the flag is what implementing the option looks like.
 *
 * @CLAWT_SCHEMA_FLAG_ARGV marks a %CLAWT_SCHEMA_STRING_LIST that is run as
 * a program and its arguments, never through a shell. Set from one string
 * (a client's text field, `agent set`) it is split into words the way a
 * shell would split them, and a line using a shell operator is refused
 * rather than split -- the comma rule every other list follows would cut
 * an argument containing a comma in two.
 *
 * @CLAWT_SCHEMA_FLAG_AGENT_REF marks a %CLAWT_SCHEMA_STRING or
 * %CLAWT_SCHEMA_STRING_LIST whose value names an agent by id -- a room's
 * members, a routine's agent, who reviews a project -- and a
 * %CLAWT_SCHEMA_MAPPING keyed by agent id (`integrations.per_agent`).  A
 * string may also hold several ids with commas between them, or the id of
 * a room that carries the agent's (`dm:kudu:user`).  `agent rename`
 * rewrites every value so marked, by walking the schema rather than a
 * list of its own (since 0.92.0), so a key that names an agent and is
 * not marked keeps the old id after a rename.  Mark one when adding it.
 *
 * @CLAWT_SCHEMA_FLAG_PACK_OK marks what a stranger's pack may set without a
 * question: a name, a text, a colour, a timeout.  It is for a key that
 * gives an agent no more reach, on no value of it.  Every other key is
 * listed with its value and needs allow_dangerous, unless the value is what
 * the agent would have here anyway, so a new key asks until it is marked.
 *
 * @CLAWT_SCHEMA_FLAG_TEAM_REF marks a key that names a team by id.  A pack's
 * agent that says it is on a team which something here names already gets
 * what is meant for that team, whether anybody has declared it or not, so
 * that is asked about.  Mark one when adding it (since 0.106.0).
 */
typedef enum {
    CLAWT_SCHEMA_FLAG_NONE      = 0,
    CLAWT_SCHEMA_FLAG_REQUIRED  = 1 << 0,
    CLAWT_SCHEMA_FLAG_COMMENTED = 1 << 1,
    CLAWT_SCHEMA_FLAG_DANGEROUS = 1 << 2,
    CLAWT_SCHEMA_FLAG_PER_AGENT = 1 << 3,
    CLAWT_SCHEMA_FLAG_INERT     = 1 << 4,
    CLAWT_SCHEMA_FLAG_ARGV      = 1 << 5,
    CLAWT_SCHEMA_FLAG_AGENT_REF = 1 << 6,
    CLAWT_SCHEMA_FLAG_PORT      = 1 << 7,
    CLAWT_SCHEMA_FLAG_PACK_OK   = 1 << 8,
    CLAWT_SCHEMA_FLAG_TEAM_REF  = 1 << 9
} ClawtSchemaFlags;

/**
 * ClawtSchemaEntry:
 * @key: dotted path, e.g. "daemon.socket"; the last component is the YAML key
 * @type: what kind of value it holds
 * @flags: see #ClawtSchemaFlags
 * @default_value: (nullable): the default, spelled exactly as it appears in YAML
 * @enum_type: (nullable): for %CLAWT_SCHEMA_ENUM, a getter for the #GType
 * @doc: the documentation comment, as one string with embedded newlines
 * @since: (nullable): version the option appeared in
 *
 * One configuration option.
 */
typedef struct {
    const gchar      *key;
    ClawtSchemaType   type;
    ClawtSchemaFlags  flags;
    const gchar      *default_value;
    GType           (*enum_type)(void);
    const gchar      *doc;
    const gchar      *since;
} ClawtSchemaEntry;

/**
 * ClawtSchemaAgentKey:
 * @agent_key: what the option is called inside an `agents:` block
 * @fleet_key: the fleet-level key it falls back to when the agent is silent
 *
 * One option that can be set in two places.
 *
 * Two shapes reach this, and they are the same relationship seen from
 * opposite ends. A fleet-policy key carrying %CLAWT_SCHEMA_FLAG_PER_AGENT
 * may also be written inside an agent, under a shorter name --
 * `orchestration.mailbox.max_depth` is `mailbox.max_depth` there. And an
 * `agents.*` key may take its default from the `defaults:` section --
 * `model.provider` from `defaults.provider`. Neither spelling is
 * derivable from the other: `computer.type` inherits `defaults.computer`
 * and `memories.enabled` keeps its whole name.
 *
 * So it is stated, once, here. It used to be stated twice and privately
 * -- in clawt-agent-manager.c for the mailbox keys and in clawt-config.c
 * for the rest -- which is how the daemon came to have no way to report
 * the nine PER_AGENT options to a client, and so no client could offer
 * them.
 */
typedef struct {
    const gchar *agent_key;
    const gchar *fleet_key;
} ClawtSchemaAgentKey;

/**
 * clawt_config_schema_agent_keys:
 * @n_entries: (out): number of entries
 *
 * Every option settable both on an agent and on the fleet.
 *
 * Returns: (transfer none) (array length=n_entries): the relation
 */
const ClawtSchemaAgentKey *
clawt_config_schema_agent_keys(gsize *n_entries);

/**
 * clawt_config_schema_agent_key_for:
 * @fleet_key: a fleet-level key
 *
 * What @fleet_key is called inside an `agents:` block.
 *
 * Returns: (transfer none) (nullable): the agent-relative name, or %NULL
 *   if @fleet_key cannot be set per agent
 */
const gchar *
clawt_config_schema_agent_key_for(const gchar *fleet_key);

/**
 * clawt_config_schema_fleet_key_for:
 * @agent_key: an agent-relative key
 *
 * The fleet-level key @agent_key falls back to.
 *
 * Returns: (transfer none) (nullable): the fleet key, or %NULL if this
 *   option has no fleet-wide setting
 */
const gchar *
clawt_config_schema_fleet_key_for(const gchar *agent_key);

/**
 * clawt_config_schema_agent_name:
 * @entry: a schema entry
 *
 * What @entry is called inside an `agents:` block, if anything.
 *
 * Two shapes are settable on an agent and they are spelled differently:
 * an `agents.*` row is itself the option, while a fleet key flagged
 * %CLAWT_SCHEMA_FLAG_PER_AGENT has a shorter name in the relation. Every
 * caller that builds an editor, or reports what an agent has, needs the
 * same answer -- so it is given once here rather than branched on in
 * each of them, which is how the daemon and the web client came to
 * disagree about whether nine options existed.
 *
 * Sections, mappings and lists-of return %NULL: they are structure
 * rather than settings.
 *
 * Returns: (transfer none) (nullable): the agent-relative name
 */
const gchar *
clawt_config_schema_agent_name(const ClawtSchemaEntry *entry);

/**
 * ClawtSchemaAgentPath:
 * @CLAWT_SCHEMA_AGENT_PATH_UNKNOWN: no agent has this key
 * @CLAWT_SCHEMA_AGENT_PATH_SETTING: an option an agent sets
 * @CLAWT_SCHEMA_AGENT_PATH_SECTION: holds agent options further down
 * @CLAWT_SCHEMA_AGENT_PATH_FREE: a free-form mapping or a list, or a
 *   name inside one, whose contents the schema does not enumerate
 *
 * What a dotted key inside an `agents:` block names.
 */
typedef enum {
    CLAWT_SCHEMA_AGENT_PATH_UNKNOWN = 0,
    CLAWT_SCHEMA_AGENT_PATH_SETTING,
    CLAWT_SCHEMA_AGENT_PATH_SECTION,
    CLAWT_SCHEMA_AGENT_PATH_FREE
} ClawtSchemaAgentPath;

/**
 * clawt_config_schema_agent_path:
 * @path: a dotted key inside an agent block, such as `runtime.autostart`
 *
 * What @path names inside an agent block.  `model.fallbacks` is a
 * setting: agent.set takes its one-line spelling.  `computer.mounts`
 * is a section: it has no such spelling, and nothing is under it.
 *
 * Returns: what @path is
 */
ClawtSchemaAgentPath
clawt_config_schema_agent_path(const gchar *path);

/**
 * clawt_config_schema_agent_list_at:
 * @path: a dotted key inside an agent block
 *
 * The list of mappings @path is, or names something inside of, such as
 * `computer.mounts` for `computer.mounts.mode`.  A list has entries and no
 * members, so nothing can be set there by a dotted key.
 *
 * Returns: (transfer none) (nullable): the list's agent-relative key
 */
const gchar *
clawt_config_schema_agent_list_at(const gchar *path);

/**
 * clawt_config_schema_agent_path_candidates:
 * @path: a dotted key no agent has
 *
 * The agent options whose last part is @path's last part, so that
 * `autostart` names `runtime.autostart`.
 *
 * Returns: (transfer full): the agent-relative names, possibly none
 */
GStrv
clawt_config_schema_agent_path_candidates(const gchar *path);

/**
 * clawt_config_schema_get:
 * @n_entries: (out): number of entries
 *
 * Gets the configuration schema.
 *
 * Returns: (transfer none) (array length=n_entries): the schema table
 */
const ClawtSchemaEntry *
clawt_config_schema_get(gsize *n_entries);

/**
 * clawt_config_schema_lookup:
 * @key: a dotted key path
 *
 * Finds the schema entry for @key.
 *
 * Agent keys are looked up under their canonical "agents.*" path, so
 * "agents.model.provider" and a `provider:` inside any agent block resolve
 * to the same entry.
 *
 * Returns: (transfer none) (nullable): the entry, or %NULL if unknown
 */
const ClawtSchemaEntry *
clawt_config_schema_lookup(const gchar *key);

/**
 * clawt_config_schema_check_text:
 * @entry: (nullable): the option, or %NULL for one the schema has no row for
 * @label: what the message calls it, as the caller's reader spells it
 * @text: (nullable): the value as text
 * @error: (out) (optional): why it was refused
 *
 * Whether @text is a value of @entry's type.  A setting arrives as text
 * from every client, and one written as it came was saved, reported as
 * saved, and then read as something else: `abc` for a number read 0 and
 * `maybe` for a flag read false.
 *
 * A flag takes the words clawt_boolean_from_text() knows, a number is the
 * whole text, and an enum is one of its own nicknames.  %NULL and the empty
 * string mean "not set" and pass; so does anything for a type that is text.
 *
 * Returns: %TRUE when it can be written
 *
 * Since: 0.104.0
 */
gboolean
clawt_config_schema_check_text(const ClawtSchemaEntry  *entry,
                               const gchar             *label,
                               const gchar             *text,
                               GError                 **error);

/**
 * clawt_config_schema_type_name:
 * @type: a #ClawtSchemaType
 *
 * Returns: (transfer none): the name used for @type in documentation
 */
const gchar *
clawt_config_schema_type_name(ClawtSchemaType type);

/**
 * clawt_config_schema_render_example:
 *
 * Renders data/example-config.yaml: every option, with its default and its
 * documentation.
 *
 * Returns: (transfer full): the YAML text
 */
gchar *
clawt_config_schema_render_example(void);

/**
 * clawt_config_schema_render_default:
 *
 * Renders data/default-config.yaml, the starter config that
 * `clawtilla --generate-config` prints.  Options flagged
 * %CLAWT_SCHEMA_FLAG_COMMENTED are written out commented.
 *
 * Returns: (transfer full): the YAML text
 */
gchar *
clawt_config_schema_render_default(void);

/**
 * clawt_config_schema_render_org:
 *
 * Renders the option-reference tables for docs/configuration-options.org.
 *
 * Returns: (transfer full): the org-mode text
 */
gchar *
clawt_config_schema_render_org(void);

/**
 * clawt_config_schema_skill_sections:
 *
 * The top-level sections of the schema, in table order: one
 * `config/<section>.md` file of the /clawtilla skill each.
 *
 * Returns: (transfer full) (array zero-terminated=1): the section names
 */
GStrv
clawt_config_schema_skill_sections(void);

/**
 * clawt_config_schema_render_skill_index:
 *
 * Renders the /clawtilla skill's references/config-keys.md: every option
 * with its type, default, agent-relative name and first sentence.
 *
 * Returns: (transfer full): the markdown text
 */
gchar *
clawt_config_schema_render_skill_index(void);

/**
 * clawt_config_schema_render_skill_section:
 * @section: a top-level section, such as "orchestration"
 *
 * Renders the /clawtilla skill's references/config/@section.md: every
 * option in @section with its whole documentation.
 *
 * Returns: (transfer full) (nullable): the markdown text, or %NULL when
 *   no key is in @section
 */
gchar *
clawt_config_schema_render_skill_section(const gchar *section);

/**
 * clawt_config_schema_comment_for:
 * @key: a dotted key path
 *
 * The canonical documentation comment for @key, split into lines, ready to
 * hand to yaml_node_set_leading_comments().  This is what puts the schema's
 * documentation back into a config file that clawtilla has rewritten.
 *
 * Returns: (transfer full) (nullable) (element-type utf8): comment lines,
 *   or %NULL if @key is unknown or undocumented
 */
GPtrArray *
clawt_config_schema_comment_for(const gchar *key);

G_END_DECLS
