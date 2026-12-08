/*
 * test-usage-chart.c - The Spend page's charts, as every client draws them
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Written to be copied.  Four clients draw the Spend page -- GTK, web,
 * lrg, and the Android client, which ports clawt-usage-chart.c to Kotlin
 * -- and every port runs these same cases: the inputs are the JSON
 * files under tests/fixtures/usage-chart/ (`reply-*.json`, each a
 * `usage.ledger` reply), the whole expected models are the
 * `expected-*.json` beside them, and every number and string checked
 * here is spelled out, so a port needs nothing from this file but the
 * values.
 *
 * The clock is UTC (TZ=UTC is set before anything reads it): days are
 * local dates, and a test whose dates moved with the machine it ran on
 * would pass in one city and fail in another.
 *
 * The replies are six turns over Dec 1 and Dec 3, 2026, every one
 * 100 tokens in and 10 out:
 *
 *   Dec 1  worker    fix+verification             $1.00
 *          chief     feature                      $2.00
 *          chief     untagged (channel:matrix)    $0.50
 *   Dec 3  worker    fix                          $0.25
 *          chief     feature                      unpriced
 *          reviewer  review (trigger:forge-pr-7)  $0.40
 *
 * $4.15 in all, one turn unpriced; the window runs from Nov 27 00:00 to
 * Dec 3 12:00 (`since` 1795737600, `now` 1796299200), a seven-day
 * period, so the trend has five empty days.  The tag reply also carries
 * $0.12 of paid media over 3 calls with 40 Meshy credits unpriced.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"

/* ── Helpers ─────────────────────────────────────────────────────── */

/* A fixture under tests/fixtures/usage-chart/, parsed; owned by @parser */
static JsonNode *
fixture(
	const gchar *name,
	JsonParser  *parser
){
	g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES,
						  "usage-chart", name, NULL);
	g_autoptr(GError) error = NULL;

	if (!json_parser_load_from_file(parser, path, &error))
		g_error("%s: %s", path, error->message);

	return json_parser_get_root(parser);
}

static JsonObject *
reply_named(
	const gchar *name,
	JsonParser  *parser
){
	return json_node_get_object(fixture(name, parser));
}

/* Fails with both documents printed, so a port can diff them */
static void
expect_json(
	const gchar *given,
	const gchar *expected_file,
	JsonNode    *got
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode *expected = fixture(expected_file, parser);

	if (!json_node_equal(expected, got)) {
		g_autofree gchar *want = json_to_string(expected, TRUE);
		g_autofree gchar *have = json_to_string(got, TRUE);

		g_error("given %s, should equal %s:\nexpected:\n%s\ngot:\n%s", given,
			expected_file, want, have);
	}
}

static JsonObject *
element(
	JsonNode *array,
	guint     i
){
	return json_array_get_object_element(json_node_get_array(array), i);
}

static const gchar *
str(
	JsonObject  *object,
	const gchar *name
){
	return json_object_get_string_member(object, name);
}

static gint64
num(
	JsonObject  *object,
	const gchar *name
){
	return json_object_get_int_member(object, name);
}

/* ── Colours ─────────────────────────────────────────────────────── */

/*
 * The default cost.tags in order take the fixed palette; any other name
 * the hashed one, by 32-bit FNV-1a modulo 8 -- "design" hashes to
 * 4214343119, slot 7; "docs" to 686503122, slot 2.
 */
static void
test_tag_colors(void)
{
	g_assert_cmpstr(clawt_usage_tag_color("feature"), ==, "#4e79a7");
	g_assert_cmpstr(clawt_usage_tag_color("fix"), ==, "#e15759");
	g_assert_cmpstr(clawt_usage_tag_color("verification"), ==, "#f28e2b");
	g_assert_cmpstr(clawt_usage_tag_color("review"), ==, "#b07aa1");
	g_assert_cmpstr(clawt_usage_tag_color("ops"), ==, "#76b7b2");
	g_assert_cmpstr(clawt_usage_tag_color("research"), ==, "#59a14f");
	g_assert_cmpstr(clawt_usage_tag_color("chat"), ==, "#edc948");
	g_assert_cmpstr(clawt_usage_tag_color("routine"), ==, "#ff9da7");

	/* the greys: nobody classified it, and the folded rest */
	g_assert_cmpstr(clawt_usage_tag_color("untagged"), ==, "#8b9099");
	g_assert_cmpstr(clawt_usage_tag_color(NULL), ==, "#8b9099");
	g_assert_cmpstr(clawt_usage_tag_color(""), ==, "#8b9099");
	g_assert_cmpstr(clawt_usage_tag_color(CLAWT_USAGE_CHART_OTHER), ==,
			"#c7cbd1");
	g_assert_cmpstr(CLAWT_USAGE_CHART_OTHER, ==, "(other)");
	g_assert_cmpstr(CLAWT_USAGE_CHART_TOTAL, ==, "(total)");

	/* a tag of the operator's own: stable, from the second palette */
	g_assert_cmpstr(clawt_usage_tag_color("design"), ==, "#7d6b5d");
	g_assert_cmpstr(clawt_usage_tag_color("docs"), ==, "#3f9d8c");
	g_assert_cmpstr(clawt_usage_tag_color("design"), ==,
			clawt_usage_tag_color("design"));
}

