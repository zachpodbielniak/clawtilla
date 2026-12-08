/*
 * web-spend.c - The Spend page: what the fleet spent, charted
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Mirrors clients/gtk/gtk-spend.c (docs/spending.org, "The Spend page").
 * Everything the page *says* -- every figure, share, bar length, colour,
 * day and fold into "Other" -- is clawt_usage_chart_model()'s, built from
 * two usage.ledger replies: the view's breakdown and its trend.  This
 * file only lays that model out, as server-rendered HTML with an inline
 * SVG trend, so the four clients draw one page.
 *
 * THE STATE IS THE URL.  /a/<agent>/spend?period=&view=&agent=&tag=
 * holds the period and view nicks (the library's own), the agent the
 * page is narrowed to, and the series highlighted in the trend.  Every
 * control is an ordinary link to that address, so the page works with
 * JavaScript off; htmx's hx-get on the same link swaps only the panel
 * (/f/spend, which needs ?page= to know whose page it is drawn on) and
 * pushes the address.
 *
 * LIVE, WITH ONE LISTENER.  The panel re-fetches itself on `sse:spend`,
 * which web-app.c sends for turn.cost and every usage.* and spending.*
 * event -- undotted, because a dot in an hx-trigger is a class selector,
 * and off the `fleet` umbrella, which fires for every step of every
 * turn.  The delay: modifier is htmx's debounce: a burst of costs is one
 * re-read, after the burst.  Nothing polls.
 *
 * Every string the daemon supplies -- agent ids, tags, models, origins,
 * the error sentence -- is somebody else's text.  It reaches the page
 * only through htmx_node_set_text_content() and
 * htmx_element_set_attribute(), both of which escape, and a colour is
 * placed in a style attribute only after spend_color() has checked it is
 * one: an agent's colour comes back "as given".
 */

#include "web-pages.h"

#include <string.h>

#define SPEND_PANEL_ID "spend-panel"

/* the stream event, debounced: a turn's costs arrive in a burst */
#define SPEND_TRIGGER "sse:spend delay:1500ms"

/*
 * The trend's geometry, in viewBox units.  The SVG scales to its box's
 * width, so these are proportions; the left margin holds the cost ticks
 * and the bottom one the day labels.
 */
#define TREND_W      (720)
#define TREND_H      (232)
#define TREND_LEFT   (58)
#define TREND_RIGHT  (6)
#define TREND_TOP    (10)
#define TREND_BOTTOM (26)
#define TREND_BAR    (26.0)
#define TREND_RADIUS (4.0)
#define TREND_TICKS  (4)
#define TREND_LABELS (7)

/* one UpSet column, and its dot */
#define SET_COL      (16)
#define SET_DOT      (5)

typedef struct {
	guint  period;  /* index into clawt_usage_chart_period_*() */
	guint  view;    /* index into clawt_usage_chart_view_*() */
	gchar *agent;   /* narrowed to one agent, or NULL */
	gchar *tag;     /* the series highlighted in the trend, or NULL */
	gchar *page;    /* whose page the panel is drawn on */
} SpendQuery;

/* ── The query ───────────────────────────────────────────────────── */

static gchar *
spend_param(
	HtmxRequest *request,
	const gchar *name
){
	const gchar *value;

	if (request == NULL)
		return NULL;

	value = htmx_request_get_query_param(request, name);

	return (value != NULL && *value != '\0') ? g_strdup(value) : NULL;
}

/*
 * The library's index for each nick: an unknown or missing one is the
 * default period and the first view, so an old bookmark lands somewhere.
 */
static void
spend_query_from_request(
	SpendQuery  *q,
	HtmxRequest *request,
	const gchar *page
){
	g_autofree gchar *period = spend_param(request, "period");
	g_autofree gchar *view = spend_param(request, "view");

	q->period = clawt_usage_chart_period_index(period);
	q->view = clawt_usage_chart_view_index(view);
	q->agent = spend_param(request, "agent");
	q->tag = spend_param(request, "tag");
	q->page = g_strdup(page);
}

static void
spend_query_clear(
	SpendQuery *q
){
	g_clear_pointer(&q->agent, g_free);
	g_clear_pointer(&q->tag, g_free);
	g_clear_pointer(&q->page, g_free);
}

static void
spend_append_param(
	GString     *url,
	const gchar *name,
	const gchar *value
){
	g_autofree gchar *escaped = NULL;

	if (value == NULL || *value == '\0')
		return;

	escaped = g_uri_escape_string(value, NULL, FALSE);
	g_string_append_printf(url, "&%s=%s", name, escaped);
}

/* @q as an address: the page's, or the panel's alone. */
static gchar *
spend_url(
	const SpendQuery *q,
	gboolean          fragment
){
	g_autofree gchar *base = NULL;
	GString *url;

	if (fragment)
		base = g_strdup("/f/spend");
	else if (q->page != NULL)
		base = clawt_web_agent_url(q->page, CLAWT_PAGE_SPEND);
	else
		base = g_strdup("/spend");

	url = g_string_new(base);
	g_string_append_printf(url, "?period=%s&view=%s",
			       clawt_usage_chart_period_nth(q->period),
			       clawt_usage_chart_view_nth(q->view));
	spend_append_param(url, "agent", q->agent);
	spend_append_param(url, "tag", q->tag);

	/* the fragment cannot know whose page it is drawn on without this */
	if (fragment)
		spend_append_param(url, "page", q->page);

	return g_string_free(url, FALSE);
}

/*
 * A link to @q: a plain href that works without a script, and htmx on
 * top of it swapping the panel and keeping the address honest.
 */
static HtmxA *
spend_link(
	const SpendQuery *q,
	const gchar      *css,
	gboolean          current
){
	g_autofree gchar *page = spend_url(q, FALSE);
	g_autofree gchar *fragment = spend_url(q, TRUE);
	HtmxA *link = htmx_a_new_with_href(page);

	if (css != NULL)
		htmx_element_add_class(HTMX_ELEMENT(link), css);

	if (current)
		htmx_element_set_attribute(HTMX_ELEMENT(link), "aria-current",
					   "page");

	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-get", fragment);
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-target",
				   "#" SPEND_PANEL_ID);
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-swap", "outerHTML");
	htmx_element_set_attribute(HTMX_ELEMENT(link), "hx-push-url", page);

	return link;
}

/* ── Small pieces ────────────────────────────────────────────────── */

/*
 * @color when it is a colour -- `#` and three to eight hex digits --
 * else NULL.  The model's colours are, but an agent's is passed through
 * as the agent list gave it, and it lands in a style attribute.
 */
static const gchar *
spend_color(
	const gchar *color
){
	gsize n;
	gsize i;

	if (color == NULL || color[0] != '#')
		return NULL;

	n = strlen(color);
	if (n < 4 || n > 9)
		return NULL;

	for (i = 1; i < n; i++)
		if (!g_ascii_isxdigit(color[i]))
			return NULL;

	return color;
}

