/*
 * test-lrg-models-spend.c - The Spend page's state, frames and drawing maths
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Hermetic: no daemon, no display.  The replies are libclawt's own chart
 * fixtures (tests/fixtures/usage-chart/), so this checks the page against
 * the same documents the chart model is checked against: a tag reply with
 * an overlapping set, a day,tag trend with a day off between two busy
 * ones, and the plain day trend an older daemon is asked for instead.
 */

#include <clawtilla.h>

#include "../clients/lrg/lrg-spend-model.c"

/* ── Helpers ──────────────────────────────────────────────────────── */

static JsonNode *
fixture(const gchar *name)
{
    g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES,
                                              "usage-chart", name, NULL);
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GError) error = NULL;

    if (!json_parser_load_from_file(parser, path, &error))
        g_error("%s: %s", path, error->message);

    return json_node_copy(json_parser_get_root(parser));
}

static JsonNode *
parse(const gchar *text)
{
    g_autoptr(GError) error = NULL;
    JsonNode *node = json_from_string(text, &error);

    g_assert_no_error(error);
    g_assert_nonnull(node);
    return node;
}

/* The index of a day in the trend, by its date */
static guint
day_index(JsonObject *trend, const gchar *date)
{
    JsonArray *days = json_object_get_array_member(trend, "days");
    guint i;

    for (i = 0; i < json_array_get_length(days); i++)
        if (g_strcmp0(clawt_ipc_payload_string(
                          json_array_get_object_element(days, i), "key"),
                      date) == 0)
            return i;

    g_error("no day %s in the trend", date);
    return 0;
}

static const gchar *
line_text(GPtrArray *lines, guint i)
{
    return ((ClawtLrgSpendLine *)g_ptr_array_index(lines, i))->text;
}

static const gchar *
line_color(GPtrArray *lines, guint i)
{
    return ((ClawtLrgSpendLine *)g_ptr_array_index(lines, i))->color;
}

/* ── The question ─────────────────────────────────────────────────── */

static void
test_defaults_and_payloads(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();
    g_autoptr(JsonNode) breakdown = NULL;
    g_autoptr(JsonNode) trend = NULL;
    JsonObject *object;
    gint64 now = 1796299200;

    /* thirty days, Tags, nobody */
    g_assert_cmpstr(clawt_usage_chart_period_nth(spend->period), ==, "30d");
    g_assert_cmpstr(clawt_usage_chart_view_nth(spend->view), ==, "tags");
    g_assert_null(clawt_lrg_spend_agent_filter(spend));
    g_assert_true(clawt_lrg_spend_narrows(spend));

    breakdown = clawt_lrg_spend_breakdown_payload(spend, now);
    object = json_node_get_object(breakdown);
    g_assert_cmpstr(clawt_ipc_payload_string(object, "by"), ==, "tag");
    g_assert_cmpint(clawt_ipc_payload_int(object, "since", -1), ==,
                    clawt_usage_chart_period_since(spend->period, now));
    g_assert_false(json_object_has_member(object, "agent"));

    trend = clawt_lrg_spend_trend_payload(spend, now);
    g_assert_cmpstr(clawt_ipc_payload_string(json_node_get_object(trend), "by"),
                    ==, "day,tag");

    /* same period: nothing to read; All time is since 0 */
    g_assert_false(clawt_lrg_spend_set_period(spend, spend->period));
    g_assert_false(clawt_lrg_spend_set_period(spend, 99));
    g_assert_true(clawt_lrg_spend_set_period(
        spend, clawt_usage_chart_period_index("all")));
    g_clear_pointer(&breakdown, json_node_unref);
    breakdown = clawt_lrg_spend_breakdown_payload(spend, now);
    g_assert_cmpint(clawt_ipc_payload_int(json_node_get_object(breakdown),
                                          "since", -1), ==, 0);
}

