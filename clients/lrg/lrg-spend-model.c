/*
 * lrg-spend-model.c - What the Spend page decides, without libregnum
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-lrg-spend-model.h.  No libregnum: tests/test-lrg-models-spend.c
 * includes this file and runs it on the chart fixtures under
 * tests/fixtures/usage-chart/, the same replies libclawt's own chart test
 * reads.
 */

#include "clawt-lrg-spend-model.h"

#include <string.h>

/* How many steps the trend's axis may take to reach its busiest day. */
#define AXIS_MAX_STEPS (4)

/* ── Small readers ────────────────────────────────────────────────── */

/* A member that must be an array, or NULL: a reply is never trusted. */
static JsonArray *
array_member(JsonObject *object, const gchar *name)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return NULL;

    node = json_object_get_member(object, name);
    return JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

/* The element at @i when it is an object, else NULL. */
static JsonObject *
object_at(JsonArray *array, guint i)
{
    JsonNode *node;

    if (array == NULL || i >= json_array_get_length(array))
        return NULL;

    node = json_array_get_element(array, i);
    return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

/* The integer at @i when there is one, else 0. */
static gint64
int_at(JsonArray *array, guint i)
{
    JsonNode *node;

    if (array == NULL || i >= json_array_get_length(array))
        return 0;

    node = json_array_get_element(array, i);
    if (!JSON_NODE_HOLDS_VALUE(node))
        return 0;

    return json_node_get_int(node);
}

/* The string at @i when there is one, else NULL. */
static const gchar *
string_at(JsonArray *array, guint i)
{
    JsonNode *node;

    if (array == NULL || i >= json_array_get_length(array))
        return NULL;

    node = json_array_get_element(array, i);
    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;

    return json_node_get_string(node);
}

static const gchar *
view_nick(const ClawtLrgSpend *spend)
{
    return clawt_usage_chart_view_nth(spend->view);
}

/* ── State ────────────────────────────────────────────────────────── */

void
clawt_lrg_spend_line_free(ClawtLrgSpendLine *line)
{
    if (line == NULL)
        return;

    g_free(line->color);
    g_free(line->text);
    g_free(line);
}

static void
line_add(GPtrArray *lines, const gchar *color, gchar *text)
{
    ClawtLrgSpendLine *line = g_new0(ClawtLrgSpendLine, 1);

    line->color = g_strdup(color);
    line->text = text;
    g_ptr_array_add(lines, line);
}

ClawtLrgSpend *
clawt_lrg_spend_new(void)
{
    ClawtLrgSpend *spend = g_new0(ClawtLrgSpend, 1);

    spend->period = clawt_usage_chart_period_default();
    spend->view = 0;
    return spend;
}

void
clawt_lrg_spend_free(ClawtLrgSpend *spend)
{
    if (spend == NULL)
        return;

    g_free(spend->agent);
    g_free(spend->highlight);
    g_clear_pointer(&spend->breakdown, json_node_unref);
    g_clear_pointer(&spend->trend, json_node_unref);
    g_clear_pointer(&spend->chart, json_node_unref);
    g_free(spend);
}

/* ── The question ─────────────────────────────────────────────────── */

gboolean
clawt_lrg_spend_set_period(ClawtLrgSpend *spend, guint period)
{
    g_return_val_if_fail(spend != NULL, FALSE);

    if (period >= clawt_usage_chart_period_count() || period == spend->period)
        return FALSE;

    spend->period = period;
    return TRUE;
}

gboolean
clawt_lrg_spend_set_view(ClawtLrgSpend *spend, guint view)
{
    g_return_val_if_fail(spend != NULL, FALSE);

    if (view >= clawt_usage_chart_view_count() || view == spend->view)
        return FALSE;

    /* the lit series was one of the old view's: a tag is not an agent */
    spend->view = view;
    g_clear_pointer(&spend->highlight, g_free);
    return TRUE;
}

gboolean
clawt_lrg_spend_set_agent(ClawtLrgSpend *spend, const gchar *agent)
{
    g_return_val_if_fail(spend != NULL, FALSE);

    if (agent != NULL && *agent == '\0')
        agent = NULL;

    if (g_strcmp0(agent, spend->agent) == 0)
        return FALSE;

    /*
     * Kept even on a view that takes none, so switching back to Tags
     * finds the agent still chosen; only a change to the frames asks
     * for a read.
     */
    g_free(spend->agent);
    spend->agent = g_strdup(agent);
    return clawt_lrg_spend_narrows(spend);
}

gboolean
clawt_lrg_spend_narrows(const ClawtLrgSpend *spend)
{
    const gchar *nick;

    g_return_val_if_fail(spend != NULL, FALSE);

    nick = view_nick(spend);
    return g_strcmp0(nick, "tags") == 0 || g_strcmp0(nick, "agent-tags") == 0;
}

const gchar *
clawt_lrg_spend_agent_filter(const ClawtLrgSpend *spend)
{
    g_return_val_if_fail(spend != NULL, NULL);

    if (!clawt_lrg_spend_narrows(spend) || spend->agent == NULL)
        return NULL;

    return spend->agent;
}

const gchar *
clawt_lrg_spend_trend_by(const ClawtLrgSpend *spend)
{
    g_return_val_if_fail(spend != NULL, "day");

    if (spend->trend_day_only)
        return "day";

    return clawt_usage_chart_view_trend_by(spend->view);
}

/* {since, by, agent?}: since is a number, so not clawt_ipc_payload_new() */
static JsonNode *
ledger_payload(const ClawtLrgSpend *spend, const gchar *by, gint64 now)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    const gchar *agent = clawt_lrg_spend_agent_filter(spend);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "since");
    json_builder_add_int_value(builder,
                               clawt_usage_chart_period_since(spend->period,
                                                              now));
    json_builder_set_member_name(builder, "by");
    json_builder_add_string_value(builder, by);

    if (agent != NULL) {
        json_builder_set_member_name(builder, "agent");
        json_builder_add_string_value(builder, agent);
    }

    json_builder_end_object(builder);
    return json_builder_get_root(builder);
}