static void
test_series_colors(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *faces = NULL;

	g_assert_true(json_parser_load_from_data(parser,
		"{\"chief\":\"#112233\",\"worker\":\"not a colour\"}", -1, NULL));
	faces = json_node_get_object(json_parser_get_root(parser));

	/* a tag is its tag colour, whatever else could be passed */
	g_assert_cmpstr(clawt_usage_chart_color("tag", "fix", faces), ==, "#e15759");

	/* an agent is the face the client paints, else its derived face */
	g_assert_cmpstr(clawt_usage_chart_color("agent", "chief", faces), ==,
			"#112233");
	g_assert_cmpstr(clawt_usage_chart_color("agent", "worker", faces), ==,
			clawt_avatar_color("worker", NULL, NULL));
	g_assert_cmpstr(clawt_usage_chart_color("agent", "chief", NULL), ==,
			clawt_avatar_color("chief", NULL, NULL));
	g_assert_cmpstr(clawt_avatar_color("chief", NULL, NULL), ==, "#3584e4");
	g_assert_cmpstr(clawt_avatar_color("worker", NULL, NULL), ==, "#c64600");
	g_assert_cmpstr(clawt_avatar_color("reviewer", NULL, NULL), ==, "#5e5c64");

	/* a model or an origin: the hashed palette */
	g_assert_cmpstr(clawt_usage_chart_color("model", "opus", NULL), ==,
			"#3f9d8c");
	g_assert_cmpstr(clawt_usage_chart_color("model", "sonnet", NULL), ==,
			"#5c8a3a");
	g_assert_cmpstr(clawt_usage_chart_color("origin", "operator", NULL), ==,
			"#d1557d");

	/* a day is the total; the reserved keys are theirs everywhere */
	g_assert_cmpstr(clawt_usage_chart_color("day", "2026-12-01", NULL), ==,
			"#5e81ac");
	g_assert_cmpstr(clawt_usage_chart_color("agent", CLAWT_USAGE_CHART_TOTAL,
						NULL), ==, "#5e81ac");
	g_assert_cmpstr(clawt_usage_chart_color("agent", CLAWT_USAGE_CHART_OTHER,
						NULL), ==, "#c7cbd1");
	g_assert_cmpstr(clawt_usage_chart_color("origin", "untagged", NULL), ==,
			"#8b9099");
}

/* ── Periods and views ───────────────────────────────────────────── */

/* 2026-12-08 15:30:00 UTC */
#define NOW (G_GINT64_CONSTANT(1796743800))

static void
test_periods(void)
{
	static const struct {
		const gchar *nick;
		const gchar *label;
		guint        days;
		gint64       since;
	} expected[] = {
		{ "today", "Today",    1,  G_GINT64_CONSTANT(1796688000) }, /* Dec 8 */
		{ "7d",    "7 days",   7,  G_GINT64_CONSTANT(1796169600) }, /* Dec 2 */
		{ "30d",   "30 days",  30, G_GINT64_CONSTANT(1794182400) }, /* Nov 9 */
		{ "90d",   "90 days",  90, G_GINT64_CONSTANT(1788998400) }, /* Sep 10 */
		{ "all",   "All time", 0,  0 }
	};
	guint i;

	g_assert_cmpuint(clawt_usage_chart_period_count(), ==,
			 G_N_ELEMENTS(expected));

	for (i = 0; i < G_N_ELEMENTS(expected); i++) {
		g_assert_cmpstr(clawt_usage_chart_period_nth(i), ==, expected[i].nick);
		g_assert_cmpstr(clawt_usage_chart_period_label(i), ==,
				expected[i].label);
		g_assert_cmpuint(clawt_usage_chart_period_days(i), ==,
				 expected[i].days);
		g_assert_cmpint(clawt_usage_chart_period_since(i, NOW), ==,
				expected[i].since);
		g_assert_cmpuint(clawt_usage_chart_period_index(expected[i].nick), ==,
				 i);
	}

	/* 30 days to start with, and for a nick this build does not know */
	g_assert_cmpuint(clawt_usage_chart_period_default(), ==, 2);
	g_assert_cmpuint(clawt_usage_chart_period_index("1y"), ==, 2);
	g_assert_cmpuint(clawt_usage_chart_period_index(NULL), ==, 2);
	g_assert_cmpint(clawt_usage_chart_period_since(99, NOW), ==, 0);
}