static void
test_agent_filter(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();
    g_autoptr(JsonNode) payload = NULL;
    g_autofree gchar *title = NULL;

    /* Tags takes an agent: the frame carries it */
    g_assert_true(clawt_lrg_spend_set_agent(spend, "chief"));
    g_assert_false(clawt_lrg_spend_set_agent(spend, "chief"));
    payload = clawt_lrg_spend_breakdown_payload(spend, 1796299200);
    g_assert_cmpstr(clawt_ipc_payload_string(json_node_get_object(payload),
                                             "agent"), ==, "chief");
    title = clawt_lrg_spend_breakdown_title(spend);
    g_assert_cmpstr(title, ==, "Tags \xc2\xb7 chief");

    /* Models does not: the agent is kept but not sent */
    g_assert_true(clawt_lrg_spend_set_view(
        spend, clawt_usage_chart_view_index("models")));
    g_assert_false(clawt_lrg_spend_narrows(spend));
    g_assert_null(clawt_lrg_spend_agent_filter(spend));
    g_assert_false(clawt_lrg_spend_set_agent(spend, "worker"));
    g_assert_cmpstr(spend->agent, ==, "worker");
    g_clear_pointer(&payload, json_node_unref);
    payload = clawt_lrg_spend_breakdown_payload(spend, 1796299200);
    g_assert_false(json_object_has_member(json_node_get_object(payload),
                                          "agent"));
    g_clear_pointer(&title, g_free);
    title = clawt_lrg_spend_breakdown_title(spend);
    g_assert_cmpstr(title, ==, "Models");

    /* back on Agents x tags it applies again; "" is everybody */
    g_assert_true(clawt_lrg_spend_set_view(
        spend, clawt_usage_chart_view_index("agent-tags")));
    g_assert_cmpstr(clawt_lrg_spend_agent_filter(spend), ==, "worker");
    g_assert_true(clawt_lrg_spend_set_agent(spend, ""));
    g_assert_null(clawt_lrg_spend_agent_filter(spend));
}

static void
test_trend_refusal(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();
    g_autoptr(GError) refused = g_error_new_literal(
        CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT, "usage.ledger groups by ...");
    g_autoptr(GError) other = g_error_new_literal(CLAWT_ERROR,
                                                  CLAWT_ERROR_FAILED, "no");

    /* another failure is a failure */
    g_assert_false(clawt_lrg_spend_trend_refused(spend, other));
    g_assert_false(clawt_lrg_spend_trend_refused(spend, NULL));
    g_assert_cmpstr(clawt_lrg_spend_trend_by(spend), ==, "day,tag");

    /* an older daemon: ask by day, once */
    g_assert_true(clawt_lrg_spend_trend_refused(spend, refused));
    g_assert_cmpstr(clawt_lrg_spend_trend_by(spend), ==, "day");
    g_assert_false(clawt_lrg_spend_trend_refused(spend, refused));

    /* a view whose trend is "day" anyway never falls back */
    clawt_lrg_spend_forget_refusal(spend);
    g_assert_cmpstr(clawt_lrg_spend_trend_by(spend), ==, "day,tag");
    clawt_lrg_spend_set_view(spend, clawt_usage_chart_view_index("models"));
    g_assert_cmpstr(clawt_lrg_spend_trend_by(spend), ==, "day");
    g_assert_false(clawt_lrg_spend_trend_refused(spend, refused));
}

/* ── The answer ───────────────────────────────────────────────────── */