/* A number for an SVG attribute: one decimal, whatever the locale. */
static void
spend_attr_num(
	HtmxNode    *node,
	const gchar *name,
	gdouble      value
){
	gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

	g_ascii_formatd(buf, sizeof buf, "%.1f", value);
	htmx_element_set_attribute(HTMX_ELEMENT(node), name, buf);
}

/* An element by name -- SVG's have no typed class -- with a class. */
static HtmxNode *
spend_node(
	const gchar *tag,
	const gchar *css
){
	HtmxNode *node = htmx_node_new(tag);

	if (css != NULL)
		htmx_element_add_class(HTMX_ELEMENT(node), css);

	return node;
}

/* An SVG <title>: the hover text, escaped like any other text. */
static void
spend_svg_title(
	HtmxNode    *parent,
	const gchar *text
){
	HtmxNode *title = htmx_node_new("title");

	htmx_node_set_text_content(title, text != NULL ? text : "");
	clawt_web_add(parent, title);
}

/* A span of @css with @text, escaped. */
static HtmxSpan *
spend_span(
	const gchar *text,
	const gchar *css
){
	HtmxSpan *span = htmx_span_new();

	if (css != NULL)
		htmx_element_add_class(HTMX_ELEMENT(span), css);
	htmx_node_set_text_content(HTMX_NODE(span), text != NULL ? text : "");

	return span;
}

/* The colour chip beside a label: identity is never colour alone. */
static HtmxSpan *
spend_chip(
	const gchar *color
){
	HtmxSpan *chip = htmx_span_new();
	const gchar *ok = spend_color(color);

	htmx_element_add_class(HTMX_ELEMENT(chip), "spend-chip");
	htmx_element_set_attribute(HTMX_ELEMENT(chip), "aria-hidden", "true");

	if (ok != NULL) {
		g_autofree gchar *style = g_strdup_printf("background:%s", ok);

		htmx_element_set_attribute(HTMX_ELEMENT(chip), "style", style);
	}

	return chip;
}

/*
 * A proportional bar.  @thousandths is the model's `bar` (or a
 * segment's `width`); the width is a percentage of the track, so the
 * longest row fills it whatever the screen.  @background is CSS built
 * only from colours spend_color() passed, or NULL for the default.
 */
static HtmxSpan *
spend_fill(
	gint64       thousandths,
	const gchar *background,
	const gchar *css
){
	HtmxSpan *fill = htmx_span_new();
	gchar width[G_ASCII_DTOSTR_BUF_SIZE];
	g_autofree gchar *style = NULL;

	g_ascii_formatd(width, sizeof width, "%.1f",
			(gdouble)CLAMP(thousandths, 0, 1000) / 10.0);
	style = background != NULL
		? g_strdup_printf("width:%s%%;background:%s", width, background)
		: g_strdup_printf("width:%s%%", width);

	htmx_element_add_class(HTMX_ELEMENT(fill), css);
	htmx_element_set_attribute(HTMX_ELEMENT(fill), "style", style);

	return fill;
}

static const gchar *
spend_string_at(
	JsonArray *array,
	guint      i
){
	JsonNode *node;

	if (array == NULL || i >= json_array_get_length(array))
		return NULL;

	node = json_array_get_element(array, i);

	return JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_STRING
		? json_node_get_string(node) : NULL;
}

static gint64
spend_int_at(
	JsonArray *array,
	guint      i
){
	JsonNode *node;

	if (array == NULL || i >= json_array_get_length(array))
		return 0;

	node = json_array_get_element(array, i);

	return JSON_NODE_HOLDS_VALUE(node) ? json_node_get_int(node) : 0;
}

/* Other and Total are folds, not a tag or an agent anybody can pick. */
static gboolean
spend_is_reserved(
	const gchar *key
){
	return g_strcmp0(key, CLAWT_USAGE_CHART_OTHER) == 0 ||
	       g_strcmp0(key, CLAWT_USAGE_CHART_TOTAL) == 0;
}

/*
 * The query a click on an agent leads to: Agents × tags, narrowed to it.
 * The view is found by what it asks the ledger for, so no nick of the
 * library's is spelled here.
 */
static SpendQuery
spend_narrowed(
	const SpendQuery *q,
	const gchar      *agent
){
	SpendQuery next = *q;
	guint i;

	for (i = 0; i < clawt_usage_chart_view_count(); i++)
		if (g_strcmp0(clawt_usage_chart_view_by(i), "agent,tag") == 0)
			next.view = i;

	next.agent = (gchar *)agent;
	next.tag = NULL;

	return next;
}

/* ── Controls ────────────────────────────────────────────────────── */

/* View and Period, as two rows of links, the current one marked. */
static HtmxElement *
spend_controls(
	const SpendQuery *q
){
	g_autoptr(HtmxDiv) bar = htmx_div_new();
	g_autoptr(HtmxElement) periods = HTMX_ELEMENT(htmx_nav_new());
	g_autoptr(HtmxElement) views = HTMX_ELEMENT(htmx_nav_new());
	guint i;

	htmx_element_add_class(HTMX_ELEMENT(bar), "spend-controls");

	/* a highlight is a series of one view's trend; it does not carry */
	htmx_element_add_class(views, "tabs");
	htmx_element_add_class(views, "spend-views");
	htmx_element_set_attribute(views, "aria-label", "View");

	for (i = 0; i < clawt_usage_chart_view_count(); i++) {
		SpendQuery next = *q;
		HtmxA *tab;

		next.view = i;
		next.tag = NULL;
		tab = spend_link(&next, "tab", i == q->view);
		htmx_node_set_text_content(HTMX_NODE(tab),
					   clawt_usage_chart_view_label(i));
		clawt_web_add(views, tab);
	}

	htmx_element_add_class(periods, "tabs");
	htmx_element_add_class(periods, "spend-periods");
	htmx_element_set_attribute(periods, "aria-label", "Period");

	for (i = 0; i < clawt_usage_chart_period_count(); i++) {
		SpendQuery next = *q;
		HtmxA *tab;

		next.period = i;
		tab = spend_link(&next, "tab", i == q->period);
		htmx_node_set_text_content(HTMX_NODE(tab),
					   clawt_usage_chart_period_label(i));
		clawt_web_add(periods, tab);
	}

	htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(views));
	htmx_node_add_child(HTMX_NODE(bar), HTMX_NODE(periods));

	return HTMX_ELEMENT(g_steal_pointer(&bar));
}

/* "Only chief" and the way back to the whole fleet. */
static HtmxElement *
spend_filter(
	const SpendQuery *q
){
	g_autoptr(HtmxDiv) row = htmx_div_new();
	SpendQuery all = *q;
	HtmxA *clear;
	g_autofree gchar *text = g_strdup_printf("Only %s", q->agent);

	htmx_element_add_class(HTMX_ELEMENT(row), "spend-filter");
	clawt_web_add(row, spend_span(text, "spend-filter-label"));

	all.agent = NULL;
	clear = spend_link(&all, "spend-filter-clear", FALSE);
	htmx_node_set_text_content(HTMX_NODE(clear), "Show every agent");
	clawt_web_add(row, clear);

	return HTMX_ELEMENT(g_steal_pointer(&row));
}