static void
test_views(void)
{
	static const gchar *const expected[][4] = {
		{ "tags",       "Tags",                 "tag",       "day,tag" },
		{ "agents",     "Agents",               "agent",     "day,agent" },
		{ "agent-tags", "Agents \xc3\x97 tags", "agent,tag", "day" },
		{ "models",     "Models",               "model",     "day" },
		{ "origins",    "Origins",              "origin",    "day" }
	};
	guint i;

	g_assert_cmpuint(clawt_usage_chart_view_count(), ==, G_N_ELEMENTS(expected));

	for (i = 0; i < G_N_ELEMENTS(expected); i++) {
		g_assert_cmpstr(clawt_usage_chart_view_nth(i), ==, expected[i][0]);
		g_assert_cmpstr(clawt_usage_chart_view_label(i), ==, expected[i][1]);
		g_assert_cmpstr(clawt_usage_chart_view_by(i), ==, expected[i][2]);
		g_assert_cmpstr(clawt_usage_chart_view_trend_by(i), ==, expected[i][3]);
		g_assert_cmpuint(clawt_usage_chart_view_index(expected[i][0]), ==, i);

		/* every grouping a view asks for is one the daemon answers */
		g_assert_true(clawt_usage_ledger_by_is_known(expected[i][2]));
		g_assert_true(clawt_usage_ledger_by_is_known(expected[i][3]));
	}

	g_assert_cmpuint(clawt_usage_chart_view_index("bogus"), ==, 0);
}

/* ── Words ───────────────────────────────────────────────────────── */

