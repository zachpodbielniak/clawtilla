/*
 * clawt-lrg-spend-model.h - What the Spend page decides, without libregnum
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The Spend page's state and every choice it makes that is not drawing:
 * which period, view and agent are chosen, the two usage.ledger frames
 * that follow from them (the view's breakdown and its trend), falling
 * back to a trend by "day" when an older daemon refuses "day,tag" or
 * "day,agent", what a click on a breakdown row does, the trend's cost
 * axis, which day labels fit, and what hovering a day says.  What a
 * chart *says* -- costs, shares, colours, bar lengths -- is
 * clawt_usage_chart_model()'s, in libclawt, so every client agrees; this
 * file only keeps the replies and asks that for the picture.  Tested by
 * tests/test-lrg-models-spend.c with no libregnum and no display.
 */

#pragma once

#include "clawt-lrg-model.h"

G_BEGIN_DECLS

/**
 * ClawtLrgSpend:
 * @period: the chosen period, an index below
 *   clawt_usage_chart_period_count()
 * @view: the chosen view, an index below clawt_usage_chart_view_count()
 * @agent: (nullable): the agent the page is narrowed to; used only by
 *   the views that take one (clawt_lrg_spend_narrows())
 * @highlight: (nullable): the trend series a click on a Tags row lit
 * @trend_day_only: the daemon refused the view's stacked trend, so the
 *   trend is asked for by "day" until the page is shown again
 * @breakdown: (nullable): the last breakdown reply
 * @trend: (nullable): the last trend reply
 * @chart: (nullable): clawt_usage_chart_model() of the two
 *
 * The Spend page's state.  Owned by the page; free with
 * clawt_lrg_spend_free().
 */
typedef struct {
    guint      period;
    guint      view;
    gchar     *agent;
    gchar     *highlight;
    gboolean   trend_day_only;
    JsonNode  *breakdown;
    JsonNode  *trend;
    JsonNode  *chart;
} ClawtLrgSpend;

/**
 * ClawtLrgSpendClick:
 * @CLAWT_LRG_SPEND_CLICK_NONE: the row does nothing in this view
 * @CLAWT_LRG_SPEND_CLICK_REDRAW: the picture changed; draw it again from
 *   the replies already held
 * @CLAWT_LRG_SPEND_CLICK_READ: the question changed; ask the daemon again
 *
 * What a click on a breakdown row asks of the page.
 */
typedef enum {
    CLAWT_LRG_SPEND_CLICK_NONE = 0,
    CLAWT_LRG_SPEND_CLICK_REDRAW,
    CLAWT_LRG_SPEND_CLICK_READ
} ClawtLrgSpendClick;

/**
 * ClawtLrgSpendAxis:
 * @top_micros: the cost at the top of the plot, a whole number of steps
 *   at or above the most expensive day; 0 when nothing was spent
 * @step_micros: the cost between two gridlines: 1, 2 or 5 times a power
 *   of ten micro-dollars
 * @n_ticks: how many gridlines above the baseline (top / step)
 * @scale: how high the most expensive day reaches, in thousandths of
 *   the plot -- a day's `bar` times this over 1000 is its height
 *
 * The trend's cost axis.
 */
typedef struct {
    gint64 top_micros;
    gint64 step_micros;
    guint  n_ticks;
    guint  scale;
} ClawtLrgSpendAxis;

/**
 * ClawtLrgSpendLine:
 * @color: (nullable): the series colour to draw a chip in, `#rrggbb`
 * @text: the line
 *
 * One line of what hovering a day says.
 */
typedef struct {
    gchar *color;
    gchar *text;
} ClawtLrgSpendLine;

/**
 * clawt_lrg_spend_line_free:
 * @line: (nullable): a #ClawtLrgSpendLine
 */
void clawt_lrg_spend_line_free(ClawtLrgSpendLine *line);

/**
 * clawt_lrg_spend_new:
 *
 * A page on clawt_usage_chart_period_default() and the first view
 * (Tags), narrowed to nobody.
 *
 * Returns: (transfer full): the state
 */
ClawtLrgSpend *clawt_lrg_spend_new(void);

/**
 * clawt_lrg_spend_free:
 * @spend: (nullable): the state
 */
