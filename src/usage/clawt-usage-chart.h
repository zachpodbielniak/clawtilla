/*
 * clawt-usage-chart.h - The Spend page's charts, as every client draws them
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

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_USAGE_CHART_SERIES_MAX:
 *
 * How many series a trend names before the rest are folded into
 * %CLAWT_USAGE_CHART_OTHER: eight colours a person can still tell apart.
 *
 * Since: 0.86.0
 */
#define CLAWT_USAGE_CHART_SERIES_MAX (8)

/**
 * CLAWT_USAGE_CHART_OTHER:
 *
 * The key of the row clawt_usage_chart_fold() sums the rest into, labelled
 * "Other".  In parentheses, like "(unknown)", so no tag, agent or model
 * can be spelled the same.
 *
 * Since: 0.86.0
 */
#define CLAWT_USAGE_CHART_OTHER "(other)"

/**
 * CLAWT_USAGE_CHART_TOTAL:
 *
 * The key of the single series a trend has when its reply is grouped by
 * day alone, labelled "Total".
 *
 * Since: 0.86.0
 */
#define CLAWT_USAGE_CHART_TOTAL "(total)"

/* ── Colours ─────────────────────────────────────────────────────── */

/**
 * clawt_usage_tag_color:
 * @tag: (nullable): a tag, `untagged`, or %CLAWT_USAGE_CHART_OTHER
 *
 * The colour a tag is drawn in, the same in every client.  The tags of
 * the default `cost.tags` list -- feature, fix, verification, review,
 * ops, research, chat, routine -- take a fixed palette by their place in
 * that list; any other tag takes one of eight more by a stable hash of
 * its name (32-bit FNV-1a over its bytes, modulo 8), so it keeps its
 * colour from one day to the next.  `untagged` (and %NULL or "") is a
 * neutral grey and %CLAWT_USAGE_CHART_OTHER a lighter one.
 *
 * Returns: (transfer none): a `#rrggbb` colour, never %NULL
 *
 * Since: 0.86.0
 */
const gchar *clawt_usage_tag_color(const gchar *tag);

/**
 * clawt_usage_chart_color:
 * @dimension: what @key is: "tag", "agent", "model", "origin" or "day"
 * @key: (nullable): the row's key
 * @agent_colors: (nullable): agent id -> colour, the faces the client
 *   already paints (each agent's `color_resolved`)
 *
 * The one rule for a series' colour.  A tag is clawt_usage_tag_color().
 * An agent is clawt_avatar_color() of its id and its entry in the
 * agent colours: that colour when it is one, else the face colour
 * derived from the id.  A model or an origin takes the
 * hashed palette clawt_usage_tag_color() gives a tag not on the list.  A
 * day, and %CLAWT_USAGE_CHART_TOTAL, is the one total colour.
 * %CLAWT_USAGE_CHART_OTHER and `untagged` are their greys in every
 * dimension.
 *
 * Returns: (transfer none): a `#rrggbb` colour -- or, for an agent, its
 *   colour from @agent_colors as given (`#rgb` too), valid while
 *   @agent_colors is -- never %NULL
 *
 * Since: 0.86.0
 */
const gchar *clawt_usage_chart_color(const gchar *dimension,
				     const gchar *key,
				     JsonObject  *agent_colors);

/* ── Periods ─────────────────────────────────────────────────────── */

/**
 * clawt_usage_chart_period_count:
 *
 * The periods the Spend page offers: Today, 7 days, 30 days, 90 days and
 * All time.  Not the Fleet page's list (clawt_usage_period_count()),
 * which has no 90 days and counts back in 24-hour steps: a chart of days
 * starts at a midnight.
 *
 * Returns: how many there are
 *
 * Since: 0.86.0
 */
guint clawt_usage_chart_period_count(void);

/**
 * clawt_usage_chart_period_nth:
 * @n: an index below clawt_usage_chart_period_count()
 *
 * Returns: (transfer none): the nickname: "today", "7d", "30d", "90d" or
 *   "all"
 *
 * Since: 0.86.0
 */