static void
test_day_labels(void)
{
	static const gchar *const cases[][2] = {
		{ "2026-12-02", "Dec 2" },
		{ "2026-01-31", "Jan 31" },
		{ "2024-02-29", "Feb 29" },
		{ "2026-02-30", "2026-02-30" },	/* not a date: as given */
		{ "(unknown)",  "(unknown)" },
		{ "2026-12-2",  "2026-12-2" },
		{ "",           "" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *label = clawt_usage_chart_day_label(cases[i][0]);

		g_assert_cmpstr(label, ==, cases[i][1]);
	}

	{
		g_autofree gchar *label = clawt_usage_chart_day_label(NULL);

		g_assert_cmpstr(label, ==, "");
	}
}

/*
 * The share label is the Fleet page's, clawt_usage_share_label():
 * rounded half up to a whole percent, "<1%" for a sliver that rounds to
 * nothing, "0%" for nothing or a whole of nothing, never above 100%.
 */
static void
test_share_labels(void)
{
	static const struct {
		gint64       part;
		gint64       whole;
		const gchar *label;
	} cases[] = {
		{ 500000,  4150000, "12%" },	/* 12.05 */
		{ 400000,  4150000, "10%" },	/* 9.64 */
		{ 250000,  4150000, "6%" },	/* 6.02 */
		{ 400000,  650000,  "62%" },	/* 61.54 */
		{ 250000,  650000,  "38%" },	/* 38.46 */
		{ 1,       200,     "1%" },	/* 0.5, half up */
		{ 1,       201,     "<1%" },	/* 0.497 */
		{ 0,       100,     "0%" },
		{ 5,       0,       "0%" },
		{ 100,     100,     "100%" },
		{ 999,     1000,    "100%" }	/* 99.9 rounds up */
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *label = clawt_usage_share_label(cases[i].part,
								  cases[i].whole);

		g_assert_cmpstr(label, ==, cases[i].label);
	}
}

/* ── Fold ────────────────────────────────────────────────────────── */

/* @n rows "r1".."rn", costing n, n-1, .. 1 hundred micro-dollars */
static JsonArray *
numbered_rows(
	guint n
){
	JsonArray *rows = json_array_new();
	guint i;

	for (i = 1; i <= n; i++) {
		JsonObject *row = json_object_new();
		g_autofree gchar *key = g_strdup_printf("r%u", i);

		json_object_set_string_member(row, "key", key);
		json_object_set_int_member(row, "turns", 2);
		json_object_set_int_member(row, "unpriced_turns", i == n ? 1 : 0);
		json_object_set_int_member(row, "input_tokens", 10);
		json_object_set_int_member(row, "output_tokens", 1);
		json_object_set_int_member(row, "cost_micros", (gint64)(n - i + 1) * 100);
		json_array_add_object_element(rows, row);
	}

	return rows;
}

static void
test_fold(void)
{
	g_autoptr(JsonArray) ten = numbered_rows(10);
	g_autoptr(JsonArray) nine = numbered_rows(9);
	g_autoptr(JsonArray) eight = numbered_rows(8);
	g_autoptr(JsonNode) folded_ten = clawt_usage_chart_fold(ten, 8);
	g_autoptr(JsonNode) folded_nine = clawt_usage_chart_fold(nine, 8);
	g_autoptr(JsonNode) folded_eight = clawt_usage_chart_fold(eight, 8);
	g_autoptr(JsonNode) folded_none = clawt_usage_chart_fold(NULL, 8);
	g_autofree gchar *other = NULL;

	g_assert_cmpuint(CLAWT_USAGE_CHART_SERIES_MAX, ==, 8);

	/* ten: r1..r8 as they were, and r9 + r10 as Other */
	g_assert_cmpuint(json_array_get_length(json_node_get_array(folded_ten)),
			 ==, 9);
	g_assert_cmpstr(str(element(folded_ten, 0), "key"), ==, "r1");
	g_assert_cmpint(num(element(folded_ten, 0), "cost_micros"), ==, 1000);
	g_assert_cmpstr(str(element(folded_ten, 7), "key"), ==, "r8");
	other = json_to_string(json_array_get_element(
		json_node_get_array(folded_ten), 8), FALSE);
	g_assert_cmpstr(other, ==,
			"{\"key\":\"(other)\",\"turns\":4,\"unpriced_turns\":1,"
			"\"input_tokens\":20,\"output_tokens\":2,\"cost_micros\":300}");

	/* nine: still at most eight named, so an Other of one */
	g_assert_cmpuint(json_array_get_length(json_node_get_array(folded_nine)),
			 ==, 9);
	g_assert_cmpstr(str(element(folded_nine, 8), "key"), ==, "(other)");
	g_assert_cmpint(num(element(folded_nine, 8), "cost_micros"), ==, 100);

	/* eight, and nothing: unchanged */
	g_assert_cmpuint(json_array_get_length(json_node_get_array(folded_eight)),
			 ==, 8);
	g_assert_cmpstr(str(element(folded_eight, 7), "key"), ==, "r8");
	g_assert_cmpuint(json_array_get_length(json_node_get_array(folded_none)),
			 ==, 0);
}

/* ── The pieces ──────────────────────────────────────────────────── */

static void
test_cards(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonParser) model_parser = json_parser_new();
	g_autoptr(JsonParser) empty_parser = json_parser_new();
	g_autoptr(JsonNode) tag_cards = clawt_usage_chart_cards(
		reply_named("reply-tag.json", parser));
	g_autoptr(JsonNode) model_cards = clawt_usage_chart_cards(
		reply_named("reply-model.json", model_parser));
	g_autoptr(JsonNode) empty_cards = NULL;
	g_autofree gchar *tag_text = json_to_string(tag_cards, FALSE);
	g_autofree gchar *model_text = json_to_string(model_cards, FALSE);
	g_autofree gchar *empty_text = NULL;

	/* Tags: the five, media because it had calls, untagged's share */
	g_assert_cmpstr(tag_text, ==,
		"[{\"key\":\"total\",\"label\":\"Total spend\",\"value\":\"$4.15\"},"
		"{\"key\":\"turns\",\"label\":\"Turns\",\"value\":\"6\"},"
		"{\"key\":\"unpriced\",\"label\":\"Unpriced\",\"value\":\"1\","
		"\"detail\":\"1 turn with no price\"},"
		"{\"key\":\"media\",\"label\":\"Media\",\"value\":\"$0.12\","
		"\"detail\":\"3 calls \xc2\xb7 40 credits unpriced\"},"
		"{\"key\":\"untagged\",\"label\":\"Untagged\",\"value\":\"12%\","
		"\"detail\":\"$0.50 of $4.15\"}]");

	/* Models: no media calls, and no untagged card off the Tags view */
	g_assert_cmpstr(model_text, ==,
		"[{\"key\":\"total\",\"label\":\"Total spend\",\"value\":\"$4.15\"},"
		"{\"key\":\"turns\",\"label\":\"Turns\",\"value\":\"6\"},"
		"{\"key\":\"unpriced\",\"label\":\"Unpriced\",\"value\":\"1\","
		"\"detail\":\"1 turn with no price\"}]");

	/* nothing at all: $0.00 spent, and every turn (none) priced */
	g_assert_true(json_parser_load_from_data(empty_parser,
		"{\"by\":\"agent\",\"groups\":[],\"total\":{\"turns\":0,"
		"\"unpriced_turns\":0,\"input_tokens\":0,\"output_tokens\":0,"
		"\"cost_micros\":0},\"media\":{\"micro_usd\":0,"
		"\"unpriced_credits\":0,\"calls\":0}}", -1, NULL));
	empty_cards = clawt_usage_chart_cards(json_node_get_object(
		json_parser_get_root(empty_parser)));
	empty_text = json_to_string(empty_cards, FALSE);
	g_assert_cmpstr(empty_text, ==,
		"[{\"key\":\"total\",\"label\":\"Total spend\",\"value\":\"$0.00\"},"
		"{\"key\":\"turns\",\"label\":\"Turns\",\"value\":\"0\"},"
		"{\"key\":\"unpriced\",\"label\":\"Unpriced\",\"value\":\"0\","
		"\"detail\":\"every turn has a price\"}]");
}