JsonNode *
clawt_lrg_spend_breakdown_payload(const ClawtLrgSpend *spend, gint64 now)
{
    g_return_val_if_fail(spend != NULL, NULL);

    return ledger_payload(spend, clawt_usage_chart_view_by(spend->view), now);
}

JsonNode *
clawt_lrg_spend_trend_payload(const ClawtLrgSpend *spend, gint64 now)
{
    g_return_val_if_fail(spend != NULL, NULL);

    return ledger_payload(spend, clawt_lrg_spend_trend_by(spend), now);
}

gboolean
clawt_lrg_spend_trend_refused(ClawtLrgSpend *spend, const GError *error)
{
    g_return_val_if_fail(spend != NULL, FALSE);

    /*
     * Only the refusal an older daemon gives a grouping it does not
     * have, and only once: "day" refused as well is a real failure, and
     * asking again would loop.
     */
    if (error == NULL ||
        !g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT) ||
        g_strcmp0(clawt_lrg_spend_trend_by(spend), "day") == 0)
        return FALSE;

    spend->trend_day_only = TRUE;
    return TRUE;
}

void
clawt_lrg_spend_forget_refusal(ClawtLrgSpend *spend)
{
    g_return_if_fail(spend != NULL);

    spend->trend_day_only = FALSE;
}

/* ── The answer ───────────────────────────────────────────────────── */

/* A reply's object: clawt_ipc_reply_object(), total over every node */
static JsonObject *
node_object(JsonNode *node)
{
    return clawt_ipc_reply_object(node);
}

void
clawt_lrg_spend_rebuild(ClawtLrgSpend *spend, JsonObject *agent_colors)
{
    JsonObject *breakdown;

    g_return_if_fail(spend != NULL);

    g_clear_pointer(&spend->chart, json_node_unref);
    breakdown = node_object(spend->breakdown);

    if (breakdown == NULL)
        return;

    spend->chart = clawt_usage_chart_model(breakdown,
                                           node_object(spend->trend),
                                           agent_colors);
}

void
clawt_lrg_spend_take(ClawtLrgSpend *spend, JsonNode *breakdown,
                     JsonNode *trend, JsonObject *agent_colors)
{
    g_return_if_fail(spend != NULL);

    /* referenced before the old ones go: the caller may pass them back */
    if (breakdown != NULL)
        json_node_ref(breakdown);
    if (trend != NULL)
        json_node_ref(trend);

    g_clear_pointer(&spend->breakdown, json_node_unref);
    g_clear_pointer(&spend->trend, json_node_unref);
    spend->breakdown = breakdown;
    spend->trend = trend;

    clawt_lrg_spend_rebuild(spend, agent_colors);
}