/* ── Headline cards ──────────────────────────────────────────────── */

static HtmxElement *
spend_cards(
	JsonObject *model
){
	g_autoptr(HtmxDiv) row = htmx_div_new();
	JsonArray *cards = clawt_web_member_array(model, "cards");
	guint i;

	htmx_element_add_class(HTMX_ELEMENT(row), "spend-cards");

	for (i = 0; cards != NULL && i < json_array_get_length(cards); i++) {
		JsonObject *card = json_array_get_object_element(cards, i);
		g_autoptr(HtmxDiv) box = htmx_div_new();
		const gchar *detail = clawt_web_member(card, "detail", NULL);
		g_autofree gchar *css = g_strdup_printf(
			"spend-card-%s", clawt_web_member(card, "key", "other"));

		htmx_element_add_class(HTMX_ELEMENT(box), "spend-card");
		htmx_element_add_class(HTMX_ELEMENT(box), css);
		clawt_web_add(box, spend_span(clawt_web_member(card, "label", ""),
					      "spend-card-label"));
		clawt_web_add(box, spend_span(clawt_web_member(card, "value", ""),
					      "spend-card-value"));
		if (detail != NULL)
			clawt_web_add(box, spend_span(detail, "spend-card-detail"));

		htmx_node_add_child(HTMX_NODE(row), HTMX_NODE(box));
	}

	return HTMX_ELEMENT(g_steal_pointer(&row));
}

/* ── The trend ───────────────────────────────────────────────────── */

/*
 * The axis' step: the smallest of 1, 2, 2.5 and 5 times a power of ten
 * that splits @max into at most TREND_TICKS steps.  Geometry, not a
 * figure anybody reads as a total, so it is the client's to choose.
 */
static gint64
spend_tick_step(
	gint64 max
){
	static const gint64 tenths[] = { 10, 20, 25, 50, 100 };
	gint64 raw = MAX((max + TREND_TICKS - 1) / TREND_TICKS, 1);
	gint64 mag = 1;
	guint i;

	while (mag <= raw / 10)
		mag *= 10;

	for (i = 0; i < G_N_ELEMENTS(tenths); i++) {
		gint64 step = tenths[i] * mag / 10;

		if (step >= raw)
			return MAX(step, 1);
	}

	return mag * 10;
}

/*
 * A bar's top segment: a rectangle with its two top corners rounded,
 * anchored square on the segment below it (or on the baseline).
 */
static HtmxNode *
spend_rounded_top(
	gdouble x,
	gdouble y,
	gdouble w,
	gdouble h
){
	HtmxNode *path = spend_node("path", NULL);
	gdouble r = MIN(TREND_RADIUS, MIN(w / 2.0, h));
	gchar x0[G_ASCII_DTOSTR_BUF_SIZE];
	gchar xr[G_ASCII_DTOSTR_BUF_SIZE];
	gchar xw[G_ASCII_DTOSTR_BUF_SIZE];
	gchar xwr[G_ASCII_DTOSTR_BUF_SIZE];
	gchar y0[G_ASCII_DTOSTR_BUF_SIZE];
	gchar yr[G_ASCII_DTOSTR_BUF_SIZE];
	gchar yh[G_ASCII_DTOSTR_BUF_SIZE];
	g_autofree gchar *d = NULL;

	g_ascii_formatd(x0, sizeof x0, "%.1f", x);
	g_ascii_formatd(xr, sizeof xr, "%.1f", x + r);
	g_ascii_formatd(xw, sizeof xw, "%.1f", x + w);
	g_ascii_formatd(xwr, sizeof xwr, "%.1f", x + w - r);
	g_ascii_formatd(y0, sizeof y0, "%.1f", y);
	g_ascii_formatd(yr, sizeof yr, "%.1f", y + r);
	g_ascii_formatd(yh, sizeof yh, "%.1f", y + h);

	/* up the left side, round the corner, across, round, down */
	d = g_strdup_printf("M%s %sV%sQ%s %s %s %sH%sQ%s %s %s %sV%sZ",
			    x0, yh, yr,
			    x0, y0, xr, y0,
			    xwr,
			    xw, y0, xw, yr,
			    yh);
	htmx_element_set_attribute(HTMX_ELEMENT(path), "d", d);

	return path;
}

/* What a day's hover says: the day, its total, and each series' part. */
static gchar *
spend_day_text(
	JsonObject *day,
	JsonArray  *series
){
	GString *text = g_string_new(NULL);
	JsonArray *values = clawt_web_member_array(day, "values");
	JsonArray *shares = clawt_web_member_array(day, "shares");
	gint64 turns = clawt_web_member_int(day, "turns", 0);
	gint64 unpriced = clawt_web_member_int(day, "unpriced_turns", 0);
	guint i;

	g_string_append_printf(text, "%s \xc2\xb7 %s",
			       clawt_web_member(day, "label", "?"),
			       clawt_web_member(day, "cost", "?"));

	if (turns == 0) {
		g_string_append(text, "\nNothing ran");
		return g_string_free(text, FALSE);
	}

	g_string_append_printf(text, "\n%" G_GINT64_FORMAT " turn%s",
			       turns, turns == 1 ? "" : "s");
	if (unpriced > 0)
		g_string_append_printf(text, ", %" G_GINT64_FORMAT " unpriced",
				       unpriced);

	/* a single series is the day itself: its line would say it twice */
	if (series == NULL || json_array_get_length(series) < 2)
		return g_string_free(text, FALSE);

	for (i = 0; i < json_array_get_length(series); i++) {
		JsonObject *one = json_array_get_object_element(series, i);
		gint64 value = spend_int_at(values, i);
		const gchar *share = spend_string_at(shares, i);
		g_autofree gchar *cost = NULL;

		if (value <= 0)
			continue;

		cost = clawt_usage_format_cost(value);
		g_string_append_printf(text, "\n%s  %s  (%s)",
				       clawt_web_member(one, "label", "?"), cost,
				       share != NULL ? share : "");
	}

	return g_string_free(text, FALSE);
}

/* A horizontal rule across the plot at @y. */
static void
spend_trend_line(
	HtmxNode    *svg,
	const gchar *css,
	gdouble      y
){
	HtmxNode *line = spend_node("line", css);

	spend_attr_num(line, "x1", TREND_LEFT);
	spend_attr_num(line, "x2", TREND_W - TREND_RIGHT);
	spend_attr_num(line, "y1", y);
	spend_attr_num(line, "y2", y);
	clawt_web_add(svg, line);
}