void clawt_lrg_spend_free(ClawtLrgSpend *spend);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtLrgSpend, clawt_lrg_spend_free)

/* ── The question ─────────────────────────────────────────────────── */

/**
 * clawt_lrg_spend_set_period:
 * @spend: the state
 * @period: an index below clawt_usage_chart_period_count()
 *
 * Returns: %TRUE when it changed and the page must read again; an index
 *   out of range changes nothing
 */
gboolean clawt_lrg_spend_set_period(ClawtLrgSpend *spend, guint period);

/**
 * clawt_lrg_spend_set_view:
 * @spend: the state
 * @view: an index below clawt_usage_chart_view_count()
 *
 * A new view drops the highlight, which named a series of the old one.
 *
 * Returns: %TRUE when it changed and the page must read again
 */
gboolean clawt_lrg_spend_set_view(ClawtLrgSpend *spend, guint view);

/**
 * clawt_lrg_spend_set_agent:
 * @spend: the state
 * @agent: (nullable): an agent id; %NULL or "" for every agent
 *
 * Returns: %TRUE when the agent the frames carry changed, so the page
 *   must read again -- not when a view that takes no agent was told one
 */
gboolean clawt_lrg_spend_set_agent(ClawtLrgSpend *spend, const gchar *agent);

/**
 * clawt_lrg_spend_narrows:
 * @spend: the state
 *
 * Whether the view can be narrowed to one agent: Tags and Agents × tags,
 * as docs/spending.org has it.  The others are about the whole fleet.
 *
 * Returns: %TRUE for those two views
 */
gboolean clawt_lrg_spend_narrows(const ClawtLrgSpend *spend);

/**
 * clawt_lrg_spend_agent_filter:
 * @spend: the state
 *
 * Returns: (nullable) (transfer none): the agent the frames carry, or
 *   %NULL when none is chosen or the view takes none
 */
const gchar *clawt_lrg_spend_agent_filter(const ClawtLrgSpend *spend);

/**
 * clawt_lrg_spend_trend_by:
 * @spend: the state
 *
 * Returns: (transfer none): the view's clawt_usage_chart_view_trend_by(),
 *   or "day" once the daemon refused that
 */
const gchar *clawt_lrg_spend_trend_by(const ClawtLrgSpend *spend);

/**
 * clawt_lrg_spend_breakdown_payload:
 * @spend: the state
 * @now: unix seconds
 *
 * The `usage.ledger` payload for the breakdown: `since` from
 * clawt_usage_chart_period_since(), the view's `by`, and `agent` when
 * the page is narrowed.
 *
 * Returns: (transfer full): the payload
 */
JsonNode *clawt_lrg_spend_breakdown_payload(const ClawtLrgSpend *spend,
                                            gint64               now);

/**
 * clawt_lrg_spend_trend_payload:
 * @spend: the state
 * @now: unix seconds
 *
 * The same, for the trend (clawt_lrg_spend_trend_by()).
 *
 * Returns: (transfer full): the payload
 */
JsonNode *clawt_lrg_spend_trend_payload(const ClawtLrgSpend *spend,
                                        gint64               now);

/**
 * clawt_lrg_spend_trend_refused:
 * @spend: the state
 * @error: (nullable): why the trend read failed
 *
 * A daemon before 0.86.0 answers "day,tag" and "day,agent" with
 * `INVALID_ARGUMENT`.  That is not a failure to show: the page asks
 * again by "day" and draws one series.  Anything else -- or a refusal of
 * "day" itself -- is.
 *
 * Returns: %TRUE when the trend should be asked for again by "day"
 *   (and clawt_lrg_spend_trend_by() now says so)
 */
gboolean clawt_lrg_spend_trend_refused(ClawtLrgSpend *spend,
                                       const GError  *error);

/**
 * clawt_lrg_spend_forget_refusal:
 * @spend: the state
 *
 * Ask for the stacked trend again next time: the page was shown anew,
 * and the daemon may have been upgraded meanwhile.
 */
void clawt_lrg_spend_forget_refusal(ClawtLrgSpend *spend);

/* ── The answer ───────────────────────────────────────────────────── */

