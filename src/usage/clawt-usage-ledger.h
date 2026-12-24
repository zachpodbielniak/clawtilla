/*
 * clawt-usage-ledger.h - What the fleet spent, by model, by origin, by day
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-types.h"

G_BEGIN_DECLS

/* ── Who started a turn ──────────────────────────────────────────── */

/**
 * ClawtUsageOriginKind:
 * @CLAWT_USAGE_ORIGIN_UNKNOWN: nothing was recorded for the turn: it
 *   predates the ledger, or no turn state described it
 * @CLAWT_USAGE_ORIGIN_OPERATOR: the person running the fleet
 * @CLAWT_USAGE_ORIGIN_AGENT: another agent in the fleet
 * @CLAWT_USAGE_ORIGIN_ROUTINE: a routine's run, or work it handed on
 * @CLAWT_USAGE_ORIGIN_TRIGGER: a trigger's run, or work it handed on
 * @CLAWT_USAGE_ORIGIN_TASK: a task whose starter is not one of the above
 * @CLAWT_USAGE_ORIGIN_CHANNEL: a message on one of the agent's own
 *   channels (Matrix, email...), which clawtilla never routed
 * @CLAWT_USAGE_ORIGIN_OTHER: a sender clawtilla knows by name only, such
 *   as a Grok bot
 * @CLAWT_USAGE_ORIGIN_REHEARSAL: a rehearsal's copy (VENTURE #148), by
 *   the rehearsal's id, whoever delivered the turn; never a real task
 *
 * What a turn's cost is charged to when the ledger is read by origin.
 *
 * A routine or a trigger wins over the agent that delivered the turn:
 * a routine that delegates to three agents is one piece of work, and
 * "which routine costs me most" is the question this exists to answer.
 */
typedef enum {
	CLAWT_USAGE_ORIGIN_UNKNOWN,
	CLAWT_USAGE_ORIGIN_OPERATOR,
	CLAWT_USAGE_ORIGIN_AGENT,
	CLAWT_USAGE_ORIGIN_ROUTINE,
	CLAWT_USAGE_ORIGIN_TRIGGER,
	CLAWT_USAGE_ORIGIN_TASK,
	CLAWT_USAGE_ORIGIN_CHANNEL,
	CLAWT_USAGE_ORIGIN_OTHER,
	CLAWT_USAGE_ORIGIN_REHEARSAL
} ClawtUsageOriginKind;

/**
 * clawt_usage_origin_kind_nick:
 * @kind: a #ClawtUsageOriginKind
 *
 * Returns: (transfer none): "untagged", "operator", "agent", "routine",
 *   "trigger", "task", "channel", "other" or "rehearsal"
 */
const gchar *clawt_usage_origin_kind_nick(ClawtUsageOriginKind kind);

/**
 * clawt_usage_origin_kind_from_nick:
 * @nick: (nullable): a nick from clawt_usage_origin_kind_nick()
 *
 * Returns: the kind, %CLAWT_USAGE_ORIGIN_UNKNOWN for anything else
 */
ClawtUsageOriginKind clawt_usage_origin_kind_from_nick(const gchar *nick);

/**
 * clawt_usage_origin_classify:
 * @sender: (nullable): who the delivery that set the turn up came from,
 *   %NULL when no turn state described the turn
 * @sender_is_agent: whether @sender is an agent in the fleet
 * @task_id: (nullable): the task the turn was about
 * @routine_id: (nullable): the routine whose run started @task_id's tree
 * @trigger_id: (nullable): the trigger whose run started @task_id's tree
 * @channel: (nullable): the libreclaw channel the turn arrived on
 * @out_id: (out) (transfer none) (optional): which operator, agent,
 *   routine, trigger, task, channel or sender; %NULL for the operator
 *   and for an unknown origin.  Points into the arguments.
 *
 * The one rule for what a turn is charged to, so the daemon that writes
 * the ledger and the test that pins it read the same thing.
 *
 * Returns: the #ClawtUsageOriginKind
 */
ClawtUsageOriginKind clawt_usage_origin_classify(const gchar  *sender,
						 gboolean      sender_is_agent,
						 const gchar  *task_id,
						 const gchar  *routine_id,
						 const gchar  *trigger_id,
						 const gchar  *channel,
						 const gchar **out_id);