static void
test_tag_chart_and_sets(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();
    g_autoptr(JsonNode) breakdown = fixture("reply-tag.json");
    g_autoptr(JsonNode) trend = fixture("reply-day-tag.json");
    g_autoptr(GPtrArray) columns = NULL;
    JsonObject *chart;
    JsonArray *sets;

    g_assert_null(clawt_lrg_spend_chart(spend));
    g_assert_true(clawt_lrg_spend_is_empty(spend));

    clawt_lrg_spend_take(spend, breakdown, trend, NULL);
    chart = clawt_lrg_spend_chart(spend);
    g_assert_nonnull(chart);
    g_assert_false(clawt_lrg_spend_is_empty(spend));
    g_assert_cmpstr(clawt_ipc_payload_string(chart, "by"), ==, "tag");
    g_assert_cmpstr(clawt_lrg_spend_trend_caption(
                        json_object_get_object_member(chart, "trend")),
                    ==, "Each day, by tag");

    /* the matrix's columns: the tags, most expensive first, no untagged */
    columns = clawt_lrg_spend_set_columns(chart);
    g_assert_cmpuint(columns->len, ==, 4);
    g_assert_cmpstr(g_ptr_array_index(columns, 0), ==, "feature");
    g_assert_cmpstr(g_ptr_array_index(columns, 1), ==, "fix");
    g_assert_cmpstr(g_ptr_array_index(columns, 2), ==, "verification");
    g_assert_cmpstr(g_ptr_array_index(columns, 3), ==, "review");

    /* fix+verification has two dots; untagged has none */
    sets = json_object_get_array_member(chart, "sets");
    g_assert_cmpuint(json_array_get_length(sets), ==, 5);
    g_assert_true(clawt_lrg_spend_set_has(
        json_array_get_object_element(sets, 1), "fix"));
    g_assert_true(clawt_lrg_spend_set_has(
        json_array_get_object_element(sets, 1), "verification"));
    g_assert_false(clawt_lrg_spend_set_has(
        json_array_get_object_element(sets, 1), "feature"));
    g_assert_false(clawt_lrg_spend_set_has(
        json_array_get_object_element(sets, 4), "fix"));
    g_assert_false(clawt_lrg_spend_set_has(NULL, "fix"));

    /* taking the same nodes again keeps them alive */
    clawt_lrg_spend_take(spend, spend->breakdown, spend->trend, NULL);
    g_assert_nonnull(clawt_lrg_spend_chart(spend));

    /* no breakdown, no chart */
    clawt_lrg_spend_take(spend, NULL, NULL, NULL);
    g_assert_null(clawt_lrg_spend_chart(spend));
}

static void
test_readout(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();
    g_autoptr(JsonNode) breakdown = fixture("reply-tag.json");
    g_autoptr(JsonNode) trend = fixture("reply-day-tag.json");
    g_autoptr(GPtrArray) busy = NULL;
    g_autoptr(GPtrArray) later = NULL;
    g_autoptr(GPtrArray) quiet = NULL;
    g_autoptr(GPtrArray) beyond = NULL;
    JsonObject *chart_trend;

    clawt_lrg_spend_take(spend, breakdown, trend, NULL);
    chart_trend = json_object_get_object_member(clawt_lrg_spend_chart(spend),
                                                "trend");

    /* Dec 1: the day, then each tag that spent, in its colour */
    busy = clawt_lrg_spend_day_readout(chart_trend,
                                       day_index(chart_trend, "2026-12-01"));
    g_assert_cmpuint(busy->len, ==, 6);
    g_assert_cmpstr(line_text(busy, 0), ==, "Dec 1");
    g_assert_cmpstr(line_text(busy, 1), ==, "$3.50 \xc2\xb7 3 turns");
    g_assert_null(line_color(busy, 1));
    g_assert_cmpstr(line_text(busy, 2), ==, "feature $2.00 \xc2\xb7 57%");
    g_assert_cmpstr(line_color(busy, 2), ==, clawt_usage_tag_color("feature"));
    g_assert_cmpstr(line_text(busy, 5), ==, "untagged $0.50 \xc2\xb7 14%");

    /* Dec 3 had an unpriced turn, and says so */
    later = clawt_lrg_spend_day_readout(chart_trend,
                                        day_index(chart_trend, "2026-12-03"));
    g_assert_cmpstr(line_text(later, 1), ==,
                    "$0.65 \xc2\xb7 3 turns \xc2\xb7 1 unpriced");
    g_assert_cmpuint(later->len, ==, 4);
    g_assert_cmpstr(line_text(later, 2), ==, "fix $0.25 \xc2\xb7 38%");
    g_assert_cmpstr(line_text(later, 3), ==, "review $0.40 \xc2\xb7 62%");

    /* Dec 2 ran nothing */
    quiet = clawt_lrg_spend_day_readout(chart_trend,
                                        day_index(chart_trend, "2026-12-02"));
    g_assert_cmpuint(quiet->len, ==, 2);
    g_assert_cmpstr(line_text(quiet, 0), ==, "Dec 2");
    g_assert_cmpstr(line_text(quiet, 1), ==, "Nothing spent");

    beyond = clawt_lrg_spend_day_readout(chart_trend, 100000);
    g_assert_cmpuint(beyond->len, ==, 0);
}