JsonObject *
clawt_lrg_spend_chart(const ClawtLrgSpend *spend)
{
    g_return_val_if_fail(spend != NULL, NULL);

    return node_object(spend->chart);
}

gboolean
clawt_lrg_spend_is_empty(const ClawtLrgSpend *spend)
{
    JsonObject *breakdown;
    JsonObject *total = NULL;
    JsonObject *media = NULL;

    g_return_val_if_fail(spend != NULL, TRUE);

    breakdown = node_object(spend->breakdown);
    if (breakdown == NULL)
        return TRUE;

    if (json_object_has_member(breakdown, "total"))
        total = node_object(json_object_get_member(breakdown, "total"));
    if (json_object_has_member(breakdown, "media"))
        media = node_object(json_object_get_member(breakdown, "media"));

    /* a turn with no price is still a turn: unknown is not nothing */
    return clawt_ipc_payload_int(total, "turns", 0) == 0 &&
           clawt_ipc_payload_int(media, "calls", 0) == 0;
}

JsonObject *
clawt_lrg_spend_agent_colors_new(JsonNode *agents)
{
    JsonObject *colors = json_object_new();
    JsonArray *list = array_member(node_object(agents), "agents");
    guint i;

    for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
        JsonObject *agent = object_at(list, i);
        const gchar *id = clawt_ipc_payload_string(agent, "id");
        const gchar *color = clawt_ipc_payload_string(agent, "color_resolved");

        /* an older daemon names only the configured colour */
        if (color == NULL || *color == '\0')
            color = clawt_ipc_payload_string(agent, "color");

        if (id != NULL && *id != '\0' && color != NULL && *color != '\0')
            json_object_set_string_member(colors, id, color);
    }

    return colors;
}

void
clawt_lrg_spend_agent_choices(JsonNode *agents, gchar ***ids, gchar ***labels)
{
    GPtrArray *id_list = g_ptr_array_new();
    GPtrArray *label_list = g_ptr_array_new();
    JsonArray *list = array_member(node_object(agents), "agents");
    guint i;

    g_return_if_fail(ids != NULL && labels != NULL);

    g_ptr_array_add(id_list, g_strdup(""));
    g_ptr_array_add(label_list, g_strdup("All agents"));

    for (i = 0; list != NULL && i < json_array_get_length(list); i++) {
        JsonObject *agent = object_at(list, i);
        const gchar *id = clawt_ipc_payload_string(agent, "id");
        const gchar *name = clawt_ipc_payload_string(agent, "name");

        if (id == NULL || *id == '\0')
            continue;

        g_ptr_array_add(id_list, g_strdup(id));
        g_ptr_array_add(label_list,
                        g_strdup(name != NULL && *name != '\0' ? name : id));
    }

    g_ptr_array_add(id_list, NULL);
    g_ptr_array_add(label_list, NULL);
    *ids = (gchar **)g_ptr_array_free(id_list, FALSE);
    *labels = (gchar **)g_ptr_array_free(label_list, FALSE);
}

/* ── Clicks ───────────────────────────────────────────────────────── */

gboolean
clawt_lrg_spend_row_clickable(const ClawtLrgSpend *spend)
{
    const gchar *nick;

    g_return_val_if_fail(spend != NULL, FALSE);

    nick = view_nick(spend);
    return g_strcmp0(nick, "tags") == 0 ||
           g_strcmp0(nick, "agents") == 0 ||
           g_strcmp0(nick, "agent-tags") == 0;
}

