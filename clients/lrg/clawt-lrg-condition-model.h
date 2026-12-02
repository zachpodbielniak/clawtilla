/*
 * clawt-lrg-condition-model.h - Rows of a conditional routine
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The GTK and lrg "New routine" builders both call this. It includes
 * no libregnum and no GTK: tests/test-lrg-models-condition.c feeds it
 * a tree and reads the rows, the YAML and the validation path back.
 * What a row is, which fields a kind reveals, and the routine document
 * the YAML view edits are decided here once. The YAML itself is the
 * engine's (clawt_condition_to_yaml, clawt_condition_mapping_to_yaml),
 * not a writer of this file's own.
 */

#pragma once

#include "clawt-lrg-model.h"

G_BEGIN_DECLS

/**
 * ClawtLrgCondFieldKind:
 * @CLAWT_LRG_CF_STRING: one line
 * @CLAWT_LRG_CF_TEXT: several lines
 * @CLAWT_LRG_CF_MONO: a command or a snippet, drawn monospace
 * @CLAWT_LRG_CF_INT: a whole number
 * @CLAWT_LRG_CF_NUMBER: a number, whole or not
 * @CLAWT_LRG_CF_TRISTATE: absent, true or false
 * @CLAWT_LRG_CF_LINES: a list of strings, one per line
 * @CLAWT_LRG_CF_DAYS: `weekdays` or a comma-separated list of days
 * @CLAWT_LRG_CF_FILTER: `key: value` lines, a mapping
 * @CLAWT_LRG_CF_CHOICE: one of @choices
 *
 * How the builder draws one leaf field. The value that is saved is
 * still the engine's: this only says which control reveals it.
 */
typedef enum {
	CLAWT_LRG_CF_STRING = 0,
	CLAWT_LRG_CF_TEXT,
	CLAWT_LRG_CF_MONO,
	CLAWT_LRG_CF_INT,
	CLAWT_LRG_CF_NUMBER,
	CLAWT_LRG_CF_TRISTATE,
	CLAWT_LRG_CF_LINES,
	CLAWT_LRG_CF_DAYS,
	CLAWT_LRG_CF_FILTER,
	CLAWT_LRG_CF_CHOICE
} ClawtLrgCondFieldKind;

/**
 * ClawtLrgCondField:
 * @name: the leaf's key
 * @label: what the row is called
 * @kind: which control
 * @choices: (nullable): comma-separated ids for a choice
 * @hint: (nullable): one line under the control
 *
 * One field a leaf kind reveals. A static row; do not free it.
 */
typedef struct {
	const gchar		*name;
	const gchar		*label;
	ClawtLrgCondFieldKind	 kind;
	const gchar		*choices;
	const gchar		*hint;
} ClawtLrgCondField;

/**
 * ClawtLrgCondNode:
 * @shape: `all`, `any`, `not`, or a leaf kind
 * @for_n: how many checks in a row a leaf must hold; 1 is the default
 * @fields: the leaf's own keys, without `kind` or `for`
 * @children: (element-type ClawtLrgCondNode): a group's children
 * @path: where this node sits (`when`, `when.all[0]`, `when.not`)
 * @error: (nullable): the validation message that names this path
 *
 * One row of the builder. Freed with clawt_lrg_condition_node_free().
 */
typedef struct _ClawtLrgCondNode {
	gchar		*shape;
	gint		 for_n;
	JsonObject	*fields;
	GPtrArray	*children;
	gchar		*path;
	gchar		*error;
} ClawtLrgCondNode;

void clawt_lrg_condition_node_free(ClawtLrgCondNode *node);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtLrgCondNode, clawt_lrg_condition_node_free)

/**
 * ClawtLrgCondMark:
 * @routine: the routine id
 * @day: the local date, YYYY-MM-DD, in the daemon's zone
 * @label: one tick: "gate · 09:01 false" or "gate ▲ 09:04 fire"
 * @fired: this check woke the agent
 * @result: `true`, `false` or `error`
 * @at_us: the check, in microseconds
 *
 * One check drawn on the Schedule page. Freed with
 * clawt_lrg_condition_mark_free().
 */