const gchar *clawt_usage_chart_period_nth(guint n);

/**
 * clawt_usage_chart_period_label:
 * @n: an index below clawt_usage_chart_period_count()
 *
 * Returns: (transfer none): "Today", "7 days", "30 days", "90 days" or
 *   "All time"
 *
 * Since: 0.86.0
 */
const gchar *clawt_usage_chart_period_label(guint n);

/**
 * clawt_usage_chart_period_days:
 * @n: an index below clawt_usage_chart_period_count()
 *
 * Returns: how many days the period covers, today included: 1, 7, 30,
 *   90, or 0 for all time
 *
 * Since: 0.86.0
 */
guint clawt_usage_chart_period_days(guint n);

/**
 * clawt_usage_chart_period_since:
 * @n: an index below clawt_usage_chart_period_count()
 * @now: unix seconds
 *
 * The `since` to ask `usage.ledger` for: local midnight at the start of
 * the oldest day the period covers -- today's for Today, six days
 * before today's for 7 days -- so the trend's first bar is a whole day.
 * Counted in dates, not in 86400-second steps (clawt_usage_day_starts()).
 *
 * Returns: unix seconds, or 0 for all time (and for an @n out of range)
 *
 * Since: 0.86.0
 */
gint64 clawt_usage_chart_period_since(guint n, gint64 now);

/**
 * clawt_usage_chart_period_index:
 * @nick: (nullable): a nickname from clawt_usage_chart_period_nth()
 *
 * Returns: its index, or clawt_usage_chart_period_default() for anything
 *   else -- a saved setting from a newer client lands somewhere sensible
 *
 * Since: 0.86.0
 */
guint clawt_usage_chart_period_index(const gchar *nick);

/**
 * clawt_usage_chart_period_default:
 *
 * Returns: the period a Spend page opens on: 30 days
 *
 * Since: 0.86.0
 */
guint clawt_usage_chart_period_default(void);

/* ── Views ───────────────────────────────────────────────────────── */

/**
 * clawt_usage_chart_view_count:
 *
 * The Spend page's views: Tags, Agents, Agents × tags, Models, Origins.
 *
 * Returns: how many there are
 *
 * Since: 0.86.0
 */
guint clawt_usage_chart_view_count(void);

/**
 * clawt_usage_chart_view_nth:
 * @n: an index below clawt_usage_chart_view_count()
 *
 * Returns: (transfer none): the nickname: "tags", "agents", "agent-tags",
 *   "models" or "origins"
 *
 * Since: 0.86.0
 */
const gchar *clawt_usage_chart_view_nth(guint n);

/**
 * clawt_usage_chart_view_label:
 * @n: an index below clawt_usage_chart_view_count()
 *
 * Returns: (transfer none): "Tags", "Agents", "Agents × tags", "Models"
 *   or "Origins"
 *
 * Since: 0.86.0
 */
const gchar *clawt_usage_chart_view_label(guint n);

/**
 * clawt_usage_chart_view_by:
 * @n: an index below clawt_usage_chart_view_count()
 *
 * Returns: (transfer none): the `by` the view's breakdown asks
 *   `usage.ledger` for: "tag", "agent", "agent,tag", "model" or "origin"
 *
 * Since: 0.86.0
 */
const gchar *clawt_usage_chart_view_by(guint n);

/**
 * clawt_usage_chart_view_trend_by:
 * @n: an index below clawt_usage_chart_view_count()
 *
 * The `by` the view's trend asks for: "day,tag" for Tags and "day,agent"
 * for Agents, stacked by that dimension; "day" for the rest, one series.
 * A daemon older than 0.86.0 refuses the first two with
 * `INVALID_ARGUMENT`; ask again with "day" and draw that.
 *
 * Returns: (transfer none): the trend's `by`
 *
 * Since: 0.86.0
 */
const gchar *clawt_usage_chart_view_trend_by(guint n);

/**
 * clawt_usage_chart_view_index:
 * @nick: (nullable): a nickname from clawt_usage_chart_view_nth()
 *
 * Returns: its index, or 0 (Tags) for anything else
 *
 * Since: 0.86.0
 */