static void
test_rows(void)
{
	static const struct {
		const gchar *key;
		const gchar *cost;
		const gchar *share;
		gint64       bar;
		const gchar *color;
	} expected[] = {
		/* the per-tag rows, which overlap, then untagged */
		{ "feature",      "$2.00", "48%", 1000, "#4e79a7" },
		{ "fix",          "$1.25", "30%", 625,  "#e15759" },
		{ "verification", "$1.00", "24%", 500,  "#f28e2b" },
		{ "review",       "$0.40", "10%", 200,  "#b07aa1" },
		{ "untagged",     "$0.50", "12%", 250,  "#8b9099" }
	};
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonParser) model_parser = json_parser_new();
	g_autoptr(JsonNode) rows = clawt_usage_chart_rows(
		reply_named("reply-tag.json", parser), NULL);
	g_autoptr(JsonNode) models = clawt_usage_chart_rows(
		reply_named("reply-model.json", model_parser), NULL);
	g_autofree gchar *first = json_to_string(json_array_get_element(
		json_node_get_array(rows), 0), FALSE);
	guint i;

	g_assert_cmpuint(json_array_get_length(json_node_get_array(rows)), ==,
			 G_N_ELEMENTS(expected));
	for (i = 0; i < G_N_ELEMENTS(expected); i++) {
		JsonObject *row = element(rows, i);

		g_assert_cmpstr(str(row, "key"), ==, expected[i].key);
		g_assert_cmpstr(str(row, "cost"), ==, expected[i].cost);
		g_assert_cmpstr(str(row, "share"), ==, expected[i].share);
		g_assert_cmpint(num(row, "bar"), ==, expected[i].bar);
		g_assert_cmpstr(str(row, "color"), ==, expected[i].color);
	}

	g_assert_cmpstr(first, ==,
		"{\"key\":\"feature\",\"label\":\"feature\",\"color\":\"#4e79a7\","
		"\"cost\":\"$2.00\",\"cost_micros\":2000000,\"turns\":2,"
		"\"unpriced_turns\":1,\"share\":\"48%\",\"bar\":1000,"
		"\"subtitle\":\"2 turns \xc2\xb7 1 unpriced \xc2\xb7 20 tokens out\"}");

	/* a model nobody priced says so, and has no bar */
	g_assert_cmpstr(str(element(models, 0), "cost"), ==, "$3.00");
	g_assert_cmpstr(str(element(models, 0), "share"), ==, "72%");
	g_assert_cmpint(num(element(models, 1), "bar"), ==, 383);
	g_assert_cmpstr(str(element(models, 2), "key"), ==, "local");
	g_assert_cmpstr(str(element(models, 2), "cost"), ==, "unpriced");
	g_assert_cmpstr(str(element(models, 2), "share"), ==, "0%");
	g_assert_cmpint(num(element(models, 2), "bar"), ==, 0);
}

static void
test_sets(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonParser) other_parser = json_parser_new();
	g_autoptr(JsonNode) sets = clawt_usage_chart_sets(
		reply_named("reply-tag.json", parser));
	g_autoptr(JsonNode) none = clawt_usage_chart_sets(
		reply_named("reply-model.json", other_parser));
	g_autofree gchar *pair = json_to_string(json_array_get_element(
		json_node_get_array(sets), 1), FALSE);
	g_autofree gchar *untagged = json_to_string(json_array_get_element(
		json_node_get_array(sets), 4), FALSE);

	/* feature, fix+verification, review, fix, then untagged last */
	g_assert_cmpuint(json_array_get_length(json_node_get_array(sets)), ==, 5);
	g_assert_cmpstr(str(element(sets, 0), "key"), ==, "feature");
	g_assert_cmpstr(str(element(sets, 2), "key"), ==, "review");
	g_assert_cmpstr(str(element(sets, 3), "key"), ==, "fix");
	g_assert_cmpstr(str(element(sets, 3), "share"), ==, "6%");
	g_assert_cmpint(num(element(sets, 3), "bar"), ==, 125);

	g_assert_cmpstr(pair, ==,
		"{\"key\":\"fix+verification\",\"label\":\"fix+verification\","
		"\"tags\":[\"fix\",\"verification\"],"
		"\"colors\":[\"#e15759\",\"#f28e2b\"],\"cost\":\"$1.00\","
		"\"cost_micros\":1000000,\"turns\":1,\"unpriced_turns\":0,"
		"\"share\":\"24%\",\"bar\":500}");
	g_assert_cmpstr(untagged, ==,
		"{\"key\":\"untagged\",\"label\":\"untagged\",\"tags\":[],"
		"\"colors\":[\"#8b9099\"],\"cost\":\"$0.50\",\"cost_micros\":500000,"
		"\"turns\":1,\"unpriced_turns\":0,\"share\":\"12%\",\"bar\":250}");

	/* only a tag reply has sets */
	g_assert_cmpuint(json_array_get_length(json_node_get_array(none)), ==, 0);
}