/* The cost axis: a faint line and a figure per step, the baseline firm. */
static void
spend_trend_axis(
	HtmxNode *svg,
	gint64    top,
	gint64    step
){
	gdouble plot_h = TREND_H - TREND_TOP - TREND_BOTTOM;
	gint64 tick;

	/* nothing priced: only the baseline, and no figure to scale by */
	if (step <= 0 || top <= 0) {
		spend_trend_line(svg, "spend-base", TREND_H - TREND_BOTTOM);
		return;
	}

	for (tick = 0; tick <= top; tick += step) {
		HtmxNode *label = spend_node("text", "spend-tick");
		g_autofree gchar *money = clawt_usage_format_cost(tick);
		gdouble y = TREND_TOP + plot_h -
			    plot_h * (gdouble)tick / (gdouble)top;

		spend_trend_line(svg, tick == 0 ? "spend-base" : "spend-grid", y);

		spend_attr_num(label, "x", TREND_LEFT - 8);
		spend_attr_num(label, "y", y + 4);
		htmx_element_set_attribute(HTMX_ELEMENT(label), "text-anchor",
					   "end");
		htmx_node_set_text_content(label, money);
		clawt_web_add(svg, label);
	}
}

/*
 * One day: a hit area the height of the plot, then its segments stacked
 * in series order from the baseline -- the top one rounded -- or a dot
 * on the baseline when the day had nothing priced.  Each segment says
 * its own series first, then the day.
 */
static void
spend_trend_day(
	HtmxNode         *svg,
	const SpendQuery *q,
	JsonObject       *day,
	JsonArray        *series,
	gdouble           slot_x,
	gdouble           slot_w,
	gdouble           bar_h
){
	HtmxNode *group = spend_node("g", "spend-day");
	HtmxNode *hit = spend_node("rect", "spend-hit");
	JsonArray *parts = clawt_web_member_array(day, "parts");
	JsonArray *values = clawt_web_member_array(day, "values");
	JsonArray *shares = clawt_web_member_array(day, "shares");
	g_autofree gchar *text = spend_day_text(day, series);
	gdouble base = TREND_H - TREND_BOTTOM;
	gdouble w = MIN(TREND_BAR, MAX(slot_w * 0.68, 1.0));
	gdouble x = slot_x + (slot_w - w) / 2.0;
	gdouble y = base;
	gint top_index = -1;
	gint64 running = 0;
	guint n = series != NULL ? json_array_get_length(series) : 0;
	guint i;

	spend_svg_title(group, text);

	spend_attr_num(hit, "x", slot_x);
	spend_attr_num(hit, "y", TREND_TOP);
	spend_attr_num(hit, "width", slot_w);
	spend_attr_num(hit, "height", base - TREND_TOP);
	clawt_web_add(group, hit);

	/* the last series with a part is the one that wears the rounding */
	for (i = 0; i < n; i++)
		if (spend_int_at(parts, i) > 0)
			top_index = (gint)i;

	if (bar_h < 0.5 || top_index < 0) {
		HtmxNode *dot = spend_node("circle",
			clawt_web_member_int(day, "turns", 0) > 0
				? "spend-dot-unpriced" : "spend-dot");

		spend_attr_num(dot, "cx", slot_x + slot_w / 2.0);
		spend_attr_num(dot, "cy", base);
		spend_attr_num(dot, "r", MIN(2.5, MAX(slot_w / 3.0, 1.0)));
		clawt_web_add(group, dot);
		clawt_web_add(svg, group);
		return;
	}

	for (i = 0; i < n; i++) {
		JsonObject *one = json_array_get_object_element(series, i);
		gint64 part = spend_int_at(parts, i);
		const gchar *key = clawt_web_member(one, "key", NULL);
		const gchar *color = spend_color(clawt_web_member(one, "color", NULL));
		const gchar *share = spend_string_at(shares, i);
		HtmxNode *seg;
		gdouble top;
		gdouble h;
		g_autofree gchar *money = NULL;
		g_autofree gchar *hover = NULL;

		if (part <= 0)
			continue;

		/*
		 * Cumulative, so the segments meet exactly and add up to the
		 * day's height whatever the rounding of each.
		 */
		running += part;
		top = base - bar_h * (gdouble)running / 1000.0;
		h = y - top;

		if ((gint)i == top_index) {
			seg = spend_rounded_top(x, top, w, h);
		} else {
			seg = spend_node("rect", NULL);
			spend_attr_num(seg, "x", x);
			spend_attr_num(seg, "y", top);
			spend_attr_num(seg, "width", w);
			spend_attr_num(seg, "height", h);
		}
		htmx_element_add_class(HTMX_ELEMENT(seg), "spend-seg");

		if (q->tag != NULL)
			htmx_element_add_class(HTMX_ELEMENT(seg),
				g_strcmp0(key, q->tag) == 0 ? "is-hi" : "is-dim");

		if (color != NULL)
			htmx_element_set_attribute(HTMX_ELEMENT(seg), "fill", color);

		money = clawt_usage_format_cost(spend_int_at(values, i));
		hover = g_strdup_printf("%s: %s (%s)\n\n%s",
					clawt_web_member(one, "label", "?"), money,
					share != NULL ? share : "", text);
		spend_svg_title(seg, hover);
		clawt_web_add(group, seg);

		y = top;
	}

	clawt_web_add(svg, group);
}

/*
 * The legend: a chip per series.  On a trend by tag a chip highlights
 * that tag (and the highlighted one clears it); on a trend by agent it
 * narrows the page to the agent's tags, as its breakdown row does.  A
 * single series -- the day's total -- needs no legend.
 */
static HtmxElement *
spend_legend(
	const SpendQuery *q,
	JsonArray        *series,
	const gchar      *by
){
	g_autoptr(HtmxDiv) legend = htmx_div_new();
	gboolean by_tag = g_strcmp0(by, "day,tag") == 0;
	gboolean by_agent = g_strcmp0(by, "day,agent") == 0;
	guint i;

	htmx_element_add_class(HTMX_ELEMENT(legend), "spend-legend");

	for (i = 0; series != NULL && i < json_array_get_length(series); i++) {
		JsonObject *one = json_array_get_object_element(series, i);
		const gchar *key = clawt_web_member(one, "key", NULL);
		gboolean pickable = key != NULL && !spend_is_reserved(key);
		gboolean on = q->tag != NULL && g_strcmp0(q->tag, key) == 0;
		HtmxNode *item;

		if (pickable && by_tag) {
			SpendQuery next = *q;

			next.tag = on ? NULL : (gchar *)key;
			item = HTMX_NODE(spend_link(&next, "spend-legend-item", on));
			htmx_element_set_attribute(HTMX_ELEMENT(item), "title",
				on ? "Show every tag" : "Highlight this tag in the trend");
		} else if (pickable && by_agent) {
			SpendQuery next = spend_narrowed(q, key);

			item = HTMX_NODE(spend_link(&next, "spend-legend-item", FALSE));
			htmx_element_set_attribute(HTMX_ELEMENT(item), "title",
						   "This agent's spend by tag");
		} else {
			item = HTMX_NODE(htmx_span_new());
			htmx_element_add_class(HTMX_ELEMENT(item), "spend-legend-item");
		}

		clawt_web_add(item, spend_chip(clawt_web_member(one, "color", NULL)));
		clawt_web_add(item, spend_span(clawt_web_member(one, "label", "?"),
					       NULL));
		clawt_web_add(legend, item);
	}

	return HTMX_ELEMENT(g_steal_pointer(&legend));
}