guint clawt_usage_chart_view_index(const gchar *nick);

/* ── Words ───────────────────────────────────────────────────────── */

/**
 * clawt_usage_chart_day_label:
 * @date: (nullable): a `usage.ledger` day key, "YYYY-MM-DD"
 *
 * Returns: (transfer full): "Dec 2" -- English month, no leading zero,
 *   the same in every client whatever its locale -- or a copy of @date
 *   when it is not a date
 *
 * Since: 0.86.0
 */
gchar *clawt_usage_chart_day_label(const gchar *date);

/* ── The model ───────────────────────────────────────────────────── */

/**
 * clawt_usage_chart_fold:
 * @rows: (nullable): ledger rows (`groups`, `tags`, ...), in the order
 *   to keep them -- most expensive first
 * @keep: how many to name, usually %CLAWT_USAGE_CHART_SERIES_MAX
 *
 * The first @keep rows, copied, and when there are more, one more row
 * keyed %CLAWT_USAGE_CHART_OTHER whose `turns`, `unpriced_turns`,
 * `input_tokens`, `output_tokens` and `cost_micros` are the rest's sums.
 * Nine rows with @keep 8 are eight and an Other of one: "at most eight
 * named" is the rule, not "fold when it saves room".
 *
 * Returns: (transfer full): a JSON array node
 *
 * Since: 0.86.0
 */
JsonNode *clawt_usage_chart_fold(JsonArray *rows, guint keep);

/**
 * clawt_usage_chart_cards:
 * @reply: a `usage.ledger` reply
 *
 * The headline cards, each `{key, label, value, detail?}`:
 *
 * - `total`, "Total spend": clawt_usage_ledger_cost_label() of `total`;
 * - `turns`, "Turns": the count, digits grouped ("1,234");
 * - `unpriced`, "Unpriced": the count, detail "3 turns with no price" or
 *   "every turn has a price" -- never "$0.00", unknown is not free;
 * - `media`, "Media", only when `media.calls` > 0: the dollars, detail
 *   "3 calls", and " · 40 credits unpriced" when Meshy credits have no
 *   price;
 * - `untagged`, "Untagged", only for `by` "tag": its share of the total
 *   (clawt_usage_share_label()), detail "$0.08 of $4.66".
 *
 * Returns: (transfer full): a JSON array node
 *
 * Since: 0.86.0
 */
JsonNode *clawt_usage_chart_cards(JsonObject *reply);

/**
 * clawt_usage_chart_rows:
 * @reply: a `usage.ledger` reply
 * @agent_colors: (nullable): as for clawt_usage_chart_color()
 *
 * The breakdown's bars, most expensive first, each `{key, label, color,
 * cost, cost_micros, turns, unpriced_turns, share, bar, subtitle}`:
 * `cost` from clawt_usage_ledger_cost_label(), `share` of the total's
 * cost from clawt_usage_share_label(), `bar` the length in thousandths
 * of the longest row's (rounded half up; 0 when nothing is priced), and
 * `subtitle` from clawt_usage_ledger_row_subtitle().
 *
 * By "tag" the rows are the per-tag rows (`tags`, which overlap), then
 * untagged when it has turns.  By "agent,tag" they are the agents'
 * totals.  By "day,tag" and "day,agent" they are the window's `groups`.
 * Otherwise `groups`.  `label` is the key, but "Other" and "Total" for
 * %CLAWT_USAGE_CHART_OTHER and %CLAWT_USAGE_CHART_TOTAL.
 *
 * Returns: (transfer full): a JSON array node
 *
 * Since: 0.86.0
 */
JsonNode *clawt_usage_chart_rows(JsonObject *reply, JsonObject *agent_colors);