/**
 * clawt_usage_origin_label:
 * @kind: a #ClawtUsageOriginKind
 * @id: (nullable): the id clawt_usage_origin_classify() gave
 *
 * The key a ledger grouped by origin uses: "operator", "untagged", or
 * the kind and the id, as "routine:daily-brief" or "agent:chief".
 *
 * Returns: (transfer full): the label
 */
gchar *clawt_usage_origin_label(ClawtUsageOriginKind kind, const gchar *id);

#define CLAWT_TYPE_USAGE_ORIGIN (clawt_usage_origin_get_type())

/**
 * ClawtUsageOrigin:
 * @kind: what started the turn
 * @id: (nullable): which one, as clawt_usage_origin_classify() names it
 * @sender: (nullable): the delivery's sender as the mailbox had it
 * @task_id: (nullable): the task the turn was about
 * @provider: (nullable): the agent's `model.provider` when it ran
 * @model: (nullable): the model the delivery asked for, if any
 * @tags: (nullable) (array zero-terminated=1): the task's tags when the
 *   turn ran, from clawt_usage_tag_set_new(); %NULL for none.  Kept with
 *   the turn so the task can be pruned and its spend stays tagged.
 * @turn: (nullable): the turn id (clawt_agent_get_turn_id_in()), the key
 *   provenance stores.  %NULL on a row written before it was kept.
 *
 * Everything clawtilla knows about one turn that libreclaw's
 * `token_usage` row does not say.
 */
typedef struct {
	ClawtUsageOriginKind kind;
	gchar               *id;
	gchar               *sender;
	gchar               *task_id;
	gchar               *provider;
	gchar               *model;
	gchar              **tags;
	gchar               *turn;
} ClawtUsageOrigin;

GType clawt_usage_origin_get_type(void);

/**
 * clawt_usage_origin_new:
 * @kind: what started the turn
 * @id: (nullable): which one
 *
 * Returns: (transfer full): a new #ClawtUsageOrigin with the other
 *   fields unset
 */
ClawtUsageOrigin *clawt_usage_origin_new(ClawtUsageOriginKind kind,
					 const gchar         *id);

/**
 * clawt_usage_origin_copy:
 * @self: a #ClawtUsageOrigin
 *
 * Returns: (transfer full): a deep copy
 */
ClawtUsageOrigin *clawt_usage_origin_copy(const ClawtUsageOrigin *self);

/**
 * clawt_usage_origin_free:
 * @self: (transfer full) (nullable): a #ClawtUsageOrigin
 */
void clawt_usage_origin_free(ClawtUsageOrigin *self);

/**
 * CLAWT_USAGE_UNTAGGED:
 *
 * The region of a ledger grouped by tag that holds the turns with no
 * tag: no task tag and no `cost.tag_rules` match.
 *
 * Since: 0.84.0
 */
#define CLAWT_USAGE_UNTAGGED "untagged"

/**
 * clawt_usage_tag_set_new:
 * @tags: (nullable) (array zero-terminated=1): tag names
 *
 * The one spelling of a set of tags, so a task, a turn and a region all
 * compare equal: blanks trimmed, empty names dropped, sorted, no
 * repeats.
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the
 *   set, or %NULL when it is empty
 * Since: 0.84.0
 */
gchar **clawt_usage_tag_set_new(const gchar *const *tags);

/**
 * clawt_usage_tag_set_parse:
 * @text: (nullable): names separated by commas, as "fix,verification"
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the
 *   set, as clawt_usage_tag_set_new() spells it
 * Since: 0.84.0
 */
gchar **clawt_usage_tag_set_parse(const gchar *text);

/**
 * clawt_usage_tag_set_label:
 * @tags: (nullable) (array zero-terminated=1): a set from
 *   clawt_usage_tag_set_new()
 *
 * Returns: (transfer full): the region's key, "fix+verification", or
 *   %CLAWT_USAGE_UNTAGGED for an empty set
 * Since: 0.84.0
 */
gchar *clawt_usage_tag_set_label(const gchar *const *tags);

/* ── Whether a turn has a price ──────────────────────────────────── */