static void
test_day_fallback_chart(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();
    g_autoptr(JsonNode) breakdown = fixture("reply-tag.json");
    g_autoptr(JsonNode) trend = fixture("reply-day.json");
    g_autoptr(GPtrArray) lines = NULL;
    JsonObject *chart_trend;

    /* what an older daemon is drawn from: the total alone */
    clawt_lrg_spend_take(spend, breakdown, trend, NULL);
    chart_trend = json_object_get_object_member(clawt_lrg_spend_chart(spend),
                                                "trend");
    g_assert_cmpstr(clawt_lrg_spend_trend_caption(chart_trend), ==,
                    "Each day's total");
    g_assert_cmpstr(clawt_lrg_spend_trend_caption(NULL), ==,
                    "Each day's total");

    lines = clawt_lrg_spend_day_readout(chart_trend,
                                        day_index(chart_trend, "2026-12-01"));
    g_assert_cmpuint(lines->len, ==, 2);
}

static void
test_empty(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();
    g_autoptr(JsonNode) nothing = parse(
        "{\"by\": \"tag\", \"since\": 0, \"now\": 1796299200,"
        " \"groups\": [], \"tags\": [],"
        " \"total\": {\"turns\": 0, \"unpriced_turns\": 0,"
        "  \"input_tokens\": 0, \"output_tokens\": 0, \"cost_micros\": 0},"
        " \"media\": {\"micro_usd\": 0, \"unpriced_credits\": 0,"
        "  \"calls\": 0}}");
    g_autoptr(JsonNode) media_only = parse(
        "{\"by\": \"tag\", \"groups\": [],"
        " \"total\": {\"turns\": 0, \"cost_micros\": 0},"
        " \"media\": {\"micro_usd\": 50000, \"calls\": 1}}");

    clawt_lrg_spend_take(spend, nothing, NULL, NULL);
    g_assert_nonnull(clawt_lrg_spend_chart(spend));
    g_assert_true(clawt_lrg_spend_is_empty(spend));

    /* a picture is spending even with no turn */
    clawt_lrg_spend_take(spend, media_only, NULL, NULL);
    g_assert_false(clawt_lrg_spend_is_empty(spend));
}

/* ── Clicks ───────────────────────────────────────────────────────── */

static void
test_clicks(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();

    /* Tags: light a tag, put it out */
    g_assert_true(clawt_lrg_spend_row_clickable(spend));
    g_assert_cmpint(clawt_lrg_spend_click(spend, "fix"), ==,
                    CLAWT_LRG_SPEND_CLICK_REDRAW);
    g_assert_true(clawt_lrg_spend_dimmed(spend, "feature"));
    g_assert_false(clawt_lrg_spend_dimmed(spend, "fix"));
    g_assert_cmpint(clawt_lrg_spend_click(spend, "fix"), ==,
                    CLAWT_LRG_SPEND_CLICK_REDRAW);
    g_assert_false(clawt_lrg_spend_dimmed(spend, "feature"));

    /* Other is a sum: nothing to light */
    g_assert_cmpint(clawt_lrg_spend_click(spend, CLAWT_USAGE_CHART_OTHER), ==,
                    CLAWT_LRG_SPEND_CLICK_NONE);
    g_assert_cmpint(clawt_lrg_spend_click(spend, NULL), ==,
                    CLAWT_LRG_SPEND_CLICK_NONE);

    /* a lit tag does not survive a change of view */
    clawt_lrg_spend_click(spend, "fix");
    clawt_lrg_spend_set_view(spend, clawt_usage_chart_view_index("agents"));
    g_assert_null(spend->highlight);

    /* Agents: that agent's tags */
    g_assert_cmpint(clawt_lrg_spend_click(spend, "chief"), ==,
                    CLAWT_LRG_SPEND_CLICK_READ);
    g_assert_cmpstr(clawt_usage_chart_view_nth(spend->view), ==, "agent-tags");
    g_assert_cmpstr(clawt_lrg_spend_agent_filter(spend), ==, "chief");

    /* Agents x tags: the same agent again widens; another narrows */
    g_assert_cmpint(clawt_lrg_spend_click(spend, "chief"), ==,
                    CLAWT_LRG_SPEND_CLICK_READ);
    g_assert_null(clawt_lrg_spend_agent_filter(spend));
    g_assert_cmpint(clawt_lrg_spend_click(spend, "worker"), ==,
                    CLAWT_LRG_SPEND_CLICK_READ);
    g_assert_cmpstr(clawt_lrg_spend_agent_filter(spend), ==, "worker");

    /* Models and Origins: a row is only a row */
    clawt_lrg_spend_set_view(spend, clawt_usage_chart_view_index("origins"));
    g_assert_false(clawt_lrg_spend_row_clickable(spend));
    g_assert_cmpint(clawt_lrg_spend_click(spend, "routine:brief"), ==,
                    CLAWT_LRG_SPEND_CLICK_NONE);
}