/**
 * clawt_usage_chart_sets:
 * @reply: a `usage.ledger` reply grouped by "tag"
 *
 * The UpSet list: one row per exact set of tags that has turns, as
 * `groups` orders them (untagged last), each `{key, label, tags,
 * colors, cost, cost_micros, turns, unpriced_turns, share, bar}`.
 * `tags` is the set split on "+", `colors` their clawt_usage_tag_color()
 * (untagged is an empty set with the untagged grey), `share` of the
 * total, and `bar` in thousandths of the largest set.  The sets add up
 * to the total.
 *
 * Returns: (transfer full): a JSON array node, empty for another `by`
 *
 * Since: 0.86.0
 */
JsonNode *clawt_usage_chart_sets(JsonObject *reply);

/**
 * clawt_usage_chart_agents:
 * @reply: a `usage.ledger` reply grouped by "agent,tag"
 * @agent_colors: (nullable): as for clawt_usage_chart_color()
 *
 * One stacked bar per agent: the clawt_usage_chart_rows() fields of the
 * agent's total, and `segments`, each tag of it `{key, label, color,
 * cost, cost_micros, share, width}`.  `share` is the tag's cost against
 * the agent's (a turn counts in each of its tags, so these overlap, as
 * the CLI says).  `width` is the segment's part of the agent's bar in
 * thousandths, apportioned by cost so the segments add up to exactly
 * 1000 -- the tag's cost over the sum of the agent's tag costs, rounded
 * cumulatively -- or all 0 when nothing of it is priced.  A turn with
 * two tags thus takes half its width under each.
 *
 * Returns: (transfer full): a JSON array node, empty for another `by`
 *
 * Since: 0.86.0
 */
JsonNode *clawt_usage_chart_agents(JsonObject *reply, JsonObject *agent_colors);

/**
 * clawt_usage_chart_trend:
 * @reply: a `usage.ledger` reply grouped by "day,tag", "day,agent" or
 *   "day"
 * @agent_colors: (nullable): as for clawt_usage_chart_color()
 *
 * The trend: `{by, series, max_micros, days}`.
 *
 * `series` is `[{key, label, color}]`: the reply's `groups` folded to
 * %CLAWT_USAGE_CHART_SERIES_MAX and Other (clawt_usage_chart_fold()); by
 * "day" alone, one series, %CLAWT_USAGE_CHART_TOTAL.
 *
 * `days` holds every local date from the reply's `since` (its first day
 * when `since` is 0) to its `now`, oldest first, a day with no turns
 * included at zero -- at most 1000, the newest kept.  Each is `{key,
 * label, cost, cost_micros, turns, unpriced_turns, bar, values, parts,
 * shares}`: `label` from clawt_usage_chart_day_label(); `bar` the day's
 * height in thousandths of the most expensive day's; and per series, in
 * `series` order, `values` (its cost that day, in micros), `parts` (its
 * share of the day's bar in thousandths, apportioned so they add up to
 * 1000 when any is priced -- by tag a turn counts in each of its tags,
 * so the raw values can add up to more than the day) and `shares`
 * (clawt_usage_share_label() of the value against the day's cost: what
 * a hover says).  `max_micros` is the most expensive day's cost.
 *
 * Returns: (transfer full): a JSON object node
 *
 * Since: 0.86.0
 */
JsonNode *clawt_usage_chart_trend(JsonObject *reply, JsonObject *agent_colors);

/**
 * clawt_usage_chart_model:
 * @breakdown: the `usage.ledger` reply for the view's
 *   clawt_usage_chart_view_by()
 * @trend: (nullable): the reply for its clawt_usage_chart_view_trend_by()
 * @agent_colors: (nullable): as for clawt_usage_chart_color()
 *
 * Everything a Spend page draws, in one object, so four clients draw the
 * same page: `by` (the breakdown's), `cards`, `note` when
 * clawt_usage_ledger_notes() has one, `rows`, and by "tag" `sets`, by
 * "agent,tag" `agents` and `legend` (`[{key, label, color}]`: the tags in
 * the reply's `tags` order, then untagged when any agent has it), and
 * `trend` when @trend is given.
 *
 * Returns: (transfer full): a JSON object node
 *
 * Since: 0.86.0
 */
JsonNode *clawt_usage_chart_model(JsonObject *breakdown,
				  JsonObject *trend,
				  JsonObject *agent_colors);

G_END_DECLS