/**
 * clawt_usage_turn_is_priced:
 * @cost_micros: the recorded cost of one turn
 * @input_tokens: its input tokens
 * @output_tokens: its output tokens
 *
 * Whether a turn's recorded cost is a figure or a placeholder.
 *
 * Negative is unknown -- `-1` is the sentinel all the way through
 * ai-glib and libreclaw.  So is zero against tokens: libreclaw records a
 * turn with no reported cost and no price table as 0, which is the same
 * number a free turn would carry and must not be read as one.  An
 * unpriced turn is counted, and kept out of every sum.
 *
 * Returns: %TRUE when @cost_micros is a price
 */
gboolean clawt_usage_turn_is_priced(gint64 cost_micros, gint64 input_tokens,
				    gint64 output_tokens);

/* ── Where the tags are kept ─────────────────────────────────────── */

/**
 * clawt_usage_ledger_path:
 * @state_dir: an agent's state directory
 *
 * The file clawtilla keeps each turn's origin in: in the agent's store,
 * named for the directory libreclaw's database is in
 * (clawt_agent_store_ledger_path()).  Named for it on purpose: `/reset`
 * moves that directory aside and the next database numbers its rows from
 * 1 again, so tags keyed on the old row ids must go with the rows they
 * describe.
 *
 * Returns: (transfer full): `<X>/stores/<id>/ledger/sessions.db` for
 *   `<X>/agents/<id>`
 */
gchar *clawt_usage_ledger_path(const gchar *state_dir);

/**
 * clawt_usage_ledger_path_beside:
 * @db_path: an agent's libreclaw database, from clawt_usage_database_path()
 *
 * Returns: (transfer full): the ledger that goes with that database
 */
gchar *clawt_usage_ledger_path_beside(const gchar *db_path);

/**
 * clawt_usage_ledger_record:
 * @ledger_path: the agent's ledger file
 * @usage_id: the `token_usage` row id the tag describes
 * @recorded_at: that row's unix seconds
 * @room: (nullable): the room the turn ran in
 * @origin: what started it
 * @error: (out) (optional): return location for a #GError
 *
 * Writes one tag, creating the file and migrating its table as needed.
 * Writing a tag for a row that already has one replaces it.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_usage_ledger_record(const gchar            *ledger_path,
				   gint64                  usage_id,
				   gint64                  recorded_at,
				   const gchar            *room,
				   const ClawtUsageOrigin *origin,
				   GError                **error);

/**
 * clawt_usage_ledger_record_queued:
 * @ledger_path: the agent's ledger file
 * @usage_id: the `token_usage` row id the tag describes
 * @recorded_at: that row's unix seconds
 * @room: (nullable): the room the turn ran in
 * @origin: what started it; copied
 *
 * Queues one tag for the ledger's writer thread and returns at once
 * (VENTURE #212).  The tag is charged from the daemon's main loop on
 * every link message, and a sqlite commit there -- an open, a schema
 * check and an fdatasync per row -- held the whole fleet for as long as
 * the disk took (once more than sixty seconds).  One thread writes
 * every tag, in the order they were queued, over a connection it keeps
 * per file; a failed write is logged and dropped, as before.
 */
void clawt_usage_ledger_record_queued(const gchar            *ledger_path,
                                      gint64                  usage_id,
                                      gint64                  recorded_at,
                                      const gchar            *room,
                                      const ClawtUsageOrigin *origin);

/**
 * clawt_usage_ledger_flush:
 *
 * Waits until every tag queued so far is written.  The readers of the
 * ledger call it first, so a report never misses a tag still queued.
 */
void clawt_usage_ledger_flush(void);

/**
 * clawt_usage_ledger_set_flush_limit:
 * @seconds: the longest one flush waits; 0 for no bound (the default)
 *
 * For a process on its way out (VENTURE #728), as
 * clawt_store_writer_set_flush_limit() is for the store writer: with a
 * limit set, clawt_usage_ledger_flush() waits at most @seconds and then
 * returns with the tag still being written, and once one has given up a
 * later flush returns at once unless the writer has finished a tag
 * since.  What was still queued is lost, as in a crash: those turns stay
 * untagged.
 *
 * Only clawt_daemon_run() sets it, around its stop; an embedded host's
 * stop waits in full.  Setting it (to any value) forgets an earlier
 * give-up.
 */
