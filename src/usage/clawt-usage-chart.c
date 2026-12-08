/*
 * clawt-usage-chart.c - The Spend page's charts, as every client draws them
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-usage-chart.h.  Four clients draw the Spend page -- GTK,
 * web, lrg and Android -- and each of them drawing its own percentages,
 * colours and empty days is four answers to "what did the fleet spend on
 * fixes this week".  So everything a chart *says* is decided here, from
 * the `usage.ledger` reply, and a client only lays out what it is given.
 * Lengths are integers in thousandths rather than doubles, so a port in
 * another language gets the same bar to the pixel and its tests can be
 * copied verbatim.
 */

#include "clawtilla.h"

#include <stdio.h>
#include <string.h>

#include "usage/clawt-usage-private.h"

/* ── Reading the reply ───────────────────────────────────────────── */

/* A member that is an array, or NULL -- a type check is not a pointer check */
static JsonArray *
member_array(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;
	node = json_object_get_member(object, name);
	return JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static JsonObject *
member_object(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;
	node = json_object_get_member(object, name);
	return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

/* A row's priced cost; a negative one is a reply nobody should have sent */
static gint64
cost_of(
	JsonObject *row
){
	return MAX(clawt_ipc_payload_int(row, "cost_micros", 0), 0);
}

/* The element at @i as an object, or NULL for anything else */
static JsonObject *
object_at(
	JsonArray *array,
	guint      i
){
	JsonNode *node = json_array_get_element(array, i);

	return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

/* ── Arithmetic, in integers so every port agrees ────────────────── */

/* @part of @whole in thousandths, rounded half up, 0..1000 */
static gint64
permille(
	gint64 part,
	gint64 whole
){
	if (part <= 0 || whole <= 0)
		return 0;
	if (part >= whole)
		return 1000;

	return (part * 1000 + whole / 2) / whole;
}

/*
 * Splits 1000 between @values in proportion, so the parts add up to
 * exactly 1000: each is the difference of the rounded running totals,
 * which never loses or gains a thousandth to rounding.  All 0 when
 * nothing is positive.
 */
static void
apportion(
	const gint64 *values,
	guint         n,
	gint64       *out
){
	gint64 sum = 0;
	gint64 running = 0;
	gint64 previous = 0;
	guint i;

	for (i = 0; i < n; i++)
		sum += MAX(values[i], 0);

	for (i = 0; i < n; i++) {
		gint64 reached;

		if (sum <= 0) {
			out[i] = 0;
			continue;
		}
		running += MAX(values[i], 0);
		reached = (running * 1000 + sum / 2) / sum;
		out[i] = reached - previous;
		previous = reached;
	}
}

/* ── Colours ─────────────────────────────────────────────────────── */

/*
 * The default cost.tags, in order, take these.  Picked to be told apart
 * on a light and a dark background alike, and against the two greys.
 */
static const gchar *const tag_palette[] = {
	"#4e79a7",	/* feature: blue */
	"#e15759",	/* fix: red */
	"#f28e2b",	/* verification: orange */
	"#b07aa1",	/* review: purple */
	"#76b7b2",	/* ops: teal */
	"#59a14f",	/* research: green */
	"#edc948",	/* chat: yellow */
	"#ff9da7"	/* routine: pink */
};

/* Any other name -- a tag of an operator's own, a model, an origin */
static const gchar *const hash_palette[] = {
	"#2f6eba",
	"#c45a2c",
	"#3f9d8c",
	"#8f6bd1",
	"#b8a03a",
	"#d1557d",
	"#5c8a3a",
	"#7d6b5d"
};

#define UNTAGGED_COLOR "#8b9099"
#define OTHER_COLOR    "#c7cbd1"
#define TOTAL_COLOR    "#5e81ac"

/*
 * The default cost.tags list, read from the schema rather than written
 * out a second time here: the schema is the one place a key's values
 * live, and a ninth default tag then takes the hashed palette instead
 * of shifting nobody's colour.
 */
static const gchar *const *
default_tags(void)
{
	static gsize once = 0;
	static gchar **tags = NULL;

	if (g_once_init_enter(&once)) {
		const ClawtSchemaEntry *entry = clawt_config_schema_lookup("cost.tags");

		tags = g_strsplit(entry != NULL && entry->default_value != NULL
				  ? entry->default_value : "", ",", -1);
		g_once_init_leave(&once, 1);
	}

	return (const gchar *const *)tags;
}

/* 32-bit FNV-1a over the name's bytes: stable, and short to port */
static const gchar *
hashed_color(
	const gchar *name
){
	guint32 hash = 2166136261u;
	const guchar *p;

	for (p = (const guchar *)name; p != NULL && *p != '\0'; p++) {
		hash ^= (guint32)*p;
		hash *= 16777619u;
	}

	return hash_palette[hash % G_N_ELEMENTS(hash_palette)];
}

/* The greys and the total, in any dimension; NULL for a real key */
static const gchar *
reserved_color(
	const gchar *key
){
	if (key == NULL || *key == '\0' || g_strcmp0(key, CLAWT_USAGE_UNTAGGED) == 0)
		return UNTAGGED_COLOR;
	if (g_strcmp0(key, CLAWT_USAGE_CHART_OTHER) == 0)
		return OTHER_COLOR;
	if (g_strcmp0(key, CLAWT_USAGE_CHART_TOTAL) == 0)
		return TOTAL_COLOR;

	return NULL;
}

const gchar *
clawt_usage_tag_color(
	const gchar *tag
){
	const gchar *const *tags = default_tags();
	const gchar *reserved = reserved_color(tag);
	guint i;

	if (reserved != NULL)
		return reserved;

	for (i = 0; tags[i] != NULL && i < G_N_ELEMENTS(tag_palette); i++)
		if (g_strcmp0(tags[i], tag) == 0)
			return tag_palette[i];

	return hashed_color(tag);
}

const gchar *
clawt_usage_chart_color(
	const gchar *dimension,
	const gchar *key,
	JsonObject  *agent_colors
){
	const gchar *reserved = reserved_color(key);

	if (reserved != NULL)
		return reserved;

	if (g_strcmp0(dimension, "tag") == 0)
		return clawt_usage_tag_color(key);

	/*
	 * The face the client paints, else the one derived from the id:
	 * clawt_avatar_color() is also what decides a typed colour is one.
	 */
	if (g_strcmp0(dimension, "agent") == 0)
		return clawt_avatar_color(key, NULL,
					  clawt_ipc_payload_string(agent_colors, key));

	if (g_strcmp0(dimension, "day") == 0)
		return TOTAL_COLOR;

	return hashed_color(key);
}

/* What a reply's rows are, for their colour */
static const gchar *
dimension_of(
	const gchar *by
){
	if (g_strcmp0(by, "tag") == 0 || g_strcmp0(by, "day,tag") == 0)
		return "tag";
	if (g_strcmp0(by, "model") == 0)
		return "model";
	if (g_strcmp0(by, "origin") == 0)
		return "origin";
	if (g_strcmp0(by, "day") == 0)
		return "day";

	return "agent";
}

/* ── Periods and views ───────────────────────────────────────────── */

static const struct {
	const gchar *nick;
	const gchar *label;
	guint        days;     /* 0 is all time */
} chart_periods[] = {
	{ "today", "Today",    1 },
	{ "7d",    "7 days",   7 },
	{ "30d",   "30 days",  30 },
	{ "90d",   "90 days",  90 },
	{ "all",   "All time", 0 }
};

#define CHART_PERIOD_DEFAULT (2)

guint
clawt_usage_chart_period_count(void)
{
	return G_N_ELEMENTS(chart_periods);
}

const gchar *
clawt_usage_chart_period_nth(
	guint n
){
	return chart_periods[MIN(n, G_N_ELEMENTS(chart_periods) - 1)].nick;
}

const gchar *
clawt_usage_chart_period_label(
	guint n
){
	return chart_periods[MIN(n, G_N_ELEMENTS(chart_periods) - 1)].label;
}

guint
clawt_usage_chart_period_days(
	guint n
){
	return chart_periods[MIN(n, G_N_ELEMENTS(chart_periods) - 1)].days;
}

gint64
clawt_usage_chart_period_since(
	guint  n,
	gint64 now
){
	g_autofree gint64 *starts = NULL;

	if (n >= G_N_ELEMENTS(chart_periods) || chart_periods[n].days == 0)
		return 0;

	starts = clawt_usage_day_starts(now, chart_periods[n].days);
	return starts[0];
}

guint
clawt_usage_chart_period_index(
	const gchar *nick
){
	guint i;

	for (i = 0; nick != NULL && i < G_N_ELEMENTS(chart_periods); i++)
		if (g_strcmp0(chart_periods[i].nick, nick) == 0)
			return i;

	return CHART_PERIOD_DEFAULT;
}

guint
clawt_usage_chart_period_default(void)
{
	return CHART_PERIOD_DEFAULT;
}

static const struct {
	const gchar *nick;
	const gchar *label;
	const gchar *by;
	const gchar *trend_by;
} chart_views[] = {
	{ "tags",       "Tags",                 "tag",       "day,tag" },
	{ "agents",     "Agents",               "agent",     "day,agent" },
	{ "agent-tags", "Agents \xc3\x97 tags", "agent,tag", "day" },
	{ "models",     "Models",               "model",     "day" },
	{ "origins",    "Origins",              "origin",    "day" }
};

guint
clawt_usage_chart_view_count(void)
{
	return G_N_ELEMENTS(chart_views);
}

const gchar *
clawt_usage_chart_view_nth(
	guint n
){
	return chart_views[MIN(n, G_N_ELEMENTS(chart_views) - 1)].nick;
}

const gchar *
clawt_usage_chart_view_label(
	guint n
){
	return chart_views[MIN(n, G_N_ELEMENTS(chart_views) - 1)].label;
}

const gchar *
clawt_usage_chart_view_by(
	guint n
){
	return chart_views[MIN(n, G_N_ELEMENTS(chart_views) - 1)].by;
}

const gchar *
clawt_usage_chart_view_trend_by(
	guint n
){
	return chart_views[MIN(n, G_N_ELEMENTS(chart_views) - 1)].trend_by;
}

guint
clawt_usage_chart_view_index(
	const gchar *nick
){
	guint i;

	for (i = 0; nick != NULL && i < G_N_ELEMENTS(chart_views); i++)
		if (g_strcmp0(chart_views[i].nick, nick) == 0)
			return i;

	return 0;
}

/* ── Words ───────────────────────────────────────────────────────── */

static const gchar *const month_names[] = {
	"Jan", "Feb", "Mar", "Apr", "May", "Jun",
	"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};

/* "YYYY-MM-DD" into a valid #GDate, or FALSE */
static gboolean
parse_day(
	const gchar *key,
	GDate       *out
){
	gint year = 0;
	gint month = 0;
	gint day = 0;
	gchar tail = '\0';

	if (key == NULL || strlen(key) != 10 ||
	    sscanf(key, "%4d-%2d-%2d%c", &year, &month, &day, &tail) != 3)
		return FALSE;
	if (!g_date_valid_dmy((GDateDay)day, (GDateMonth)month, (GDateYear)year))
		return FALSE;

	g_date_clear(out, 1);
	g_date_set_dmy(out, (GDateDay)day, (GDateMonth)month, (GDateYear)year);
	return TRUE;
}

static gchar *
day_key_of(
	const GDate *date
){
	return g_strdup_printf("%04u-%02u-%02u", (guint)g_date_get_year(date),
			       (guint)g_date_get_month(date),
			       (guint)g_date_get_day(date));
}

/* The person's date of @at, as the ledger keys its days */
static gboolean
local_day(
	gint64  at,
	GDate  *out
){
	g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(at);

	if (when == NULL)
		return FALSE;

	g_date_clear(out, 1);
	g_date_set_dmy(out, (GDateDay)g_date_time_get_day_of_month(when),
		       (GDateMonth)g_date_time_get_month(when),
		       (GDateYear)g_date_time_get_year(when));
	return TRUE;
}

gchar *
clawt_usage_chart_day_label(
	const gchar *date
){
	GDate parsed;

	if (!parse_day(date, &parsed))
		return g_strdup(date != NULL ? date : "");

	return g_strdup_printf("%s %u", month_names[g_date_get_month(&parsed) - 1],
			       (guint)g_date_get_day(&parsed));
}

/* A key as a person reads it: the reserved ones in words */
static const gchar *
label_of(
	const gchar *key
){
	if (g_strcmp0(key, CLAWT_USAGE_CHART_OTHER) == 0)
		return "Other";
	if (g_strcmp0(key, CLAWT_USAGE_CHART_TOTAL) == 0)
		return "Total";

	return key != NULL ? key : "?";
}

/* ── Building ────────────────────────────────────────────────────── */

static void
add_string(
	JsonBuilder *builder,
	const gchar *name,
	const gchar *value
){
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
}

static void
add_int(
	JsonBuilder *builder,
	const gchar *name,
	gint64       value
){
	json_builder_set_member_name(builder, name);
	json_builder_add_int_value(builder, value);
}

/* ── Fold ────────────────────────────────────────────────────────── */

static const gchar *const figure_names[] = {
	"turns", "unpriced_turns", "input_tokens", "output_tokens", "cost_micros",
	NULL
};

JsonNode *
clawt_usage_chart_fold(
	JsonArray *rows,
	guint      keep
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	gint64 sums[G_N_ELEMENTS(figure_names) - 1] = { 0 };
	guint length = rows != NULL ? json_array_get_length(rows) : 0;
	guint i;
	guint f;

	json_builder_begin_array(builder);

	/* the first @keep as they are */
	for (i = 0; i < length && i < keep; i++)
		json_builder_add_value(builder,
				       json_node_copy(json_array_get_element(rows, i)));

	/* the rest, summed into one */
	if (length > keep) {
		for (i = keep; i < length; i++) {
			JsonObject *row = object_at(rows, i);

			for (f = 0; figure_names[f] != NULL; f++)
				sums[f] += MAX(clawt_ipc_payload_int(row,
								     figure_names[f],
								     0), 0);
		}

		json_builder_begin_object(builder);
		add_string(builder, "key", CLAWT_USAGE_CHART_OTHER);
		for (f = 0; figure_names[f] != NULL; f++)
			add_int(builder, figure_names[f], sums[f]);
		json_builder_end_object(builder);
	}

	json_builder_end_array(builder);
	return json_builder_get_root(builder);
}

/* ── Cards ───────────────────────────────────────────────────────── */

static void
add_card(
	JsonBuilder *builder,
	const gchar *key,
	const gchar *label,
	const gchar *value,
	const gchar *detail
){
	json_builder_begin_object(builder);
	add_string(builder, "key", key);
	add_string(builder, "label", label);
	add_string(builder, "value", value);
	if (detail != NULL)
		add_string(builder, "detail", detail);
	json_builder_end_object(builder);
}

/* The group keyed @key in @rows, or NULL */
static JsonObject *
row_keyed(
	JsonArray   *rows,
	const gchar *key
){
	guint i;

	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
		JsonObject *row = object_at(rows, i);

		if (g_strcmp0(clawt_ipc_payload_string(row, "key"), key) == 0)
			return row;
	}

	return NULL;
}

JsonNode *
clawt_usage_chart_cards(
	JsonObject *reply
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	JsonObject *total = member_object(reply, "total");
	JsonObject *media = member_object(reply, "media");
	gint64 turns = MAX(clawt_ipc_payload_int(total, "turns", 0), 0);
	gint64 unpriced = MAX(clawt_ipc_payload_int(total, "unpriced_turns", 0), 0);
	gint64 calls = MAX(clawt_ipc_payload_int(media, "calls", 0), 0);
	g_autofree gchar *total_label = clawt_usage_ledger_cost_label(total);
	g_autofree gchar *turns_value = clawt_usage_grouped_digits(turns);
	g_autofree gchar *unpriced_value = clawt_usage_grouped_digits(unpriced);
	g_autofree gchar *unpriced_detail = NULL;

	json_builder_begin_array(builder);

	add_card(builder, "total", "Total spend", total_label, NULL);
	add_card(builder, "turns", "Turns", turns_value, NULL);

	/* unknown is not free: a count and a sentence, never "$0.00" */
	unpriced_detail = (unpriced > 0)
		? g_strdup_printf("%s turn%s with no price", unpriced_value,
				  unpriced == 1 ? "" : "s")
		: g_strdup("every turn has a price");
	add_card(builder, "unpriced", "Unpriced", unpriced_value, unpriced_detail);

	if (calls > 0) {
		gint64 credits = MAX(clawt_ipc_payload_int(media, "unpriced_credits",
							   0), 0);
		g_autofree gchar *money = clawt_usage_format_cost(
			MAX(clawt_ipc_payload_int(media, "micro_usd", 0), 0));
		g_autofree gchar *count = clawt_usage_grouped_digits(calls);
		g_autofree gchar *detail = NULL;

		if (credits > 0) {
			g_autofree gchar *unpriced_credits =
				clawt_usage_grouped_digits(credits);

			detail = g_strdup_printf("%s call%s \xc2\xb7 %s credits unpriced",
						 count, calls == 1 ? "" : "s",
						 unpriced_credits);
		} else {
			detail = g_strdup_printf("%s call%s", count,
						 calls == 1 ? "" : "s");
		}
		add_card(builder, "media", "Media", money, detail);
	}

	/* the share nobody classified, on the one view that is about tags */
	if (g_strcmp0(clawt_ipc_payload_string(reply, "by"), "tag") == 0) {
		JsonObject *untagged = row_keyed(member_array(reply, "groups"),
						 CLAWT_USAGE_UNTAGGED);
		g_autofree gchar *share = clawt_usage_share_label(
			cost_of(untagged), cost_of(total));
		g_autofree gchar *part = clawt_usage_format_cost(cost_of(untagged));
		g_autofree gchar *detail = g_strdup_printf("%s of %s", part,
							   total_label);

		add_card(builder, "untagged", "Untagged", share, detail);
	}

	json_builder_end_array(builder);
	return json_builder_get_root(builder);
}

/* ── Rows ────────────────────────────────────────────────────────── */

/* The largest priced cost in @rows, for the bars' scale */
static gint64
max_cost(
	JsonArray *rows
){
	gint64 most = 0;
	guint i;

	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++)
		most = MAX(most, cost_of(object_at(rows, i)));

	return most;
}

/*
 * The fields every bar has: what it is, its colour, what it cost and
 * what share of @whole that is, and its length against @longest.
 */
static void
add_bar_fields(
	JsonBuilder *builder,
	JsonObject  *row,
	const gchar *dimension,
	JsonObject  *agent_colors,
	gint64       whole,
	gint64       longest
){
	const gchar *key = clawt_ipc_payload_string(row, "key");
	g_autofree gchar *cost = clawt_usage_ledger_cost_label(row);
	g_autofree gchar *share = clawt_usage_share_label(cost_of(row), whole);
	g_autofree gchar *subtitle = clawt_usage_ledger_row_subtitle(row);

	add_string(builder, "key", key != NULL ? key : "?");
	add_string(builder, "label", label_of(key));
	add_string(builder, "color",
		   clawt_usage_chart_color(dimension, key, agent_colors));
	add_string(builder, "cost", cost);
	add_int(builder, "cost_micros", cost_of(row));
	add_int(builder, "turns", MAX(clawt_ipc_payload_int(row, "turns", 0), 0));
	add_int(builder, "unpriced_turns",
		MAX(clawt_ipc_payload_int(row, "unpriced_turns", 0), 0));
	add_string(builder, "share", share);
	add_int(builder, "bar", permille(cost_of(row), longest));
	add_string(builder, "subtitle", subtitle);
}

/*
 * The rows a breakdown draws for @reply's `by`, as a new array: by tag
 * the overlapping per-tag rows and then untagged, by agent,tag the
 * agents' totals, otherwise the groups.
 */
static JsonArray *
breakdown_source(
	JsonObject *reply
){
	const gchar *by = clawt_ipc_payload_string(reply, "by");
	JsonArray *source;
	JsonArray *rows = json_array_new();
	guint i;

	if (g_strcmp0(by, "tag") == 0) {
		JsonObject *untagged = row_keyed(member_array(reply, "groups"),
						 CLAWT_USAGE_UNTAGGED);

		source = member_array(reply, "tags");
		for (i = 0; source != NULL && i < json_array_get_length(source); i++)
			if (object_at(source, i) != NULL)
				json_array_add_object_element(rows,
					json_object_ref(object_at(source, i)));
		if (untagged != NULL &&
		    clawt_ipc_payload_int(untagged, "turns", 0) > 0)
			json_array_add_object_element(rows, json_object_ref(untagged));
		return rows;
	}

	source = member_array(reply, g_strcmp0(by, "agent,tag") == 0 ? "agents"
							      : "groups");
	for (i = 0; source != NULL && i < json_array_get_length(source); i++)
		if (object_at(source, i) != NULL)
			json_array_add_object_element(rows,
				json_object_ref(object_at(source, i)));

	return rows;
}

JsonNode *
clawt_usage_chart_rows(
	JsonObject *reply,
	JsonObject *agent_colors
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonArray) rows = breakdown_source(reply);
	const gchar *dimension = dimension_of(clawt_ipc_payload_string(reply, "by"));
	gint64 whole = cost_of(member_object(reply, "total"));
	gint64 longest = max_cost(rows);
	guint i;

	json_builder_begin_array(builder);
	for (i = 0; i < json_array_get_length(rows); i++) {
		json_builder_begin_object(builder);
		add_bar_fields(builder, object_at(rows, i), dimension, agent_colors,
			       whole, longest);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	return json_builder_get_root(builder);
}

/* ── The UpSet of exact tag sets ─────────────────────────────────── */

JsonNode *
clawt_usage_chart_sets(
	JsonObject *reply
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	JsonArray *groups = member_array(reply, "groups");
	gint64 whole = cost_of(member_object(reply, "total"));
	gint64 longest = max_cost(groups);
	gboolean by_tag = g_strcmp0(clawt_ipc_payload_string(reply, "by"),
				    "tag") == 0;
	guint i;

	json_builder_begin_array(builder);
	for (i = 0; by_tag && groups != NULL && i < json_array_get_length(groups);
	     i++) {
		JsonObject *set = object_at(groups, i);
		const gchar *key = clawt_ipc_payload_string(set, "key");
		gboolean untagged = g_strcmp0(key, CLAWT_USAGE_UNTAGGED) == 0;
		g_auto(GStrv) names = NULL;
		g_autofree gchar *cost = NULL;
		g_autofree gchar *share = NULL;
		guint t;

		/* a set nobody's turn had is not a row: untagged is kept at 0 */
		if (key == NULL || clawt_ipc_payload_int(set, "turns", 0) <= 0)
			continue;

		names = untagged ? g_new0(gchar *, 1) : g_strsplit(key, "+", -1);
		cost = clawt_usage_ledger_cost_label(set);
		share = clawt_usage_share_label(cost_of(set), whole);

		json_builder_begin_object(builder);
		add_string(builder, "key", key);
		add_string(builder, "label", key);
		json_builder_set_member_name(builder, "tags");
		json_builder_begin_array(builder);
		for (t = 0; names[t] != NULL; t++)
			json_builder_add_string_value(builder, names[t]);
		json_builder_end_array(builder);
		json_builder_set_member_name(builder, "colors");
		json_builder_begin_array(builder);
		if (untagged)
			json_builder_add_string_value(builder,
						      clawt_usage_tag_color(key));
		for (t = 0; names[t] != NULL; t++)
			json_builder_add_string_value(builder,
						      clawt_usage_tag_color(names[t]));
		json_builder_end_array(builder);
		add_string(builder, "cost", cost);
		add_int(builder, "cost_micros", cost_of(set));
		add_int(builder, "turns", MAX(clawt_ipc_payload_int(set, "turns", 0), 0));
		add_int(builder, "unpriced_turns",
			MAX(clawt_ipc_payload_int(set, "unpriced_turns", 0), 0));
		add_string(builder, "share", share);
		add_int(builder, "bar", permille(cost_of(set), longest));
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	return json_builder_get_root(builder);
}

/* ── Agents × tags ───────────────────────────────────────────────── */

JsonNode *
clawt_usage_chart_agents(
	JsonObject *reply,
	JsonObject *agent_colors
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	JsonArray *agents = member_array(reply, "agents");
	gint64 whole = cost_of(member_object(reply, "total"));
	gint64 longest = max_cost(agents);
	gboolean by_agent_tag = g_strcmp0(clawt_ipc_payload_string(reply, "by"),
					  "agent,tag") == 0;
	guint i;

	json_builder_begin_array(builder);
	for (i = 0; by_agent_tag && agents != NULL &&
		    i < json_array_get_length(agents); i++) {
		JsonObject *agent = object_at(agents, i);
		JsonArray *tags = member_array(agent, "tags");
		guint n = tags != NULL ? json_array_get_length(tags) : 0;
		g_autofree gint64 *costs = g_new0(gint64, MAX(n, 1));
		g_autofree gint64 *widths = g_new0(gint64, MAX(n, 1));
		guint t;

		if (agent == NULL)
			continue;

		for (t = 0; t < n; t++)
			costs[t] = cost_of(object_at(tags, t));
		apportion(costs, n, widths);

		json_builder_begin_object(builder);
		add_bar_fields(builder, agent, "agent", agent_colors, whole, longest);

		/* the agent's bar, cut by its tags */
		json_builder_set_member_name(builder, "segments");
		json_builder_begin_array(builder);
		for (t = 0; t < n; t++) {
			JsonObject *tag = object_at(tags, t);
			const gchar *key = clawt_ipc_payload_string(tag, "key");
			g_autofree gchar *cost = clawt_usage_ledger_cost_label(tag);
			g_autofree gchar *share = clawt_usage_share_label(
				costs[t], cost_of(agent));

			json_builder_begin_object(builder);
			add_string(builder, "key", key != NULL ? key : "?");
			add_string(builder, "label", label_of(key));
			add_string(builder, "color", clawt_usage_tag_color(key));
			add_string(builder, "cost", cost);
			add_int(builder, "cost_micros", costs[t]);
			add_string(builder, "share", share);
			add_int(builder, "width", widths[t]);
			json_builder_end_object(builder);
		}
		json_builder_end_array(builder);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	return json_builder_get_root(builder);
}

/* The tags an agent,tag chart's segments use, in the reply's tag order */
static JsonNode *
agent_tag_legend(
	JsonObject *reply
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	JsonArray *tags = member_array(reply, "tags");
	JsonArray *agents = member_array(reply, "agents");
	gboolean any_untagged = FALSE;
	guint i;

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		JsonObject *untagged = row_keyed(member_array(object_at(agents, i),
							      "tags"),
						 CLAWT_USAGE_UNTAGGED);

		if (clawt_ipc_payload_int(untagged, "turns", 0) > 0)
			any_untagged = TRUE;
	}

	json_builder_begin_array(builder);
	for (i = 0; tags != NULL && i < json_array_get_length(tags); i++) {
		const gchar *key = clawt_ipc_payload_string(object_at(tags, i), "key");

		if (key == NULL || g_strcmp0(key, CLAWT_USAGE_UNTAGGED) == 0)
			continue;
		json_builder_begin_object(builder);
		add_string(builder, "key", key);
		add_string(builder, "label", key);
		add_string(builder, "color", clawt_usage_tag_color(key));
		json_builder_end_object(builder);
	}
	if (any_untagged) {
		json_builder_begin_object(builder);
		add_string(builder, "key", CLAWT_USAGE_UNTAGGED);
		add_string(builder, "label", CLAWT_USAGE_UNTAGGED);
		add_string(builder, "color", clawt_usage_tag_color(CLAWT_USAGE_UNTAGGED));
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	return json_builder_get_root(builder);
}

/* ── The trend ───────────────────────────────────────────────────── */

/* Most days a trend draws: All time over years is still a chart */
#define TREND_DAYS_MAX (1000)

/* One day of the reply: its total, and its rows by series (or NULL) */
typedef struct {
	JsonObject *total;
	JsonArray  *groups;
} TrendDay;

/*
 * The reply's days by key.  Grouped by "day" alone each group is a day
 * and its own total; by "day,tag" or "day,agent" each `days` entry is.
 */
static GHashTable *
trend_days(
	JsonObject *reply,
	gboolean    single
){
	GHashTable *days = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
						 g_free);
	JsonArray *source = member_array(reply, single ? "groups" : "days");
	guint i;

	for (i = 0; source != NULL && i < json_array_get_length(source); i++) {
		JsonObject *entry = object_at(source, i);
		const gchar *key = clawt_ipc_payload_string(entry, "key");
		TrendDay *day;

		if (key == NULL)
			continue;
		day = g_new0(TrendDay, 1);
		day->total = single ? entry : member_object(entry, "total");
		day->groups = single ? NULL : member_array(entry, "groups");
		g_hash_table_replace(days, (gpointer)key, day);
	}

	return days;
}

/*
 * The first and last date to draw: from the reply's `since` (or its
 * first day, for all time) to its `now`, stretched over any day the
 * reply has outside that, then cut to the newest TREND_DAYS_MAX.
 */
static gboolean
trend_range(
	JsonObject *reply,
	GHashTable *days,
	GDate      *first,
	GDate      *last
){
	gint64 since = clawt_ipc_payload_int(reply, "since", 0);
	gint64 now = clawt_ipc_payload_int(reply, "now", 0);
	gboolean have_first = FALSE;
	gboolean have_last = FALSE;
	GHashTableIter iter;
	gpointer key;

	if (since > 0)
		have_first = local_day(since, first);
	if (now > 0)
		have_last = local_day(now, last);

	g_hash_table_iter_init(&iter, days);
	while (g_hash_table_iter_next(&iter, &key, NULL)) {
		GDate date;

		if (!parse_day(key, &date))
			continue;
		if (!have_first || g_date_compare(&date, first) < 0) {
			*first = date;
			have_first = TRUE;
		}
		if (!have_last || g_date_compare(&date, last) > 0) {
			*last = date;
			have_last = TRUE;
		}
	}

	if (!have_first && !have_last)
		return FALSE;
	if (!have_first)
		*first = *last;
	if (!have_last)
		*last = *first;
	if (g_date_compare(first, last) > 0)
		*first = *last;

	if (g_date_days_between(first, last) >= TREND_DAYS_MAX) {
		*first = *last;
		g_date_subtract_days(first, TREND_DAYS_MAX - 1);
	}

	return TRUE;
}

JsonNode *
clawt_usage_chart_trend(
	JsonObject *reply,
	JsonObject *agent_colors
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	const gchar *by = clawt_ipc_payload_string(reply, "by");
	gboolean single = !(g_strcmp0(by, "day,tag") == 0 ||
			    g_strcmp0(by, "day,agent") == 0);
	const gchar *dimension = dimension_of(by);
	g_autoptr(GHashTable) days = trend_days(reply, single);
	g_autoptr(JsonNode) folded = NULL;
	g_autoptr(GPtrArray) series = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) dates = g_ptr_array_new_with_free_func(g_free);
	g_autofree gint64 *values = NULL;
	g_autofree gint64 *parts = NULL;
	GDate first;
	GDate last;
	gint64 most = 0;
	guint d;
	guint s;

	/* ── the series: the window's groups folded, or the one total ── */
	if (single) {
		g_ptr_array_add(series, g_strdup(CLAWT_USAGE_CHART_TOTAL));
	} else {
		JsonArray *rows;

		folded = clawt_usage_chart_fold(member_array(reply, "groups"),
						CLAWT_USAGE_CHART_SERIES_MAX);
		rows = json_node_get_array(folded);
		for (s = 0; s < json_array_get_length(rows); s++) {
			const gchar *key = clawt_ipc_payload_string(object_at(rows, s),
								    "key");

			g_ptr_array_add(series, g_strdup(key != NULL ? key : "?"));
		}
	}

	/* ── the days: every date in the window, empty ones included ── */
	if (trend_range(reply, days, &first, &last)) {
		GDate date = first;

		while (g_date_compare(&date, &last) <= 0) {
			TrendDay *day;

			g_ptr_array_add(dates, day_key_of(&date));
			day = g_hash_table_lookup(days, g_ptr_array_index(dates,
									  dates->len - 1));
			if (day != NULL)
				most = MAX(most, cost_of(day->total));
			g_date_add_days(&date, 1);
		}
	}

	values = g_new0(gint64, MAX(series->len, 1));
	parts = g_new0(gint64, MAX(series->len, 1));

	json_builder_begin_object(builder);
	add_string(builder, "by", by != NULL ? by : "day");

	json_builder_set_member_name(builder, "series");
	json_builder_begin_array(builder);
	for (s = 0; s < series->len; s++) {
		const gchar *key = g_ptr_array_index(series, s);

		json_builder_begin_object(builder);
		add_string(builder, "key", key);
		add_string(builder, "label", label_of(key));
		add_string(builder, "color",
			   clawt_usage_chart_color(dimension, key, agent_colors));
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	add_int(builder, "max_micros", most);

	json_builder_set_member_name(builder, "days");
	json_builder_begin_array(builder);
	for (d = 0; d < dates->len; d++) {
		const gchar *key = g_ptr_array_index(dates, d);
		TrendDay *day = g_hash_table_lookup(days, key);
		JsonObject *total = day != NULL ? day->total : NULL;
		g_autofree gchar *label = clawt_usage_chart_day_label(key);
		g_autofree gchar *cost = clawt_usage_ledger_cost_label(total);
		guint g;

		/* each series' cost that day; Other is whatever is not named */
		for (s = 0; s < series->len; s++) {
			const gchar *name = g_ptr_array_index(series, s);

			values[s] = 0;
			if (single) {
				values[s] = cost_of(total);
				continue;
			}
			for (g = 0; day != NULL && day->groups != NULL &&
				    g < json_array_get_length(day->groups); g++) {
				JsonObject *row = object_at(day->groups, g);
				const gchar *row_key = clawt_ipc_payload_string(row, "key");
				gboolean named = FALSE;
				guint k;

				for (k = 0; k < series->len; k++)
					if (g_strcmp0(g_ptr_array_index(series, k),
						      row_key) == 0)
						named = TRUE;

				if (g_strcmp0(row_key, name) == 0 ||
				    (!named && g_strcmp0(name, CLAWT_USAGE_CHART_OTHER)
					       == 0))
					values[s] += cost_of(row);
			}
		}
		apportion(values, series->len, parts);

		json_builder_begin_object(builder);
		add_string(builder, "key", key);
		add_string(builder, "label", label);
		add_string(builder, "cost", cost);
		add_int(builder, "cost_micros", cost_of(total));
		add_int(builder, "turns", MAX(clawt_ipc_payload_int(total, "turns", 0), 0));
		add_int(builder, "unpriced_turns",
			MAX(clawt_ipc_payload_int(total, "unpriced_turns", 0), 0));
		add_int(builder, "bar", permille(cost_of(total), most));

		json_builder_set_member_name(builder, "values");
		json_builder_begin_array(builder);
		for (s = 0; s < series->len; s++)
			json_builder_add_int_value(builder, values[s]);
		json_builder_end_array(builder);

		json_builder_set_member_name(builder, "parts");
		json_builder_begin_array(builder);
		for (s = 0; s < series->len; s++)
			json_builder_add_int_value(builder, parts[s]);
		json_builder_end_array(builder);

		json_builder_set_member_name(builder, "shares");
		json_builder_begin_array(builder);
		for (s = 0; s < series->len; s++) {
			g_autofree gchar *share = clawt_usage_share_label(
				values[s], cost_of(total));

			json_builder_add_string_value(builder, share);
		}
		json_builder_end_array(builder);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

/* ── The page ────────────────────────────────────────────────────── */

JsonNode *
clawt_usage_chart_model(
	JsonObject *breakdown,
	JsonObject *trend,
	JsonObject *agent_colors
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	const gchar *by = clawt_ipc_payload_string(breakdown, "by");
	g_autofree gchar *note = clawt_usage_ledger_notes(breakdown);

	json_builder_begin_object(builder);
	add_string(builder, "by", by != NULL ? by : "agent");
	json_builder_set_member_name(builder, "cards");
	json_builder_add_value(builder, clawt_usage_chart_cards(breakdown));
	if (note != NULL)
		add_string(builder, "note", note);
	json_builder_set_member_name(builder, "rows");
	json_builder_add_value(builder, clawt_usage_chart_rows(breakdown,
							       agent_colors));

	if (g_strcmp0(by, "tag") == 0) {
		json_builder_set_member_name(builder, "sets");
		json_builder_add_value(builder, clawt_usage_chart_sets(breakdown));
	} else if (g_strcmp0(by, "agent,tag") == 0) {
		json_builder_set_member_name(builder, "agents");
		json_builder_add_value(builder,
				       clawt_usage_chart_agents(breakdown,
								agent_colors));
		json_builder_set_member_name(builder, "legend");
		json_builder_add_value(builder, agent_tag_legend(breakdown));
	}

	if (trend != NULL) {
		json_builder_set_member_name(builder, "trend");
		json_builder_add_value(builder, clawt_usage_chart_trend(trend,
									agent_colors));
	}

	json_builder_end_object(builder);
	return json_builder_get_root(builder);
}