static void
test_agent_segments(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) agents = clawt_usage_chart_agents(
		reply_named("reply-agent-tag.json", parser), NULL);
	g_autofree gchar *worker = json_to_string(json_object_get_member(
		element(agents, 1), "segments"), FALSE);
	JsonObject *chief = element(agents, 0);
	JsonArray *chief_segments = json_object_get_array_member(chief, "segments");

	g_assert_cmpuint(json_array_get_length(json_node_get_array(agents)), ==, 3);

	/* chief: $2.50 of $4.15; feature $2.00 and untagged $0.50, 800 + 200 */
	g_assert_cmpstr(str(chief, "key"), ==, "chief");
	g_assert_cmpstr(str(chief, "share"), ==, "60%");
	g_assert_cmpint(num(chief, "bar"), ==, 1000);
	g_assert_cmpstr(str(chief, "color"), ==, "#3584e4");
	g_assert_cmpint(num(json_array_get_object_element(chief_segments, 0),
			    "width"), ==, 800);
	g_assert_cmpint(num(json_array_get_object_element(chief_segments, 1),
			    "width"), ==, 200);

	/*
	 * worker: fix $1.25 and verification $1.00 overlap (one $1.00 turn
	 * had both), so the shares say 100% and 80% of $1.25 while the
	 * widths split the bar by cost: 1.25/2.25 = 555.6 -> 556, then 444.
	 */
	g_assert_cmpstr(worker, ==,
		"[{\"key\":\"fix\",\"label\":\"fix\",\"color\":\"#e15759\","
		"\"cost\":\"$1.25\",\"cost_micros\":1250000,\"share\":\"100%\","
		"\"width\":556},"
		"{\"key\":\"verification\",\"label\":\"verification\","
		"\"color\":\"#f28e2b\",\"cost\":\"$1.00\",\"cost_micros\":1000000,"
		"\"share\":\"80%\",\"width\":444}]");

	/* reviewer: $0.40, 160 thousandths of chief's bar */
	g_assert_cmpint(num(element(agents, 2), "bar"), ==, 160);
}

static void
test_trend(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) trend = clawt_usage_chart_trend(
		reply_named("reply-day-tag.json", parser), NULL);
	JsonObject *root = json_node_get_object(trend);
	JsonArray *days = json_object_get_array_member(root, "days");
	JsonArray *series = json_object_get_array_member(root, "series");
	g_autofree gchar *dec1 = json_to_string(json_array_get_element(days, 4),
						FALSE);
	g_autofree gchar *dec2 = json_to_string(json_array_get_element(days, 5),
						FALSE);
	g_autofree gchar *dec3 = json_to_string(json_array_get_element(days, 6),
						FALSE);

	g_assert_cmpstr(str(root, "by"), ==, "day,tag");
	g_assert_cmpint(num(root, "max_micros"), ==, 3500000);

	/* five series, as the window's groups order them */
	g_assert_cmpuint(json_array_get_length(series), ==, 5);
	g_assert_cmpstr(str(json_array_get_object_element(series, 3), "key"), ==,
			"untagged");
	g_assert_cmpstr(str(json_array_get_object_element(series, 3), "color"), ==,
			"#8b9099");

	/* Nov 27 to Dec 3: seven days, five of them empty */
	g_assert_cmpuint(json_array_get_length(days), ==, 7);
	g_assert_cmpstr(str(json_array_get_object_element(days, 0), "key"), ==,
			"2026-11-27");
	g_assert_cmpstr(str(json_array_get_object_element(days, 0), "label"), ==,
			"Nov 27");

	/*
	 * Dec 1: $3.50, the tallest.  feature, fix, verification, untagged
	 * sum to $4.50 (the fix+verification turn is in both), so the parts
	 * split the bar by cost: 444, 223, 222, 111; the shares are of the
	 * day's $3.50.
	 */
	g_assert_cmpstr(dec1, ==,
		"{\"key\":\"2026-12-01\",\"label\":\"Dec 1\",\"cost\":\"$3.50\","
		"\"cost_micros\":3500000,\"turns\":3,\"unpriced_turns\":0,\"bar\":1000,"
		"\"values\":[2000000,1000000,1000000,500000,0],"
		"\"parts\":[444,223,222,111,0],"
		"\"shares\":[\"57%\",\"29%\",\"29%\",\"14%\",\"0%\"]}");

	/* Dec 2: nothing, drawn as an empty slot */
	g_assert_cmpstr(dec2, ==,
		"{\"key\":\"2026-12-02\",\"label\":\"Dec 2\",\"cost\":\"$0.00\","
		"\"cost_micros\":0,\"turns\":0,\"unpriced_turns\":0,\"bar\":0,"
		"\"values\":[0,0,0,0,0],\"parts\":[0,0,0,0,0],"
		"\"shares\":[\"0%\",\"0%\",\"0%\",\"0%\",\"0%\"]}");

	/* Dec 3: $0.65 is 186 thousandths of Dec 1; the unpriced turn adds 0 */
	g_assert_cmpstr(dec3, ==,
		"{\"key\":\"2026-12-03\",\"label\":\"Dec 3\",\"cost\":\"$0.65\","
		"\"cost_micros\":650000,\"turns\":3,\"unpriced_turns\":1,\"bar\":186,"
		"\"values\":[0,250000,0,0,400000],\"parts\":[0,385,0,0,615],"
		"\"shares\":[\"0%\",\"38%\",\"0%\",\"0%\",\"62%\"]}");
}