void clawt_usage_ledger_set_flush_limit(guint seconds);

/**
 * clawt_usage_ledger_set_write_delay:
 * @milliseconds: a pause before each queued write; 0 for none
 *
 * For tests only: makes the writer thread slow, as a loaded disk is.
 */
void clawt_usage_ledger_set_write_delay(guint milliseconds);

/* ── Grouping ────────────────────────────────────────────────────── */

/**
 * clawt_usage_group_count:
 *
 * The ways the Spending page and `clawtilla cost --by` group the
 * ledger: agent, model, origin, day and tag.  One table, walked with _nth by
 * every client.
 *
 * Returns: how many there are
 */
guint clawt_usage_group_count(void);

/**
 * clawt_usage_group_nth:
 * @n: an index below clawt_usage_group_count()
 *
 * Returns: (transfer none): the nick: "agent", "model", "origin", "day",
 *   "tag"
 */
const gchar *clawt_usage_group_nth(guint n);

/**
 * clawt_usage_group_label:
 * @n: an index below clawt_usage_group_count()
 *
 * Returns: (transfer none): what a selector calls it: "Agent", "Model"...
 */
const gchar *clawt_usage_group_label(guint n);

/**
 * clawt_usage_group_index:
 * @nick: (nullable): a nick from clawt_usage_group_nth()
 *
 * Returns: its index, or -1 when it is not one
 */
gint clawt_usage_group_index(const gchar *nick);

#define CLAWT_TYPE_USAGE_LEDGER (clawt_usage_ledger_get_type())

G_DECLARE_FINAL_TYPE(ClawtUsageLedger, clawt_usage_ledger, CLAWT, USAGE_LEDGER,
		     GObject)

/**
 * clawt_usage_ledger_new:
 * @by: a nick from clawt_usage_group_nth(), or "agent,tag", "day,tag" or
 *   "day,agent" (clawt_usage_ledger_by_is_known()); anything else is "agent"
 *
 * An accumulator of turns into groups, and the `usage.ledger` reply it
 * makes.
 *
 * Returns: (transfer full): a new #ClawtUsageLedger
 */
ClawtUsageLedger *clawt_usage_ledger_new(const gchar *by);

/**
 * clawt_usage_ledger_get_by:
 * @self: a #ClawtUsageLedger
 *
 * Returns: (transfer none): the grouping it was made with
 */
const gchar *clawt_usage_ledger_get_by(ClawtUsageLedger *self);

/**
 * clawt_usage_ledger_add_tag_rule:
 * @self: a #ClawtUsageLedger
 * @origin: a glob on clawt_usage_origin_label(), as "routine:*"
 * @tags: (array zero-terminated=1): the tags a matching turn gets
 *
 * One `cost.tag_rules` entry, for a ledger grouped by tag.  A turn whose
 * task had no tags takes the tags of the first rule its origin matches,
 * in the order they were added; a turn no rule matches is untagged.
 *
 * Since: 0.84.0
 */
void clawt_usage_ledger_add_tag_rule(ClawtUsageLedger   *self,
				     const gchar        *origin,
				     const gchar *const *tags);

/**
 * clawt_usage_ledger_add_turn:
 * @self: a #ClawtUsageLedger
 * @agent_id: whose turn
 * @recorded_at: when, unix seconds
 * @model: (nullable): the model it ran on
 * @origin_label: (nullable): its clawt_usage_origin_label(), %NULL for
 *   one with no tag
 * @tags: (nullable) (array zero-terminated=1): its task's tags, from
 *   clawt_usage_tag_set_new()
 * @input_tokens: input tokens
 * @output_tokens: output tokens
 * @cost_micros: the recorded cost; see clawt_usage_turn_is_priced()
 *
 * Counts one turn into its group.
 */
void clawt_usage_ledger_add_turn(ClawtUsageLedger *self,
				 const gchar      *agent_id,
				 gint64            recorded_at,
				 const gchar      *model,
				 const gchar      *origin_label,
				 const gchar *const *tags,
				 gint64            input_tokens,
				 gint64            output_tokens,
				 gint64            cost_micros);