typedef struct {
	gchar		*routine;
	gchar		*day;
	gchar		*label;
	gboolean	 fired;
	gchar		*result;
	gint64		 at_us;
} ClawtLrgCondMark;

void clawt_lrg_condition_mark_free(ClawtLrgCondMark *mark);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtLrgCondMark, clawt_lrg_condition_mark_free)

/**
 * clawt_lrg_condition_shapes:
 * @ids: (out) (transfer none): `all`, `any`, `not`, then every leaf kind
 * @labels: (out) (transfer none): the words the picker shows
 *
 * The kind picker. The same list in both builders, so one cannot offer
 * a kind the other has never heard of.
 */
void clawt_lrg_condition_shapes(const gchar *const **ids,
				const gchar *const **labels);

/**
 * clawt_lrg_condition_is_group:
 * @node: a row
 *
 * Returns: %TRUE for `all`, `any` and `not`
 */
gboolean clawt_lrg_condition_is_group(const ClawtLrgCondNode *node);

/**
 * clawt_lrg_condition_new:
 * @shape: `all`, `any`, `not`, or a leaf kind
 *
 * A command leaf starts with `command: "true"`, so a new routine can
 * be tested before it is rewritten. Any other leaf starts empty.
 *
 * Returns: (transfer full): the row
 */
ClawtLrgCondNode *clawt_lrg_condition_new(const gchar *shape);

/**
 * clawt_lrg_condition_set_shape:
 * @node: a row
 * @shape: the new shape
 *
 * Keeps the children when both shapes are groups, and keeps the first
 * child when the new shape is `not`. Moving between a group and a leaf
 * drops what the other cannot hold.
 */
void clawt_lrg_condition_set_shape(ClawtLrgCondNode *node,
				   const gchar	    *shape);

/**
 * clawt_lrg_condition_add_leaf:
 * @parent: an `all`, `any` or `not` row
 *
 * Appends a command leaf. A `not` that already has a child is left
 * alone: not holds one tree.
 *
 * Returns: (transfer none) (nullable): the new row
 */
ClawtLrgCondNode *clawt_lrg_condition_add_leaf(ClawtLrgCondNode *parent);

/**
 * clawt_lrg_condition_add_alongside:
 * @root: (inout): the root row
 *
 * Adds a command leaf beside @root. A root that is `all` or `any`
 * gains a child; any other root is wrapped in `all` first.
 */
void clawt_lrg_condition_add_alongside(ClawtLrgCondNode **root);

/**
 * clawt_lrg_condition_remove_child:
 * @parent: a group
 * @index: which child
 */
void clawt_lrg_condition_remove_child(ClawtLrgCondNode *parent,
				      guint		index);

/**
 * clawt_lrg_condition_toggle_not:
 * @slot: (inout): a row, the root or a child
 *
 * The not toggle. Wraps the row in `not`, or unwraps a `not` that
 * holds one child.
 */
void clawt_lrg_condition_toggle_not(ClawtLrgCondNode **slot);

/**
 * clawt_lrg_condition_toggle_child:
 * @parent: a group
 * @index: which child
 *
 * The not toggle for a child. See clawt_lrg_condition_toggle_not().
 */
void clawt_lrg_condition_toggle_child(ClawtLrgCondNode *parent,
				      guint		index);

/**
 * clawt_lrg_condition_fields:
 * @node: a leaf, or a group (which has none)
 * @n_fields: (out): how many
 *
 * A usage leaf reveals only the fields of its measure.
 *
 * Returns: (transfer none) (nullable): the fields
 */
const ClawtLrgCondField *clawt_lrg_condition_fields(const ClawtLrgCondNode *node,
						    guint		   *n_fields);

/**
 * clawt_lrg_condition_field_text:
 * @node: a leaf
 * @field: one of its fields
 *
 * Returns: (transfer full): the text the control shows; empty when unset
 */
gchar *clawt_lrg_condition_field_text(const ClawtLrgCondNode  *node,
				      const ClawtLrgCondField *field);