ClawtLrgSpendClick
clawt_lrg_spend_click(ClawtLrgSpend *spend, const gchar *key)
{
    const gchar *nick;

    g_return_val_if_fail(spend != NULL, CLAWT_LRG_SPEND_CLICK_NONE);

    /* Other is a sum of several: there is no one thing to narrow to */
    if (key == NULL || *key == '\0' ||
        g_strcmp0(key, CLAWT_USAGE_CHART_OTHER) == 0)
        return CLAWT_LRG_SPEND_CLICK_NONE;

    nick = view_nick(spend);

    /* ── Tags: light the tag in the trend, or put it out ── */
    if (g_strcmp0(nick, "tags") == 0) {
        if (g_strcmp0(spend->highlight, key) == 0) {
            g_clear_pointer(&spend->highlight, g_free);
        } else {
            g_free(spend->highlight);
            spend->highlight = g_strdup(key);
        }
        return CLAWT_LRG_SPEND_CLICK_REDRAW;
    }

    /* ── Agents: that agent's tags ── */
    if (g_strcmp0(nick, "agents") == 0) {
        clawt_lrg_spend_set_view(spend,
                                 clawt_usage_chart_view_index("agent-tags"));
        g_free(spend->agent);
        spend->agent = g_strdup(key);
        return CLAWT_LRG_SPEND_CLICK_READ;
    }

    /* ── Agents × tags: narrow to the agent, or widen again ── */
    if (g_strcmp0(nick, "agent-tags") == 0) {
        clawt_lrg_spend_set_agent(spend,
                                  g_strcmp0(spend->agent, key) == 0 ? NULL
                                                                    : key);
        return CLAWT_LRG_SPEND_CLICK_READ;
    }

    return CLAWT_LRG_SPEND_CLICK_NONE;
}

gboolean
clawt_lrg_spend_dimmed(const ClawtLrgSpend *spend, const gchar *series)
{
    g_return_val_if_fail(spend != NULL, FALSE);

    return spend->highlight != NULL &&
           g_strcmp0(spend->highlight, series) != 0;
}

/* ── Drawing the trend ────────────────────────────────────────────── */

void
clawt_lrg_spend_axis(gint64 max_micros, ClawtLrgSpendAxis *axis)
{
    static const gint64 mantissas[] = { 1, 2, 5 };
    gint64 power = 1;
    gint64 step = 0;
    guint i;

    g_return_if_fail(axis != NULL);

    memset(axis, 0, sizeof(*axis));

    if (max_micros <= 0)
        return;

    /*
     * The smallest round step that reaches the busiest day in at most
     * AXIS_MAX_STEPS: 1, 2, 5, 10, 20, 50 ... micro-dollars.  Walked
     * rather than taken from a logarithm, so every port lands on the
     * same step with no floating point in the way.
     */
    while (step == 0) {
        for (i = 0; i < G_N_ELEMENTS(mantissas); i++) {
            gint64 candidate = mantissas[i] * power;

            if (candidate * AXIS_MAX_STEPS >= max_micros) {
                step = candidate;
                break;
            }
        }
        power *= 10;
    }

    axis->step_micros = step;
    axis->n_ticks = (guint)((max_micros + step - 1) / step);
    axis->top_micros = step * axis->n_ticks;

    /* how high the busiest day reaches, half up, in thousandths */
    axis->scale = (guint)((max_micros * 2000 / axis->top_micros + 1) / 2);
}

gchar *
clawt_lrg_spend_tick_label(const ClawtLrgSpendAxis *axis, guint tick)
{
    g_return_val_if_fail(axis != NULL, NULL);

    return clawt_usage_format_cost(axis->step_micros * (gint64)tick);
}

guint
clawt_lrg_spend_tick_position(const ClawtLrgSpendAxis *axis, guint tick)
{
    g_return_val_if_fail(axis != NULL, 0);

    if (axis->n_ticks == 0)
        return 0;

    return (guint)((gint64)MIN(tick, axis->n_ticks) * 1000 / axis->n_ticks);
}

guint
clawt_lrg_spend_day_height(const ClawtLrgSpendAxis *axis, guint bar)
{
    g_return_val_if_fail(axis != NULL, 0);

    return (guint)(((guint64)bar * axis->scale * 2 / 1000 + 1) / 2);
}

guint
clawt_lrg_spend_label_stride(guint n_days, guint fit)
{
    if (n_days == 0 || fit == 0)
        return MAX(n_days, 1u);

    return MAX((n_days + fit - 1) / fit, 1u);
}

gboolean
clawt_lrg_spend_day_labelled(guint n_days, guint stride, guint index)
{
    if (index >= n_days || stride == 0)
        return FALSE;

    /* counted back from the newest: "today" is always named */
    return (n_days - 1 - index) % stride == 0;
}