/* ── Drawing the trend ────────────────────────────────────────────── */

static void
test_axis(void)
{
    ClawtLrgSpendAxis axis;
    g_autofree gchar *zero = NULL;
    g_autofree gchar *top = NULL;

    /* $3.50 at most: four $1 steps, the busiest day 7/8 of the way up */
    clawt_lrg_spend_axis(3500000, &axis);
    g_assert_cmpint(axis.step_micros, ==, 1000000);
    g_assert_cmpuint(axis.n_ticks, ==, 4);
    g_assert_cmpint(axis.top_micros, ==, 4000000);
    g_assert_cmpuint(axis.scale, ==, 875);
    zero = clawt_lrg_spend_tick_label(&axis, 0);
    top = clawt_lrg_spend_tick_label(&axis, 4);
    g_assert_cmpstr(zero, ==, "$0.00");
    g_assert_cmpstr(top, ==, "$4.00");
    g_assert_cmpuint(clawt_lrg_spend_tick_position(&axis, 2), ==, 500);
    g_assert_cmpuint(clawt_lrg_spend_tick_position(&axis, 9), ==, 1000);
    g_assert_cmpuint(clawt_lrg_spend_day_height(&axis, 1000), ==, 875);
    g_assert_cmpuint(clawt_lrg_spend_day_height(&axis, 186), ==, 163);

    /* exactly on a step: no empty headroom */
    clawt_lrg_spend_axis(2000000, &axis);
    g_assert_cmpint(axis.step_micros, ==, 500000);
    g_assert_cmpuint(axis.n_ticks, ==, 4);
    g_assert_cmpuint(axis.scale, ==, 1000);

    /* a fraction of a cent: 2 then 5 micro-steps work too */
    clawt_lrg_spend_axis(7, &axis);
    g_assert_cmpint(axis.step_micros, ==, 2);
    g_assert_cmpuint(axis.n_ticks, ==, 4);
    g_assert_cmpint(axis.top_micros, ==, 8);

    /* nothing spent: an axis of nothing */
    clawt_lrg_spend_axis(0, &axis);
    g_assert_cmpint(axis.top_micros, ==, 0);
    g_assert_cmpuint(axis.n_ticks, ==, 0);
    g_assert_cmpuint(axis.scale, ==, 0);
    g_assert_cmpuint(clawt_lrg_spend_tick_position(&axis, 1), ==, 0);
    g_assert_cmpuint(clawt_lrg_spend_day_height(&axis, 1000), ==, 0);
}

static void
test_labels(void)
{
    /* all fit: every day */
    g_assert_cmpuint(clawt_lrg_spend_label_stride(7, 10), ==, 1);
    g_assert_cmpuint(clawt_lrg_spend_label_stride(30, 10), ==, 3);
    g_assert_cmpuint(clawt_lrg_spend_label_stride(90, 7), ==, 13);
    g_assert_cmpuint(clawt_lrg_spend_label_stride(5, 0), ==, 5);

    /* counted back from the newest, which is always named */
    g_assert_true(clawt_lrg_spend_day_labelled(30, 3, 29));
    g_assert_false(clawt_lrg_spend_day_labelled(30, 3, 28));
    g_assert_true(clawt_lrg_spend_day_labelled(30, 3, 26));
    g_assert_true(clawt_lrg_spend_day_labelled(30, 3, 2));
    g_assert_false(clawt_lrg_spend_day_labelled(30, 3, 0));
    g_assert_false(clawt_lrg_spend_day_labelled(30, 3, 30));
}