/**
 * clawt_lrg_condition_field_set:
 * @node: a leaf
 * @field: one of its fields
 * @text: what was typed; empty clears it
 * @error: (out) (optional): why @text was refused
 *
 * Returns: %FALSE when @text is not a value of @field
 */
gboolean clawt_lrg_condition_field_set(ClawtLrgCondNode	       *node,
				       const ClawtLrgCondField *field,
				       const gchar	       *text,
				       GError		      **error);

/**
 * clawt_lrg_condition_from_json:
 * @node: (nullable): a condition tree, as JSON
 *
 * A missing or unreadable tree becomes one command leaf, so the
 * builder always has a row.
 *
 * Returns: (transfer full): the rows
 */
ClawtLrgCondNode *clawt_lrg_condition_from_json(JsonNode *node);

/**
 * clawt_lrg_condition_to_json:
 * @node: the rows
 *
 * The tree a `routine.add` payload's `when` carries, and the tree
 * clawt_condition_parse_json() reads back.
 *
 * Returns: (transfer full): a JSON object
 */
JsonNode *clawt_lrg_condition_to_json(const ClawtLrgCondNode *node);

/**
 * clawt_lrg_condition_assign_paths:
 * @node: the root, whose path becomes `when`
 *
 * Rewrites every row's path to the one validation errors name.
 */
void clawt_lrg_condition_assign_paths(ClawtLrgCondNode *node);

/**
 * clawt_lrg_condition_apply_error:
 * @node: the root
 * @message: (nullable): an engine error, which starts with the path
 *
 * Clears every row's error, then sets it on the row the message names.
 */
void clawt_lrg_condition_apply_error(ClawtLrgCondNode *node,
				     const gchar	*message);

/**
 * clawt_lrg_condition_error_text:
 * @node: the root
 *
 * Returns: (transfer full) (nullable): the first row error, or %NULL
 */
gchar *clawt_lrg_condition_error_text(const ClawtLrgCondNode *node);

/**
 * ClawtLrgCondForm:
 * @creating: a new routine
 * @id: its name
 * @description: one line
 * @instructions: the prompt
 * @agent: who runs it
 * @directory: where, or empty
 * @model: a model override, or empty
 * @schedule: the check clock when @every is empty
 * @at: the time of day
 * @weekday: the day, for weekly
 * @cron: the expression, for custom
 * @every: a duration, or empty to use the schedule
 * @fire: `on_change` or `while_true`
 * @cooldown: a duration, or empty
 * @expires: `YYYY-MM-DD`, or empty
 * @jitter: seconds, as typed
 * @worktree: run in a worktree
 * @enabled: checked on the clock
 * @catch_up: kept so an edit does not drop it; a conditional does not use it
 * @read_only: read-only tools
 * @proactive: look unasked
 * @locked: the agent may not change it
 * @once: fire once
 * @max_failures: turn off after this many failed starts
 * @max_runs: wakes on one local day, or -1 to leave it unset
 * @error_limit: ERROR checks before an incident, or -1 to leave it unset
 * @when: the tree
 *
 * What the conditional builder holds when Save is pressed.
 */
typedef struct {
	gboolean		 creating;
	const gchar		*id;
	const gchar		*description;
	const gchar		*instructions;
	const gchar		*agent;
	const gchar		*directory;
	const gchar		*model;
	const gchar		*schedule;
	const gchar		*at;
	const gchar		*weekday;
	const gchar		*cron;
	const gchar		*every;
	const gchar		*fire;
	const gchar		*cooldown;
	const gchar		*expires;
	const gchar		*jitter;
	gboolean		 worktree;
	gboolean		 enabled;
	gboolean		 catch_up;
	gboolean		 read_only;
	gboolean		 proactive;
	gboolean		 locked;
	gboolean		 once;
	gint64			 max_failures;
	gint64			 max_runs;
	gint64			 error_limit;
	ClawtLrgCondNode	*when;
} ClawtLrgCondForm;