/**
 * clawt_lrg_spend_take:
 * @spend: the state
 * @breakdown: (nullable): the breakdown reply
 * @trend: (nullable): the trend reply, %NULL when it failed
 * @agent_colors: (nullable): agent id -> colour, as for
 *   clawt_usage_chart_color()
 *
 * Keeps both replies and builds the chart from them.  With no breakdown
 * there is no chart.
 */
void clawt_lrg_spend_take(ClawtLrgSpend *spend,
                          JsonNode      *breakdown,
                          JsonNode      *trend,
                          JsonObject    *agent_colors);

/**
 * clawt_lrg_spend_rebuild:
 * @spend: the state
 * @agent_colors: (nullable): as for clawt_lrg_spend_take()
 *
 * Builds the chart again from the replies already held, for an agent's
 * colour that changed.
 */
void clawt_lrg_spend_rebuild(ClawtLrgSpend *spend, JsonObject *agent_colors);

/**
 * clawt_lrg_spend_chart:
 * @spend: the state
 *
 * Returns: (nullable) (transfer none): the chart
 *   (clawt_usage_chart_model()), or %NULL before a reply
 */
JsonObject *clawt_lrg_spend_chart(const ClawtLrgSpend *spend);

/**
 * clawt_lrg_spend_is_empty:
 * @spend: the state
 *
 * Returns: %TRUE when the chart counts no turns and no paid media:
 *   nothing was spent in the period, and the page says so instead of
 *   drawing empty axes
 */
gboolean clawt_lrg_spend_is_empty(const ClawtLrgSpend *spend);

/**
 * clawt_lrg_spend_agent_colors_new:
 * @agents: (nullable): an `agent.list` reply
 *
 * Each agent's `color_resolved` (else `color`), by id: the colours the
 * client already paints the agents' faces in, so a chart's agent is the
 * colour of their face.
 *
 * Returns: (transfer full): agent id -> colour; empty without a list
 */
JsonObject *clawt_lrg_spend_agent_colors_new(JsonNode *agents);

/**
 * clawt_lrg_spend_agent_choices:
 * @agents: (nullable): an `agent.list` reply
 * @ids: (out) (transfer full): "" then each agent's id, %NULL-terminated
 * @labels: (out) (transfer full): "All agents" then each agent's name
 *   (its id when it has none), %NULL-terminated
 *
 * The agent filter's choices.
 */
void clawt_lrg_spend_agent_choices(JsonNode *agents,
                                   gchar  ***ids,
                                   gchar  ***labels);

/* ── Clicks ───────────────────────────────────────────────────────── */

/**
 * clawt_lrg_spend_row_clickable:
 * @spend: the state
 *
 * Returns: whether a breakdown row does anything when clicked: on Tags
 *   it lights its series in the trend, on Agents and Agents × tags it
 *   narrows the page to that agent
 */
gboolean clawt_lrg_spend_row_clickable(const ClawtLrgSpend *spend);

/**
 * clawt_lrg_spend_click:
 * @spend: the state
 * @key: (nullable): the row's key
 *
 * What clicking a breakdown row does, done to @spend:
 *
 * - Tags: lights that tag in the trend, or puts it out when it was lit.
 * - Agents: switches to Agents × tags narrowed to that agent.
 * - Agents × tags: narrows to that agent, or widens again when the page
 *   was already narrowed to it.
 * - Models, Origins, and %CLAWT_USAGE_CHART_OTHER anywhere: nothing.
 *
 * Returns: what the page has to do next
 */
ClawtLrgSpendClick clawt_lrg_spend_click(ClawtLrgSpend *spend,
                                         const gchar   *key);

/**
 * clawt_lrg_spend_dimmed:
 * @spend: the state
 * @series: (nullable): a trend series' key
 *
 * Returns: %TRUE when a series is lit and @series is not it, so it is
 *   drawn faint behind the lit one
 */
gboolean clawt_lrg_spend_dimmed(const ClawtLrgSpend *spend,
                                const gchar         *series);

/* ── Drawing the trend ────────────────────────────────────────────── */

/**
 * clawt_lrg_spend_axis:
 * @max_micros: the most expensive day's cost (the trend's `max_micros`)
 * @axis: (out caller-allocates): the axis
 *
 * A cost axis with two to five gridlines at round figures: the step is
 * the smallest 1, 2 or 5 times a power of ten that needs no more than
 * four steps to reach @max_micros, and the top is the first step at or
 * above it.  Nothing spent is an axis of nothing (all zero).
 */