/* Ten tags: eight named, and Other holding the ninth and tenth */
static void
test_trend_folds_series(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) trend = clawt_usage_chart_trend(
		reply_named("reply-day-tag-ten.json", parser), NULL);
	JsonObject *root = json_node_get_object(trend);
	JsonArray *series = json_object_get_array_member(root, "series");
	JsonArray *days = json_object_get_array_member(root, "days");
	g_autofree gchar *other = json_to_string(json_array_get_element(series, 8),
						 FALSE);
	g_autofree gchar *values = json_to_string(json_object_get_member(
		json_array_get_object_element(days, 1), "values"), FALSE);
	g_autofree gchar *parts = json_to_string(json_object_get_member(
		json_array_get_object_element(days, 1), "parts"), FALSE);

	g_assert_cmpuint(json_array_get_length(series), ==, 9);
	g_assert_cmpstr(other, ==,
			"{\"key\":\"(other)\",\"label\":\"Other\",\"color\":\"#c7cbd1\"}");

	/* since Dec 2, now Dec 3: two days, the first empty */
	g_assert_cmpuint(json_array_get_length(days), ==, 2);
	g_assert_cmpstr(values, ==,
			"[1000000,900000,800000,700000,600000,500000,400000,300000,"
			"300000]");
	g_assert_cmpstr(parts, ==, "[182,163,146,127,109,91,73,54,55]");

	expect_json("ten tags on Dec 3", "expected-trend-day-tag-ten.json", trend);
}

/*
 * By day alone -- the trend of the Models, Origins and Agents × tags
 * views, and what a client draws from a daemon older than 0.86.0 --
 * there is one series, the total.  All time (`since` 0) starts at the
 * reply's first day.
 */
static void
test_trend_single_series(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonParser) empty_parser = json_parser_new();
	JsonObject *reply = reply_named("reply-day.json", parser);
	g_autoptr(JsonNode) trend = clawt_usage_chart_trend(reply, NULL);
	g_autoptr(JsonNode) all_time = NULL;
	g_autoptr(JsonNode) empty = NULL;
	JsonObject *root = json_node_get_object(trend);
	g_autofree gchar *series = json_to_string(json_object_get_member(root,
									 "series"),
						  FALSE);
	JsonArray *days = json_object_get_array_member(root, "days");
	JsonObject *dec3 = json_array_get_object_element(days, 6);
	g_autofree gchar *dec3_parts = json_to_string(json_object_get_member(dec3,
									     "parts"),
						      FALSE);
	g_autofree gchar *empty_text = NULL;

	g_assert_cmpstr(series, ==,
			"[{\"key\":\"(total)\",\"label\":\"Total\",\"color\":\"#5e81ac\"}]");
	g_assert_cmpuint(json_array_get_length(days), ==, 7);
	g_assert_cmpint(num(dec3, "bar"), ==, 186);
	g_assert_cmpstr(dec3_parts, ==, "[1000]");

	json_object_set_int_member(reply, "since", 0);
	all_time = clawt_usage_chart_trend(reply, NULL);
	days = json_object_get_array_member(json_node_get_object(all_time), "days");
	g_assert_cmpuint(json_array_get_length(days), ==, 3);
	g_assert_cmpstr(str(json_array_get_object_element(days, 0), "key"), ==,
			"2026-12-01");
	g_assert_cmpstr(str(json_array_get_object_element(days, 2), "key"), ==,
			"2026-12-03");

	/* no days and no clock: nothing to draw, and no crash */
	g_assert_true(json_parser_load_from_data(empty_parser,
		"{\"by\":\"day,agent\",\"groups\":[],\"days\":[]}", -1, NULL));
	empty = clawt_usage_chart_trend(json_node_get_object(
		json_parser_get_root(empty_parser)), NULL);
	empty_text = json_to_string(empty, FALSE);
	g_assert_cmpstr(empty_text, ==,
			"{\"by\":\"day,agent\",\"series\":[],\"max_micros\":0,"
			"\"days\":[]}");
}