/**
 * clawt_lrg_condition_payload:
 * @form: the builder's values
 * @error: (out) (optional): why it was refused
 *
 * The `routine.add` / `routine.update` payload. The `when` member is
 * the engine's tree: the rows are serialized, parsed and validated
 * with clawt_condition_parse_json(), and the object that is sent is
 * clawt_condition_to_json() of that. A refusal names the row.
 *
 * Returns: (transfer full) (nullable): the payload
 */
JsonNode *clawt_lrg_condition_payload(const ClawtLrgCondForm *form,
				      GError		    **error);

/**
 * clawt_lrg_condition_document_to_yaml:
 * @document: a routine object, including `when`
 * @error: (out) (optional): why it could not be written
 *
 * The YAML view. Written by clawt_condition_mapping_to_yaml().
 *
 * Returns: (transfer full) (nullable): the document
 */
gchar *clawt_lrg_condition_document_to_yaml(JsonObject  *document,
					    GError     **error);

/**
 * clawt_lrg_condition_document_from_yaml:
 * @yaml: a routine document, or a bare condition tree
 * @error: (out) (optional): why it could not be read
 *
 * A bare tree comes back wrapped as `{"when": ...}`. Read by
 * clawt_condition_mapping_from_yaml().
 *
 * Returns: (transfer full) (nullable): a JSON object
 */
JsonNode *clawt_lrg_condition_document_from_yaml(const gchar  *yaml,
						 GError	     **error);

/**
 * clawt_lrg_condition_document_from_form:
 * @form: the builder's values, already accepted by the payload
 *
 * The object the YAML view shows. `when` is the same tree the payload
 * sends. @form is not re-validated; call clawt_lrg_condition_payload()
 * first when a refusal should stop the switch.
 *
 * Returns: (transfer full): a JSON object node
 */
JsonNode *clawt_lrg_condition_document_from_form(const ClawtLrgCondForm *form);

/**
 * clawt_lrg_condition_list_line:
 * @history: (nullable): a `routine.history` reply
 *
 * The routine list's extra line: the last check, its result and the
 * first leaf's value, and the last fire.
 *
 * Returns: (transfer full): "check never, fire never" when there is none
 */
gchar *clawt_lrg_condition_list_line(JsonNode *history);

/**
 * clawt_lrg_condition_history_lines:
 * @history: (nullable): a `routine.history` reply
 *
 * One line per check, oldest first: when, result, fire, and why a
 * true check did not wake anyone. The builder's Checks view.
 *
 * Returns: (transfer full): the text, or a line saying there were none
 */
gchar *clawt_lrg_condition_history_lines(JsonNode *history);

/**
 * clawt_lrg_condition_test_lines:
 * @reply: a `routine.test` reply
 *
 * One leaf per block: kind, result and value. A file leaf that carried
 * content prints the content count, then the first matching lines.
 * Nothing here wakes an agent; the verb does not, and this only reads
 * its reply.
 *
 * Returns: (transfer full): the text, or a line saying there were none
 */
gchar *clawt_lrg_condition_test_lines(JsonNode *reply);

/**
 * clawt_lrg_condition_marks:
 * @history: (nullable): a `routine.history` reply
 * @zone: (nullable): the daemon's zone; local when %NULL
 * @routine: the routine id drawn on each tick
 *
 * Check ticks and fire markers for the Schedule page.
 *
 * Returns: (transfer full) (element-type ClawtLrgCondMark): the marks
 */
GPtrArray *clawt_lrg_condition_marks(JsonNode	 *history,
				     const gchar *zone,
				     const gchar *routine);

/**
 * clawt_lrg_condition_marks_line:
 * @marks: (nullable) (element-type ClawtLrgCondMark): every routine's marks
 * @day: a local date, YYYY-MM-DD
 *
 * Returns: (transfer full) (nullable): the ticks that fall on @day
 */
gchar *clawt_lrg_condition_marks_line(GPtrArray	 *marks,
				      const gchar *day);

/**
 * clawt_lrg_condition_is_conditional:
 * @routine: (nullable): one object from `routine.list`
 *
 * Returns: %TRUE when `kind` is `conditional`
 */
gboolean clawt_lrg_condition_is_conditional(JsonObject *routine);

G_END_DECLS