void clawt_lrg_spend_axis(gint64 max_micros, ClawtLrgSpendAxis *axis);

/**
 * clawt_lrg_spend_tick_label:
 * @axis: an axis
 * @tick: 0 (the baseline) to @axis's n_ticks
 *
 * Returns: (transfer full): the gridline's cost, as
 *   clawt_usage_format_cost() writes it
 */
gchar *clawt_lrg_spend_tick_label(const ClawtLrgSpendAxis *axis, guint tick);

/**
 * clawt_lrg_spend_tick_position:
 * @axis: an axis
 * @tick: 0 to @axis's n_ticks
 *
 * Returns: the gridline's height in thousandths of the plot
 */
guint clawt_lrg_spend_tick_position(const ClawtLrgSpendAxis *axis, guint tick);

/**
 * clawt_lrg_spend_day_height:
 * @axis: an axis
 * @bar: a day's `bar`, in thousandths of the most expensive day
 *
 * Returns: the day's height in thousandths of the plot, rounded half up
 */
guint clawt_lrg_spend_day_height(const ClawtLrgSpendAxis *axis, guint bar);

/**
 * clawt_lrg_spend_label_stride:
 * @n_days: how many days the trend has
 * @fit: how many day labels fit under it side by side
 *
 * Every how many days a label is written, so they do not run into each
 * other: 1 when all fit, else the smallest stride that fits.  The newest
 * day is always labelled, and the stride counts back from it.
 *
 * Returns: the stride, at least 1
 */
guint clawt_lrg_spend_label_stride(guint n_days, guint fit);

/**
 * clawt_lrg_spend_day_labelled:
 * @n_days: how many days the trend has
 * @stride: from clawt_lrg_spend_label_stride()
 * @index: a day, 0 the oldest
 *
 * Returns: whether @index gets a label: every @stride-th counting back
 *   from the newest
 */
gboolean clawt_lrg_spend_day_labelled(guint n_days, guint stride, guint index);

/**
 * clawt_lrg_spend_day_readout:
 * @trend: (nullable): the chart's `trend`
 * @index: a day, 0 the oldest
 *
 * What hovering a day says: its date; its cost and turns ("$3.50 · 3
 * turns", with " · 1 unpriced" when any were); then each series that
 * spent that day, most expensive first in the series' own order, as
 * "feature $2.00 · 57%" with the series colour.  A day of one series
 * (the total) has no series lines, and a day nothing ran says "Nothing
 * spent".
 *
 * Returns: (transfer full) (element-type ClawtLrgSpendLine): the lines,
 *   empty for an @index out of range
 */
GPtrArray *clawt_lrg_spend_day_readout(JsonObject *trend, guint index);

/**
 * clawt_lrg_spend_trend_caption:
 * @trend: (nullable): the chart's `trend`
 *
 * Returns: (transfer none): "Each day, by tag", "Each day, by agent", or
 *   "Each day's total" -- from the trend that was drawn, so a refused
 *   stacked trend is named for what it shows
 */
const gchar *clawt_lrg_spend_trend_caption(JsonObject *trend);

/* ── The tag sets ─────────────────────────────────────────────────── */

/**
 * clawt_lrg_spend_set_columns:
 * @chart: (nullable): the chart on the Tags view
 *
 * The tag-set matrix's columns: each tag of the breakdown's rows, in
 * their order (most expensive first), untagged and Other left out --
 * untagged is the set with no dots.
 *
 * Returns: (transfer full) (element-type utf8): the tag keys
 */
GPtrArray *clawt_lrg_spend_set_columns(JsonObject *chart);

/**
 * clawt_lrg_spend_set_has:
 * @set: (nullable): one of the chart's `sets`
 * @tag: (nullable): a tag
 *
 * Returns: whether @tag is in the set
 */
gboolean clawt_lrg_spend_set_has(JsonObject *set, const gchar *tag);

/**
 * clawt_lrg_spend_breakdown_title:
 * @spend: the state
 *
 * Returns: (transfer full): the breakdown's heading: the view's label,
 *   and " · <agent>" when the page is narrowed
 */
gchar *clawt_lrg_spend_breakdown_title(const ClawtLrgSpend *spend);

G_END_DECLS