static HtmxElement *
spend_trend(
	const SpendQuery *q,
	JsonObject       *trend
){
	g_autoptr(HtmxElement) box = HTMX_ELEMENT(htmx_section_new());
	HtmxNode *svg = spend_node("svg", "spend-trend-svg");
	HtmxNode *scroll = spend_node("div", "spend-trend-scroll");
	JsonArray *days = clawt_web_member_array(trend, "days");
	JsonArray *series = clawt_web_member_array(trend, "series");
	gint64 max = clawt_web_member_int(trend, "max_micros", 0);
	guint n = days != NULL ? json_array_get_length(days) : 0;
	gdouble plot_w = TREND_W - TREND_LEFT - TREND_RIGHT;
	gdouble plot_h = TREND_H - TREND_TOP - TREND_BOTTOM;
	gdouble slot_w = n > 0 ? plot_w / (gdouble)n : plot_w;
	gint64 step = max > 0 ? spend_tick_step(max) : 0;
	gint64 top = step > 0 ? ((max + step - 1) / step) * step : 0;
	guint every = MAX((n + TREND_LABELS - 1) / TREND_LABELS, 1);
	g_autofree gchar *view_box = g_strdup_printf("0 0 %d %d", TREND_W,
						     TREND_H);
	g_autofree gchar *aria = g_strdup_printf(
		"Spend per day, %s",
		clawt_usage_chart_period_label(q->period));
	guint i;

	htmx_element_add_class(box, "spend-box");
	htmx_element_add_class(box, "spend-trend");
	clawt_web_add(box, clawt_web_text("Per day", "spend-box-title"));

	htmx_element_set_attribute(HTMX_ELEMENT(svg), "viewBox", view_box);
	htmx_element_set_attribute(HTMX_ELEMENT(svg), "role", "img");
	htmx_element_set_attribute(HTMX_ELEMENT(svg), "aria-label", aria);
	htmx_element_set_attribute(HTMX_ELEMENT(svg), "xmlns",
				   "http://www.w3.org/2000/svg");

	spend_trend_axis(svg, top, step);

	for (i = 0; i < n; i++) {
		JsonObject *day = json_array_get_object_element(days, i);
		gint64 bar = clawt_web_member_int(day, "bar", 0);
		gdouble slot_x = TREND_LEFT + slot_w * (gdouble)i;
		/*
		 * The model's bar is against the dearest day; the axis is
		 * against the step above it, so the bar is scaled down by
		 * the same ratio the ticks are.
		 */
		gdouble bar_h = top > 0
			? plot_h * (gdouble)bar * (gdouble)max /
			  (1000.0 * (gdouble)top)
			: 0.0;

		spend_trend_day(svg, q, day, series, slot_x, slot_w, bar_h);

		/* a label every few days, always including the newest */
		if ((n - 1 - i) % every == 0) {
			HtmxNode *label = spend_node("text", "spend-day-label");

			spend_attr_num(label, "x", slot_x + slot_w / 2.0);
			spend_attr_num(label, "y", TREND_H - 8);
			htmx_element_set_attribute(HTMX_ELEMENT(label),
						   "text-anchor", "middle");
			htmx_node_set_text_content(label,
				clawt_web_member(day, "label", ""));
			clawt_web_add(svg, label);
		}
	}

	clawt_web_add(scroll, svg);
	clawt_web_add(box, scroll);

	if (series != NULL && json_array_get_length(series) > 1)
		clawt_web_add(box, spend_legend(q, series,
						clawt_web_member(trend, "by", NULL)));

	return g_steal_pointer(&box);
}

/* ── The breakdown ───────────────────────────────────────────────── */

/* The right-hand side of a row: its figures and its bar's track. */
static void
spend_row_tail(
	HtmxNode    *row,
	JsonObject  *figures,
	HtmxNode    *fill
){
	HtmxNode *track = spend_node("span", "spend-track");

	clawt_web_add(row, spend_span(clawt_web_member(figures, "cost", ""),
				      "spend-row-cost"));
	clawt_web_add(row, spend_span(clawt_web_member(figures, "share", ""),
				      "spend-row-share"));
	clawt_web_add(track, fill);
	clawt_web_add(row, track);
}

/*
 * One row: chip, label and subtitle, cost and share, and its bar
 * underneath.  A link when clicking it does something: on Agents it
 * narrows to the agent's tags, on Tags it highlights the tag.
 */
static HtmxElement *
spend_row(
	const SpendQuery *q,
	JsonObject       *row,
	const gchar      *by
){
	const gchar *key = clawt_web_member(row, "key", NULL);
	const gchar *color = clawt_web_member(row, "color", NULL);
	const gchar *subtitle = clawt_web_member(row, "subtitle", NULL);
	gboolean pickable = key != NULL && !spend_is_reserved(key);
	gboolean on = q->tag != NULL && g_strcmp0(q->tag, key) == 0;
	HtmxNode *item;
	HtmxNode *main_part = spend_node("span", "spend-row-main");

	if (pickable && g_strcmp0(by, "agent") == 0) {
		SpendQuery next = spend_narrowed(q, key);

		item = HTMX_NODE(spend_link(&next, "spend-row", FALSE));
		htmx_element_set_attribute(HTMX_ELEMENT(item), "title",
					   "This agent's spend by tag");
	} else if (pickable && g_strcmp0(by, "tag") == 0) {
		SpendQuery next = *q;

		next.tag = on ? NULL : (gchar *)key;
		item = HTMX_NODE(spend_link(&next, "spend-row", on));
		htmx_element_set_attribute(HTMX_ELEMENT(item), "title",
			on ? "Show every tag" : "Highlight this tag in the trend");
	} else {
		item = spend_node("div", "spend-row");
	}

	clawt_web_add(item, spend_chip(color));
	clawt_web_add(main_part, spend_span(clawt_web_member(row, "label", "?"),
					    "spend-row-label"));
	if (subtitle != NULL)
		clawt_web_add(main_part, spend_span(subtitle, "spend-row-sub"));
	clawt_web_add(item, main_part);
	spend_row_tail(item, row, HTMX_NODE(spend_fill(
		clawt_web_member_int(row, "bar", 0), spend_color(color),
		"spend-fill")));

	return HTMX_ELEMENT(item);
}