/**
 * clawt_usage_ledger_add_agent:
 * @self: a #ClawtUsageLedger
 * @agent_id: the agent
 * @state_dir: its state directory
 * @since: unix seconds to count from, 0 for everything
 * @error: (out) (optional): return location for a #GError
 *
 * Reads an agent's `token_usage` rows directly, read-only, and its tags
 * from the ledger file, and counts each row.  It reads each database
 * from clawt_usage_database_paths() with the ledger beside it, so the
 * turns from before an agent reset are counted.  The read does not create
 * tables.  A missing database, a database with no `token_usage` table,
 * or a missing ledger is no history, and none of them is created.
 *
 * Returns: %TRUE if both could be read (or were not there)
 */
gboolean clawt_usage_ledger_add_agent(ClawtUsageLedger *self,
				      const gchar      *agent_id,
				      const gchar      *state_dir,
				      gint64            since,
				      GError          **error);

/**
 * clawt_usage_ledger_to_json:
 * @self: a #ClawtUsageLedger
 *
 * The reply body: `by`, `groups` (each with `key`, `turns`,
 * `unpriced_turns`, `input_tokens`, `output_tokens`, `cost_micros`) and
 * a `total` of the same shape without `key`.  Days run oldest first;
 * everything else most expensive first.
 *
 * Grouped by tag, `groups` are the regions -- each exact set of tags a
 * turn had, keyed as clawt_usage_tag_set_label() spells it, with
 * %CLAWT_USAGE_UNTAGGED always present and always last -- and they add
 * up to the total.  `tags` adds one row per tag; a turn counts in every
 * tag it has, so those rows overlap and do not.
 *
 * Grouped by "day,tag" or "day,agent" (since 0.86.0), `groups` are the
 * second dimension's totals over the whole window, most expensive first
 * (by tag, a turn counts in each of its tags, %CLAWT_USAGE_UNTAGGED
 * included when it has turns), and `days` holds one entry per local date
 * that has turns, oldest first: `key` ("YYYY-MM-DD"), `total` (the day's
 * turns, each once) and `groups` (that day's rows, most expensive first).
 *
 * Returns: (transfer full): a JSON object node
 */
JsonNode *clawt_usage_ledger_to_json(ClawtUsageLedger *self);

/* ── Reading the reply, as every client does ─────────────────────── */

/**
 * clawt_usage_ledger_by_is_known:
 * @by: (nullable): a `usage.ledger` `by`
 *
 * Whether this build groups by @by: a nick from clawt_usage_group_nth(),
 * or one of the two-dimensional groupings "agent,tag", "day,tag" and
 * "day,agent".  The daemon refuses anything else rather than answering
 * it under the wrong heading, and the CLI checks with the same call.
 *
 * Returns: %TRUE for a grouping `usage.ledger` answers
 *
 * Since: 0.86.0
 */
gboolean clawt_usage_ledger_by_is_known(const gchar *by);

/**
 * clawt_usage_ledger_by_reads_tags:
 * @by: (nullable): a `usage.ledger` `by`
 *
 * Whether a ledger grouped by @by needs each turn's tags -- "tag",
 * "agent,tag" and "day,tag" -- and so the tasks, the provenance file,
 * `cost.tag_rules` and the phrase rules that find them.
 *
 * Returns: %TRUE when @by groups by tag
 *
 * Since: 0.86.0
 */
gboolean clawt_usage_ledger_by_reads_tags(const gchar *by);

/**
 * clawt_usage_ledger_payload:
 * @since: unix seconds, 0 for everything
 * @by: a nick from clawt_usage_group_nth(), or a grouping
 *   clawt_usage_ledger_by_is_known() accepts
 * @agent: (nullable): one agent only
 *
 * Returns: (transfer full): a `usage.ledger` request payload
 */
JsonNode *clawt_usage_ledger_payload(gint64 since, const gchar *by,
				     const gchar *agent);

/**
 * clawt_usage_ledger_cost_label:
 * @group: one element of `groups`, or the `total`
 *
 * Returns: (transfer full): the cost as clawt_usage_format_cost() spells
 *   it, or "unpriced" when every turn in it has no price -- "$0.00"
 *   there would say free, which nobody knows
 */
gchar *clawt_usage_ledger_cost_label(JsonObject *group);

/**
 * clawt_usage_ledger_row_subtitle:
 * @group: one element of `groups`
 *
 * Returns: (transfer full): "12 turns · 3 unpriced · 4,210 tokens out",
 *   leaving out the unpriced part when there are none
 */