/* ── The agents ───────────────────────────────────────────────────── */

static void
test_agents(void)
{
    g_autoptr(JsonNode) list = parse(
        "{\"agents\": ["
        " {\"id\": \"chief\", \"name\": \"Chief\", \"color\": \"#000000\","
        "  \"color_resolved\": \"#3584e4\"},"
        " {\"id\": \"worker\", \"color\": \"#c64600\"},"
        " {\"id\": \"\"},"
        " {\"name\": \"no id\"}"
        "]}");
    g_autoptr(JsonObject) colors = clawt_lrg_spend_agent_colors_new(list);
    g_autoptr(JsonObject) none = clawt_lrg_spend_agent_colors_new(NULL);
    g_auto(GStrv) ids = NULL;
    g_auto(GStrv) labels = NULL;

    /* the resolved colour first, the configured one from an older daemon */
    g_assert_cmpstr(json_object_get_string_member(colors, "chief"), ==,
                    "#3584e4");
    g_assert_cmpstr(json_object_get_string_member(colors, "worker"), ==,
                    "#c64600");
    g_assert_cmpuint(json_object_get_size(colors), ==, 2);
    g_assert_cmpuint(json_object_get_size(none), ==, 0);

    clawt_lrg_spend_agent_choices(list, &ids, &labels);
    g_assert_cmpuint(g_strv_length(ids), ==, 3);
    g_assert_cmpstr(ids[0], ==, "");
    g_assert_cmpstr(labels[0], ==, "All agents");
    g_assert_cmpstr(ids[1], ==, "chief");
    g_assert_cmpstr(labels[1], ==, "Chief");
    g_assert_cmpstr(labels[2], ==, "worker");
}

static void
test_agent_tag_chart(void)
{
    g_autoptr(ClawtLrgSpend) spend = clawt_lrg_spend_new();
    g_autoptr(JsonNode) breakdown = fixture("reply-agent-tag.json");
    g_autoptr(JsonNode) trend = fixture("reply-day.json");
    g_autoptr(JsonObject) colors = json_object_new();
    JsonObject *chart;
    JsonObject *chief;

    clawt_lrg_spend_set_view(spend, clawt_usage_chart_view_index("agent-tags"));
    json_object_set_string_member(colors, "chief", "#123456");

    /* the agent's face colour is the bar's; a rebuild picks up a change */
    clawt_lrg_spend_take(spend, breakdown, trend, colors);
    chart = clawt_lrg_spend_chart(spend);
    chief = json_array_get_object_element(
        json_object_get_array_member(chart, "agents"), 0);
    g_assert_cmpstr(clawt_ipc_payload_string(chief, "key"), ==, "chief");
    g_assert_cmpstr(clawt_ipc_payload_string(chief, "color"), ==, "#123456");
    g_assert_true(json_object_has_member(chart, "legend"));

    json_object_set_string_member(colors, "chief", "#654321");
    clawt_lrg_spend_rebuild(spend, colors);
    chief = json_array_get_object_element(
        json_object_get_array_member(clawt_lrg_spend_chart(spend), "agents"), 0);
    g_assert_cmpstr(clawt_ipc_payload_string(chief, "color"), ==, "#654321");
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/lrg-spend/defaults-and-payloads",
                    test_defaults_and_payloads);
    g_test_add_func("/lrg-spend/agent-filter", test_agent_filter);
    g_test_add_func("/lrg-spend/trend-refusal", test_trend_refusal);
    g_test_add_func("/lrg-spend/tag-chart-and-sets", test_tag_chart_and_sets);
    g_test_add_func("/lrg-spend/readout", test_readout);
    g_test_add_func("/lrg-spend/day-fallback-chart", test_day_fallback_chart);
    g_test_add_func("/lrg-spend/empty", test_empty);
    g_test_add_func("/lrg-spend/clicks", test_clicks);
    g_test_add_func("/lrg-spend/axis", test_axis);
    g_test_add_func("/lrg-spend/labels", test_labels);
    g_test_add_func("/lrg-spend/agents", test_agents);
    g_test_add_func("/lrg-spend/agent-tag-chart", test_agent_tag_chart);

    return g_test_run();
}