static HtmxElement *
spend_rows(
	const SpendQuery *q,
	JsonObject       *model,
	const gchar      *title,
	const gchar      *note
){
	g_autoptr(HtmxElement) box = HTMX_ELEMENT(htmx_section_new());
	g_autoptr(HtmxDiv) list = htmx_div_new();
	JsonArray *rows = clawt_web_member_array(model, "rows");
	const gchar *by = clawt_web_member(model, "by", NULL);
	guint i;

	htmx_element_add_class(box, "spend-box");
	clawt_web_add(box, clawt_web_text(title, "spend-box-title"));
	if (note != NULL)
		clawt_web_add(box, clawt_web_text(note, "spend-box-note"));

	htmx_element_add_class(HTMX_ELEMENT(list), "spend-rows");
	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++)
		clawt_web_add(list, spend_row(q, json_array_get_object_element(rows, i),
					      by));
	htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(list));

	return g_steal_pointer(&box);
}

/*
 * A set of several tags is all of them at once: its bar is striped in
 * their colours, in equal hard-edged parts.  NULL when none is a colour.
 */
static gchar *
spend_set_background(
	JsonArray *colors
){
	GString *css = g_string_new(NULL);
	guint n = colors != NULL ? json_array_get_length(colors) : 0;
	guint k;

	for (k = 0; k < n; k++) {
		const gchar *color = spend_color(spend_string_at(colors, k));

		if (color == NULL)
			continue;

		g_string_append_printf(css, "%s%s %u%% %u%%",
				       css->len > 0 ? "," : "", color,
				       k * 100 / n, (k + 1) * 100 / n);
	}

	if (css->len == 0) {
		g_string_free(css, TRUE);
		return NULL;
	}

	g_string_prepend(css, "linear-gradient(90deg,");
	g_string_append_c(css, ')');

	return g_string_free(css, FALSE);
}

/* The colour @set gives column @key, or NULL when the set lacks it. */
static const gchar *
spend_set_holds(
	JsonObject  *set,
	const gchar *key
){
	JsonArray *tags = clawt_web_member_array(set, "tags");
	JsonArray *colors = clawt_web_member_array(set, "colors");
	guint t;

	for (t = 0; tags != NULL && t < json_array_get_length(tags); t++)
		if (g_strcmp0(spend_string_at(tags, t), key) == 0)
			return spend_color(spend_string_at(colors, t));

	return NULL;
}

/* One set's dots: a circle per column, filled where it holds the tag. */
static HtmxNode *
spend_set_dots(
	JsonObject *set,
	GPtrArray  *columns
){
	HtmxNode *dots = spend_node("svg", "spend-set-dots");
	guint cols = MAX(columns->len, 1);
	g_autofree gchar *width = g_strdup_printf("%u", cols * SET_COL);
	g_autofree gchar *view_box = g_strdup_printf("0 0 %u %d", cols * SET_COL,
						     SET_COL);
	gint first = -1;
	gint last = -1;
	guint c;

	htmx_element_set_attribute(HTMX_ELEMENT(dots), "viewBox", view_box);
	htmx_element_set_attribute(HTMX_ELEMENT(dots), "width", width);
	htmx_element_set_attribute(HTMX_ELEMENT(dots), "height", "16");
	htmx_element_set_attribute(HTMX_ELEMENT(dots), "xmlns",
				   "http://www.w3.org/2000/svg");

	/* the span the joining line covers, drawn under the dots */
	for (c = 0; c < columns->len; c++)
		if (spend_set_holds(set, clawt_web_member(
			g_ptr_array_index(columns, c), "key", NULL)) != NULL) {
			if (first < 0)
				first = (gint)c;
			last = (gint)c;
		}

	if (first >= 0 && last > first) {
		HtmxNode *line = spend_node("line", "spend-set-line");

		spend_attr_num(line, "x1", first * SET_COL + SET_COL / 2.0);
		spend_attr_num(line, "x2", last * SET_COL + SET_COL / 2.0);
		spend_attr_num(line, "y1", SET_COL / 2.0);
		spend_attr_num(line, "y2", SET_COL / 2.0);
		clawt_web_add(dots, line);
	}

	for (c = 0; c < columns->len; c++) {
		const gchar *key = clawt_web_member(g_ptr_array_index(columns, c),
						    "key", NULL);
		const gchar *color = spend_set_holds(set, key);
		HtmxNode *dot = spend_node("circle", color != NULL ? "spend-set-on"
								   : "spend-set-off");

		spend_attr_num(dot, "cx", c * SET_COL + SET_COL / 2.0);
		spend_attr_num(dot, "cy", SET_COL / 2.0);
		spend_attr_num(dot, "r", SET_DOT);
		if (color != NULL)
			htmx_element_set_attribute(HTMX_ELEMENT(dot), "fill", color);
		spend_svg_title(dot, key);
		clawt_web_add(dots, dot);
	}

	return dots;
}

/*
 * The tag-set matrix (UpSet): a column per tag, a row per exact set of
 * tags that had turns, a filled dot where the set holds the tag and a
 * line joining them -- what `clawtilla cost --chart` prints.  The
 * columns are the breakdown's tags, in its order, so they read across
 * from the rows above.
 */
static HtmxElement *
spend_sets(
	JsonObject *model
){
	g_autoptr(HtmxElement) box = HTMX_ELEMENT(htmx_section_new());
	g_autoptr(HtmxDiv) list = htmx_div_new();
	g_autoptr(GPtrArray) columns = g_ptr_array_new();
	JsonArray *rows = clawt_web_member_array(model, "rows");
	JsonArray *sets = clawt_web_member_array(model, "sets");
	guint i;

	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
		JsonObject *row = json_array_get_object_element(rows, i);
		const gchar *key = clawt_web_member(row, "key", NULL);

		if (key != NULL && !spend_is_reserved(key) &&
		    g_strcmp0(key, "untagged") != 0)
			g_ptr_array_add(columns, row);
	}

	htmx_element_add_class(box, "spend-box");
	htmx_element_add_class(box, "spend-upset");
	clawt_web_add(box, clawt_web_text("Tag sets", "spend-box-title"));
	clawt_web_add(box, clawt_web_text(
		"Each turn once, under the exact set of tags it had: these add "
		"up to the total.", "spend-box-note"));

	htmx_element_add_class(HTMX_ELEMENT(list), "spend-rows");

	for (i = 0; sets != NULL && i < json_array_get_length(sets); i++) {
		JsonObject *set = json_array_get_object_element(sets, i);
		HtmxNode *row = spend_node("div", "spend-row");
		g_autofree gchar *background = spend_set_background(
			clawt_web_member_array(set, "colors"));

		htmx_element_add_class(HTMX_ELEMENT(row), "spend-set");
		clawt_web_add(row, spend_set_dots(set, columns));
		clawt_web_add(row, spend_span(clawt_web_member(set, "label", "?"),
					      "spend-row-label"));
		spend_row_tail(row, set, HTMX_NODE(spend_fill(
			clawt_web_member_int(set, "bar", 0), background,
			"spend-fill")));
		clawt_web_add(list, row);
	}

	htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(list));

	return g_steal_pointer(&box);
}