gchar *clawt_usage_ledger_row_subtitle(JsonObject *group);

/**
 * clawt_usage_ledger_unpriced_line:
 * @reply: a `usage.ledger` reply object
 *
 * Returns: (transfer full) (nullable): "3 turns have no recorded price
 *   and are not in the total", or %NULL when every turn has one
 */
gchar *clawt_usage_ledger_unpriced_line(JsonObject *reply);

/**
 * clawt_usage_ledger_media_line:
 * @reply: a `usage.ledger` reply
 *
 * What the period's paid media calls (Meshy, PixelLab) cost, said
 * beside the turns' total because they are not turns: the dollars, and
 * any Meshy credits with no dollar price set
 * (`orchestration.meshy_credit_micros`).
 *
 * Returns: (transfer full) (nullable): the line, or %NULL when there
 *   were none
 *
 * Since: 0.75.0
 */
gchar *clawt_usage_ledger_media_line(JsonObject *reply);

/**
 * clawt_usage_ledger_notes:
 * @reply: a `usage.ledger` reply
 *
 * Everything a Spending page says under its table, one line each:
 * clawt_usage_ledger_unpriced_line() and clawt_usage_ledger_media_line().
 * The one call every client makes, so a line added later reaches all
 * of them.
 *
 * Returns: (transfer full) (nullable): the lines, or %NULL for none
 *
 * Since: 0.75.0
 */
gchar *clawt_usage_ledger_notes(JsonObject *reply);

/**
 * clawt_usage_csv_cell:
 * @value: (nullable): one cell's text
 *
 * One CSV cell, safe to open in a spreadsheet.
 *
 * A cell beginning with `=`, `+`, `-`, `@`, a tab or a carriage return
 * is a formula to a spreadsheet, and a model name, a routine id or a
 * room is text somebody else chose -- so it gets a leading `'`.  Then a
 * cell holding a comma, a quote, a newline or an edge space is quoted,
 * with its quotes doubled.
 *
 * Returns: (transfer full): the cell
 */
gchar *clawt_usage_csv_cell(const gchar *value);

/**
 * clawt_usage_ledger_csv:
 * @reply: a `usage.ledger` reply object
 *
 * The groups as CSV: a header naming the grouping, then one line per
 * group with `turns`, `unpriced_turns`, `input_tokens`, `output_tokens`
 * and `cost_usd`.  No total line, so a spreadsheet's own sum is not
 * doubled.  A group with no priced turn has an empty cost: unknown, not
 * zero.  Lines end in CRLF, as RFC 4180 has it.  Grouped by "agent,tag"
 * the lines are `bot,tag,...`; by "day,tag" or "day,agent" (since
 * 0.86.0) they are `day,tag,...` or `day,agent,...`, one per day per row
 * of it -- by tag those overlap, as the tag rows do.
 *
 * Returns: (transfer full): the document
 */
gchar *clawt_usage_ledger_csv(JsonObject *reply);

/**
 * clawt_usage_ledger_table:
 * @reply: a `usage.ledger` reply object
 *
 * The reply as the table `clawtilla cost` prints: a heading, a line per
 * group, the total, and what the total leaves out.  Grouped by tag, it
 * is three blocks -- the tags, which overlap and say so; the regions;
 * and untagged -- and the last two add up to the total.  Grouped by
 * "day,tag" or "day,agent" (since 0.86.0), each day's row and its
 * series indented under it.
 *
 * Returns: (transfer full): the text
 * Since: 0.84.0
 */
gchar *clawt_usage_ledger_table(JsonObject *reply);

/**
 * clawt_usage_ledger_csv_name:
 * @reply: a `usage.ledger` reply object
 * @now: unix seconds
 *
 * Returns: (transfer full): a file name to suggest, as
 *   "clawtilla-spending-by-model-2026-11-14.csv"
 */
gchar *clawt_usage_ledger_csv_name(JsonObject *reply, gint64 now);