/* ── The page, whole ─────────────────────────────────────────────── */

static void
test_models(void)
{
	static const gchar *const views[][3] = {
		{ "reply-tag.json",       "reply-day-tag.json",   "expected-model-tag.json" },
		{ "reply-agent.json",     "reply-day-agent.json", "expected-model-agent.json" },
		{ "reply-agent-tag.json", "reply-day.json",       "expected-model-agent-tag.json" },
		{ "reply-model.json",     "reply-day.json",       "expected-model-model.json" },
		{ "reply-origin.json",    "reply-day.json",       "expected-model-origin.json" }
	};
	g_autoptr(JsonParser) tag = json_parser_new();
	g_autoptr(JsonParser) cross = json_parser_new();
	g_autoptr(JsonNode) tag_model = NULL;
	g_autoptr(JsonNode) cross_model = NULL;
	g_autofree gchar *legend = NULL;
	JsonObject *t;
	JsonObject *c;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(views); i++) {
		g_autoptr(JsonParser) breakdown = json_parser_new();
		g_autoptr(JsonParser) trend = json_parser_new();
		g_autoptr(JsonNode) model = clawt_usage_chart_model(
			reply_named(views[i][0], breakdown),
			reply_named(views[i][1], trend), NULL);
		g_autofree gchar *given = g_strdup_printf("%s and %s", views[i][0],
							  views[i][1]);

		expect_json(given, views[i][2], model);
	}

	/* what each view adds beyond cards, note, rows and trend */
	tag_model = clawt_usage_chart_model(reply_named("reply-tag.json", tag),
					    NULL, NULL);
	cross_model = clawt_usage_chart_model(
		reply_named("reply-agent-tag.json", cross), NULL, NULL);
	t = json_node_get_object(tag_model);
	c = json_node_get_object(cross_model);
	legend = json_to_string(json_object_get_member(c, "legend"), FALSE);

	g_assert_true(json_object_has_member(t, "sets"));
	g_assert_false(json_object_has_member(t, "agents"));
	g_assert_false(json_object_has_member(t, "trend"));
	g_assert_cmpstr(str(t, "note"), ==,
		"1 turn has no recorded price and is not in the total -- "
		"unknown, not free\n"
		"Paid media: $0.12 over 3 calls, on top of the total, and 40 "
		"Meshy credits with no dollar price set "
		"(orchestration.meshy_credit_micros)");
	g_assert_true(json_object_has_member(c, "agents"));
	g_assert_false(json_object_has_member(c, "sets"));
	g_assert_cmpstr(legend, ==,
		"[{\"key\":\"feature\",\"label\":\"feature\",\"color\":\"#4e79a7\"},"
		"{\"key\":\"fix\",\"label\":\"fix\",\"color\":\"#e15759\"},"
		"{\"key\":\"verification\",\"label\":\"verification\","
		"\"color\":\"#f28e2b\"},"
		"{\"key\":\"review\",\"label\":\"review\",\"color\":\"#b07aa1\"},"
		"{\"key\":\"untagged\",\"label\":\"untagged\",\"color\":\"#8b9099\"}]");
}

int
main(
	int    argc,
	char **argv
){
	/* before anything asks GLib for the local zone */
	g_setenv("TZ", "UTC", TRUE);

	clawt_test_init(&argc, &argv);

	g_test_add_func("/usage-chart/tag-colors", test_tag_colors);
	g_test_add_func("/usage-chart/series-colors", test_series_colors);
	g_test_add_func("/usage-chart/periods", test_periods);
	g_test_add_func("/usage-chart/views", test_views);
	g_test_add_func("/usage-chart/day-labels", test_day_labels);
	g_test_add_func("/usage-chart/share-labels", test_share_labels);
	g_test_add_func("/usage-chart/fold", test_fold);
	g_test_add_func("/usage-chart/cards", test_cards);
	g_test_add_func("/usage-chart/rows", test_rows);
	g_test_add_func("/usage-chart/sets", test_sets);
	g_test_add_func("/usage-chart/agent-segments", test_agent_segments);
	g_test_add_func("/usage-chart/trend", test_trend);
	g_test_add_func("/usage-chart/trend-folds-series", test_trend_folds_series);
	g_test_add_func("/usage-chart/trend-single-series",
			test_trend_single_series);
	g_test_add_func("/usage-chart/models", test_models);

	return g_test_run();
}