/* An agent's bar, split by its tags, as long as its own `bar`. */
static HtmxNode *
spend_agent_stack(
	JsonObject *agent
){
	HtmxNode *stack = HTMX_NODE(spend_fill(clawt_web_member_int(agent, "bar", 0),
					       NULL, "spend-stack"));
	JsonArray *segments = clawt_web_member_array(agent, "segments");
	guint s;

	for (s = 0; segments != NULL && s < json_array_get_length(segments); s++) {
		JsonObject *seg = json_array_get_object_element(segments, s);
		gint64 width = clawt_web_member_int(seg, "width", 0);
		HtmxSpan *part;
		g_autofree gchar *hover = NULL;

		if (width <= 0)
			continue;

		hover = g_strdup_printf("%s: %s (%s of %s's)",
					clawt_web_member(seg, "label", "?"),
					clawt_web_member(seg, "cost", ""),
					clawt_web_member(seg, "share", ""),
					clawt_web_member(agent, "label", "?"));
		part = spend_fill(width,
				  spend_color(clawt_web_member(seg, "color", NULL)),
				  "spend-stack-part");
		htmx_element_set_attribute(HTMX_ELEMENT(part), "title", hover);
		clawt_web_add(stack, part);
	}

	return stack;
}

/*
 * Agents × tags: an agent per row, its bar split by its tags.  The
 * name narrows the page to that agent; narrowed, it is plain text.
 */
static HtmxElement *
spend_agents(
	const SpendQuery *q,
	JsonObject       *model
){
	g_autoptr(HtmxElement) box = HTMX_ELEMENT(htmx_section_new());
	g_autoptr(HtmxDiv) list = htmx_div_new();
	g_autoptr(HtmxDiv) legend = htmx_div_new();
	JsonArray *agents = clawt_web_member_array(model, "agents");
	JsonArray *keys = clawt_web_member_array(model, "legend");
	guint i;

	htmx_element_add_class(box, "spend-box");
	clawt_web_add(box, clawt_web_text("Agents by tag", "spend-box-title"));
	clawt_web_add(box, clawt_web_text(
		"A turn with two tags is drawn half under each; the share "
		"beside a tag is what it cost against the agent, so those "
		"overlap.", "spend-box-note"));

	htmx_element_add_class(HTMX_ELEMENT(legend), "spend-legend");
	for (i = 0; keys != NULL && i < json_array_get_length(keys); i++) {
		JsonObject *one = json_array_get_object_element(keys, i);
		HtmxSpan *item = htmx_span_new();

		htmx_element_add_class(HTMX_ELEMENT(item), "spend-legend-item");
		clawt_web_add(item, spend_chip(clawt_web_member(one, "color", NULL)));
		clawt_web_add(item, spend_span(clawt_web_member(one, "label", "?"),
					       NULL));
		clawt_web_add(legend, item);
	}
	htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(legend));

	htmx_element_add_class(HTMX_ELEMENT(list), "spend-rows");

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		JsonObject *agent = json_array_get_object_element(agents, i);
		const gchar *key = clawt_web_member(agent, "key", NULL);
		const gchar *subtitle = clawt_web_member(agent, "subtitle", NULL);
		HtmxNode *row = spend_node("div", "spend-row");
		HtmxNode *main_part = spend_node("span", "spend-row-main");
		HtmxNode *name;

		htmx_element_add_class(HTMX_ELEMENT(row), "spend-agent");
		clawt_web_add(row, spend_chip(clawt_web_member(agent, "color", NULL)));

		if (q->agent == NULL && key != NULL && !spend_is_reserved(key)) {
			SpendQuery next = spend_narrowed(q, key);

			name = HTMX_NODE(spend_link(&next, "spend-row-label", FALSE));
			htmx_element_set_attribute(HTMX_ELEMENT(name), "title",
						   "Only this agent");
			htmx_node_set_text_content(name,
				clawt_web_member(agent, "label", "?"));
		} else {
			name = HTMX_NODE(spend_span(clawt_web_member(agent, "label", "?"),
						    "spend-row-label"));
		}
		clawt_web_add(main_part, name);
		if (subtitle != NULL)
			clawt_web_add(main_part, spend_span(subtitle, "spend-row-sub"));
		clawt_web_add(row, main_part);
		spend_row_tail(row, agent, spend_agent_stack(agent));
		clawt_web_add(list, row);
	}

	htmx_node_add_child(HTMX_NODE(box), HTMX_NODE(list));

	return g_steal_pointer(&box);
}

/* ── The panel ───────────────────────────────────────────────────── */

/*
 * Everything under the title, from a built model (or the sentence that
 * says why there is none).  Pure: no daemon here, so the test draws it
 * from canned replies.
 */
static HtmxElement *
spend_render_panel(
	const SpendQuery *q,
	JsonObject       *model,
	const gchar      *error
){
	g_autoptr(HtmxDiv) panel = htmx_div_new();
	g_autofree gchar *self_url = spend_url(q, TRUE);
	const gchar *by = clawt_web_member(model, "by", NULL);
	JsonObject *trend = clawt_web_member_object(model, "trend");
	JsonArray *rows = clawt_web_member_array(model, "rows");
	const gchar *note = clawt_web_member(model, "note", NULL);

	htmx_element_set_id(HTMX_ELEMENT(panel), SPEND_PANEL_ID);
	htmx_element_add_class(HTMX_ELEMENT(panel), "spend");
	htmx_element_set_attribute(HTMX_ELEMENT(panel), "hx-get", self_url);
	htmx_element_set_attribute(HTMX_ELEMENT(panel), "hx-trigger",
				   SPEND_TRIGGER);
	htmx_element_set_attribute(HTMX_ELEMENT(panel), "hx-swap", "outerHTML");

	clawt_web_add(panel, spend_controls(q));
	if (q->agent != NULL)
		clawt_web_add(panel, spend_filter(q));

	if (model == NULL) {
		/* the daemon's sentence, verbatim */
		clawt_web_add(panel, clawt_web_empty(
			"The spend figures are unavailable",
			error != NULL ? error : "The daemon did not answer."));
		return HTMX_ELEMENT(g_steal_pointer(&panel));
	}

	clawt_web_add(panel, spend_cards(model));

	if (trend != NULL)
		clawt_web_add(panel, spend_trend(q, trend));

	if (rows == NULL || json_array_get_length(rows) == 0) {
		clawt_web_add(panel, clawt_web_empty(
			"Nothing was spent in this period",
			"A turn's cost is recorded when the agent answers."));
	} else if (g_strcmp0(by, "tag") == 0) {
		clawt_web_add(panel, spend_rows(q, model, "By tag",
			"A turn counts under each of its tags, so these overlap. "
			"Pick one to light it up in the chart."));
		clawt_web_add(panel, spend_sets(model));
	} else if (g_strcmp0(by, "agent,tag") == 0) {
		clawt_web_add(panel, spend_agents(q, model));
	} else if (g_strcmp0(by, "agent") == 0) {
		clawt_web_add(panel, spend_rows(q, model, "By agent",
			"Pick an agent to see its spend by tag."));
	} else {
		clawt_web_add(panel, spend_rows(q, model,
			clawt_usage_chart_view_label(q->view), NULL));
	}

	/* the turns a total leaves out, said where nobody misses it */
	if (note != NULL)
		clawt_web_add(panel, clawt_web_notice(note, NULL));

	{
		g_autoptr(HtmxDiv) foot = htmx_div_new();
		g_autoptr(HtmxA) ledger = htmx_a_new_with_href("/settings/spending");

		htmx_element_add_class(HTMX_ELEMENT(foot), "spend-foot");
		htmx_node_set_text_content(HTMX_NODE(ledger),
			"The ledger and its CSV are in Settings \xe2\x86\x92 Spending");
		htmx_node_add_child(HTMX_NODE(foot), HTMX_NODE(ledger));
		htmx_node_add_child(HTMX_NODE(panel), HTMX_NODE(foot));
	}

	return HTMX_ELEMENT(g_steal_pointer(&panel));
}