/**
 * ClawtUsageWork:
 * @title: (nullable): the task title
 * @prompt: (nullable): the task prompt
 * @assignee: (nullable): the task's assignee
 * @agent_id: (nullable): the agent whose turn it was
 * @origin_label: (nullable): clawt_usage_origin_label()
 * @room: (nullable): the room the turn ran in
 * @task_origin: (nullable): the task's origin, "routine" among them
 * @has_task: %TRUE when a task was joined
 * @parent_title: (nullable): the parent task's title
 * @parent_prompt: (nullable): the parent task's prompt
 * @parent_assignee: (nullable): the parent task's assignee
 * @parent_task_origin: (nullable): the parent task's origin
 *
 * The text and the origin a work-kind rule reads.  Plain fields, borrowed
 * for the call.
 *
 * Since: 0.84.0
 */
typedef struct {
	const gchar *title;
	const gchar *prompt;
	const gchar *assignee;
	const gchar *agent_id;
	const gchar *origin_label;
	const gchar *room;
	const gchar *task_origin;
	gboolean     has_task;
	const gchar *parent_title;
	const gchar *parent_prompt;
	const gchar *parent_assignee;
	const gchar *parent_task_origin;
} ClawtUsageWork;

/**
 * clawt_usage_work_tags:
 * @work: the turn's task text and origin
 *
 * Tags for a turn that stored none and matched no `cost.tag_rules` entry.
 * A turn may match more than one.  The set is the union, spelled as
 * clawt_usage_tag_set_new() spells it.
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the tags,
 *   or %NULL when nothing matched
 * Since: 0.84.0
 */
gchar **clawt_usage_work_tags(const ClawtUsageWork *work);

/**
 * clawt_usage_provenance_task:
 * @provenance_path: `<state_dir>/provenance.db`
 * @turn_id: a turn id
 * @ambiguous: (out) (optional): set when the steps name two tasks
 * @error: (out) (optional): return location for a #GError
 *
 * The task every step of @turn_id names, read without writing the file.
 * A missing file, a turn with no steps, and a turn whose steps name two
 * tasks are %NULL and not an error.  @ambiguous is set when the steps
 * name more than one task, so the caller does not treat that turn as
 * having no task.
 *
 * Returns: (transfer full) (nullable): the task id
 * Since: 0.84.0
 */
gchar *clawt_usage_provenance_task(const gchar  *provenance_path,
				   const gchar  *turn_id,
				   gboolean     *ambiguous,
				   GError      **error);

/**
 * clawt_usage_provenance_paths:
 * @provenance_path: `<state_dir>/provenance.db`
 * @task_id: a task id
 * @error: (out) (optional): return location for a #GError
 *
 * The file paths steps of @task_id recorded, in the order they first
 * appear.  A missing file is an empty list.
 *
 * Returns: (transfer full) (array zero-terminated=1): the paths
 * Since: 0.84.0
 */
gchar **clawt_usage_provenance_paths(const gchar  *provenance_path,
				     const gchar  *task_id,
				     GError      **error);

/**
 * clawt_usage_turn_cost:
 * @ledger_path: one agent's ledger, clawt_usage_ledger_path()
 * @db_path: that agent's libreclaw database
 * @turn_id: a turn id
 * @cost_micros: (out): the priced cost of the rows that name @turn_id
 * @found: (out): %TRUE when a priced row names @turn_id
 * @unpriced: (out) (optional): %TRUE when a row names @turn_id and none
 *   of those rows is priced (since 0.85.0)
 * @error: (out) (optional): return location for a #GError
 *
 * A file that is not there is no row: @found is %FALSE and this returns
 * %TRUE.  An unpriced row does not set @found and adds nothing.  @found
 * is a priced row only since 0.85.0; 0.84.0 set it for an unpriced row
 * too and the cost stayed zero.
 *
 * Returns: %FALSE when a file is there and cannot be read
 * Since: 0.84.0
 */
gboolean clawt_usage_turn_cost(const gchar  *ledger_path,
			       const gchar  *db_path,
			       const gchar  *turn_id,
			       gint64       *cost_micros,
			       gboolean     *found,
			       gboolean     *unpriced,
			       GError      **error);

/**
 * clawt_usage_why_cost_line:
 * @cost_micros: the priced sum from clawt_usage_turn_cost()
 * @found: the @found flag from that call
 * @unpriced: the @unpriced flag from that call
 *
 * The sentence a Why answer prints for one turn.
 *
 * Returns: (transfer full) (nullable): "This turn cost $1.00.",
 *   "This turn has no price.", or %NULL when the turn has no usage row
 * Since: 0.85.0
 */