GPtrArray *
clawt_lrg_spend_day_readout(JsonObject *trend, guint index)
{
    GPtrArray *lines = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_lrg_spend_line_free);
    JsonArray *series = array_member(trend, "series");
    JsonObject *day = object_at(array_member(trend, "days"), index);
    JsonArray *values;
    JsonArray *shares;
    gint64 turns;
    gint64 unpriced;
    const gchar *cost;
    GString *summary;
    guint i;

    if (day == NULL)
        return lines;

    line_add(lines, NULL, g_strdup(clawt_ipc_payload_string(day, "label")));

    turns = clawt_ipc_payload_int(day, "turns", 0);
    if (turns == 0) {
        line_add(lines, NULL, g_strdup("Nothing spent"));
        return lines;
    }

    /* ── the day: its cost, its turns, and the ones with no price ── */
    cost = clawt_ipc_payload_string(day, "cost");
    unpriced = clawt_ipc_payload_int(day, "unpriced_turns", 0);
    summary = g_string_new(cost != NULL ? cost : "");
    g_string_append_printf(summary, " \xc2\xb7 %" G_GINT64_FORMAT " turn%s",
                           turns, turns == 1 ? "" : "s");
    if (unpriced > 0)
        g_string_append_printf(summary, " \xc2\xb7 %" G_GINT64_FORMAT
                               " unpriced", unpriced);
    line_add(lines, NULL, g_string_free(summary, FALSE));

    /* one series is the total, already said */
    if (series == NULL || json_array_get_length(series) < 2)
        return lines;

    /* ── each series that spent that day, in the legend's order ── */
    values = array_member(day, "values");
    shares = array_member(day, "shares");

    for (i = 0; i < json_array_get_length(series); i++) {
        JsonObject *one = object_at(series, i);
        gint64 value = int_at(values, i);
        g_autofree gchar *money = NULL;

        if (one == NULL || value <= 0)
            continue;

        money = clawt_usage_format_cost(value);
        line_add(lines, clawt_ipc_payload_string(one, "color"),
                 g_strdup_printf("%s %s \xc2\xb7 %s",
                                 clawt_ipc_payload_string(one, "label"),
                                 money,
                                 string_at(shares, i) != NULL
                                     ? string_at(shares, i) : ""));
    }

    return lines;
}

const gchar *
clawt_lrg_spend_trend_caption(JsonObject *trend)
{
    const gchar *by = clawt_ipc_payload_string(trend, "by");

    if (g_strcmp0(by, "day,tag") == 0)
        return "Each day, by tag";

    if (g_strcmp0(by, "day,agent") == 0)
        return "Each day, by agent";

    return "Each day's total";
}

/* ── The tag sets ─────────────────────────────────────────────────── */

GPtrArray *
clawt_lrg_spend_set_columns(JsonObject *chart)
{
    GPtrArray *columns = g_ptr_array_new_with_free_func(g_free);
    JsonArray *rows = array_member(chart, "rows");
    guint i;

    for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
        const gchar *key = clawt_ipc_payload_string(object_at(rows, i), "key");

        /* untagged is the set with no dots; Other is no tag at all */
        if (key == NULL || *key == '\0' ||
            g_strcmp0(key, "untagged") == 0 ||
            g_strcmp0(key, CLAWT_USAGE_CHART_OTHER) == 0)
            continue;

        g_ptr_array_add(columns, g_strdup(key));
    }

    return columns;
}

gboolean
clawt_lrg_spend_set_has(JsonObject *set, const gchar *tag)
{
    JsonArray *tags = array_member(set, "tags");
    guint i;

    if (tag == NULL)
        return FALSE;

    for (i = 0; tags != NULL && i < json_array_get_length(tags); i++)
        if (g_strcmp0(string_at(tags, i), tag) == 0)
            return TRUE;

    return FALSE;
}

gchar *
clawt_lrg_spend_breakdown_title(const ClawtLrgSpend *spend)
{
    const gchar *agent;

    g_return_val_if_fail(spend != NULL, NULL);

    agent = clawt_lrg_spend_agent_filter(spend);

    if (agent == NULL)
        return g_strdup(clawt_usage_chart_view_label(spend->view));

    return g_strdup_printf("%s \xc2\xb7 %s",
                           clawt_usage_chart_view_label(spend->view), agent);
}