/* ── Reading ─────────────────────────────────────────────────────── */

static JsonNode *
spend_ledger(
	ClawtWebApp *app,
	gint64       since,
	const gchar *by,
	const gchar *agent,
	GError     **error
){
	return clawt_web_app_request(app, "usage.ledger",
				     clawt_usage_ledger_payload(since, by, agent),
				     error);
}

/*
 * Agent id to colour, from the fleet's agent list: the faces every
 * other page paints, so an agent is the same colour here.
 */
static JsonObject *
spend_agent_colors(
	ClawtWebApp *app
){
	g_autoptr(JsonNode) reply = clawt_web_app_call(app, "agent.list", NULL);
	JsonArray *agents = clawt_web_member_array(clawt_web_root(reply), "agents");
	JsonObject *colors = json_object_new();
	guint i;

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		JsonObject *one = json_array_get_object_element(agents, i);
		const gchar *id = clawt_web_member(one, "id", NULL);
		const gchar *color = clawt_web_member(one, "color", NULL);

		if (id != NULL && color != NULL && *color != '\0' &&
		    !json_object_has_member(colors, id))
			json_object_set_string_member(colors, id, color);
	}

	return colors;
}

/*
 * The two reads and the model.  The trend asks for the view's own `by`;
 * a daemon before 0.86.0 refuses `day,tag` and `day,agent` with
 * INVALID_ARGUMENT, and then the day totals are the one series.  A
 * trend that fails otherwise is left out rather than failing the page.
 */
static JsonNode *
spend_read(
	ClawtWebApp      *app,
	const SpendQuery *q,
	gchar           **error_text
){
	gint64 since = clawt_usage_chart_period_since(
		q->period, g_get_real_time() / G_USEC_PER_SEC);
	const gchar *trend_by = clawt_usage_chart_view_trend_by(q->view);
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) trend_error = NULL;
	g_autoptr(JsonNode) breakdown = NULL;
	g_autoptr(JsonNode) trend = NULL;
	g_autoptr(JsonObject) colors = NULL;

	breakdown = spend_ledger(app, since, clawt_usage_chart_view_by(q->view),
				 q->agent, &error);
	if (breakdown == NULL || clawt_web_root(breakdown) == NULL) {
		*error_text = g_strdup(error != NULL ? error->message : NULL);
		return NULL;
	}

	trend = spend_ledger(app, since, trend_by, q->agent, &trend_error);
	if (trend == NULL &&
	    g_error_matches(trend_error, CLAWT_ERROR,
			    CLAWT_ERROR_INVALID_ARGUMENT) &&
	    g_strcmp0(trend_by, "day") != 0) {
		g_clear_error(&trend_error);
		trend = spend_ledger(app, since, "day", q->agent, &trend_error);
	}

	colors = spend_agent_colors(app);

	return clawt_usage_chart_model(clawt_web_root(breakdown),
				       clawt_web_root(trend), colors);
}

static HtmxElement *
spend_panel(
	ClawtWebApp      *app,
	const SpendQuery *q
){
	g_autofree gchar *error = NULL;
	g_autoptr(JsonNode) model = spend_read(app, q, &error);

	return spend_render_panel(q, clawt_web_root(model), error);
}

HtmxElement *
clawt_web_spend_body(
	ClawtWebApp *app,
	const gchar *agent_id,
	HtmxRequest *request
){
	g_autoptr(HtmxElement) view = HTMX_ELEMENT(htmx_main_new());
	g_autoptr(HtmxDiv) pad = htmx_div_new();
	SpendQuery q;

	spend_query_from_request(&q, request, agent_id);

	htmx_element_add_class(view, "view");
	htmx_element_add_class(HTMX_ELEMENT(pad), "view-pad");

	clawt_web_add(pad, clawt_web_section_title("Spend"));
	clawt_web_add(pad, clawt_web_text(
		"What the fleet spent, by kind of work, by agent, by model and "
		"by what started it. Hover a day for its breakdown.", "lede"));
	clawt_web_add(pad, spend_panel(app, &q));
	htmx_node_add_child(HTMX_NODE(view), HTMX_NODE(pad));

	spend_query_clear(&q);

	return g_steal_pointer(&view);
}

/* ── Routes ──────────────────────────────────────────────────────── */

/* The panel alone, for htmx to swap and for the stream to refresh. */
static HtmxResponse *
on_spend_fragment(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	g_autoptr(HtmxElement) panel = NULL;
	SpendQuery q;

	(void)params;

	spend_query_from_request(&q, request,
				 htmx_request_get_query_param(request, "page"));
	panel = spend_panel(user_data, &q);
	spend_query_clear(&q);

	return clawt_web_fragment_response(panel);
}

/*
 * /spend on its own: the first agent's Spend page, because every tab
 * lives under one.  The query is carried across.
 */
static HtmxResponse *
on_spend_root(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	g_autoptr(JsonNode) reply = clawt_web_app_call(user_data, "agent.list",
						       NULL);
	JsonArray *agents = clawt_web_member_array(clawt_web_root(reply),
						   "agents");
	const gchar *id = NULL;
	const gchar *query = htmx_request_get_query(request);
	g_autofree gchar *base = NULL;
	g_autofree gchar *where = NULL;

	(void)params;

	if (agents != NULL && json_array_get_length(agents) > 0)
		id = clawt_web_member(json_array_get_object_element(agents, 0),
				      "id", NULL);

	if (id == NULL)
		return clawt_web_redirect(request, "/");

	base = clawt_web_agent_url(id, CLAWT_PAGE_SPEND);
	where = (query != NULL && query[0] != '\0')
		? g_strdup_printf("%s?%s", base, query) : g_strdup(base);

	return clawt_web_redirect(request, where);
}

void
clawt_web_register_spend(
	HtmxRouter  *router,
	ClawtWebApp *app
){
	htmx_router_get(router, "/f/spend", on_spend_fragment, app);
	htmx_router_get(router, "/spend", on_spend_root, app);
}