gchar *clawt_usage_why_cost_line(gint64   cost_micros,
				 gboolean found,
				 gboolean unpriced);

/**
 * clawt_usage_task_totals:
 * @ledger_path: one agent's ledger, clawt_usage_ledger_path()
 * @db_path: that agent's libreclaw database
 * @provenance_path: (nullable): the fleet `provenance.db` (since 0.85.0).
 *   %NULL counts only rows whose stored task id is @task_id
 * @task_id: a task id
 * @cost_micros: (out): the priced cost of turns for @task_id
 * @turns: (out): how many priced turns that was
 * @error: (out) (optional): return location for a #GError
 *
 * A row with a stored task id counts for that task only.  A row with no
 * stored task id counts when every provenance step of its turn names
 * @task_id.  A missing file counts as nothing and returns %TRUE.  A
 * provenance file that is there and cannot be read fails the total.
 *
 * Returns: %FALSE when a file is there and cannot be read
 * Since: 0.84.0
 */
gboolean clawt_usage_task_totals(const gchar  *ledger_path,
				 const gchar  *db_path,
				 const gchar  *provenance_path,
				 const gchar  *task_id,
				 gint64       *cost_micros,
				 gint64       *turns,
				 GError      **error);

/**
 * clawt_usage_ledger_set_provenance:
 * @self: a #ClawtUsageLedger
 * @path: (nullable): the fleet's provenance.db
 *
 * Where a tag report reads a task for a turn that stored a turn id and
 * no task.  %NULL reads none.
 *
 * Since: 0.84.0
 */
void clawt_usage_ledger_set_provenance(ClawtUsageLedger *self,
				       const gchar      *path);

/**
 * clawt_usage_ledger_set_work_rules:
 * @self: a #ClawtUsageLedger
 * @enabled: whether a tag report with no stored tags and no
 *   `cost.tag_rules` match uses clawt_usage_work_tags()
 *
 * Since: 0.84.0
 */
void clawt_usage_ledger_set_work_rules(ClawtUsageLedger *self,
				       gboolean          enabled);

/**
 * clawt_usage_ledger_note_task:
 * @self: a #ClawtUsageLedger
 * @id: the task id
 * @title: (nullable): its title
 * @prompt: (nullable): its prompt
 * @assignee: (nullable): its assignee
 * @task_origin: (nullable): its origin
 * @parent_id: (nullable): its parent task
 * @tags: (nullable) (array zero-terminated=1): tags stored on the task
 *
 * One task a tag report may join.  Noting the same id again replaces it.
 *
 * Since: 0.84.0
 */
void clawt_usage_ledger_note_task(ClawtUsageLedger   *self,
				  const gchar        *id,
				  const gchar        *title,
				  const gchar        *prompt,
				  const gchar        *assignee,
				  const gchar        *task_origin,
				  const gchar        *parent_id,
				  const gchar *const *tags);

/**
 * clawt_usage_ledger_load_tasks:
 * @self: a #ClawtUsageLedger
 * @tasks_db: the fleet's tasks.db
 * @error: (out) (optional): return location for a #GError
 *
 * Notes every task in @tasks_db.  A file that is not there notes nothing
 * and returns %TRUE.
 *
 * Returns: %FALSE when the file is there and cannot be read
 * Since: 0.84.0
 */
gboolean clawt_usage_ledger_load_tasks(ClawtUsageLedger  *self,
				       const gchar       *tasks_db,
				       GError           **error);

/**
 * clawt_usage_ledger_chart:
 * @reply: a `usage.ledger` reply grouped by tag
 *
 * An UpSet of that reply: one bar per tag, sized by its share of the
 * priced total, then one row per exact set of tags, then one block per
 * bot when the reply carries `agents`.  A turn counts in full under
 * every tag it has.  The sets, including untagged, add up to the total.
 * Bot totals add up to the same total.
 *
 * Returns: (transfer full): the chart
 * Since: 0.84.0
 */
gchar *clawt_usage_ledger_chart(JsonObject *reply);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtUsageOrigin, clawt_usage_origin_free)

G_END_DECLS
