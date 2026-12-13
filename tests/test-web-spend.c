/*
 * test-web-spend.c - The web Spend page, drawn from canned ledger replies
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Hermetic: no daemon, no browser.  The page's sources are included, as
 * test-web-schedule does, and spend_render_panel() is fed the model
 * clawt_usage_chart_model() builds from the usage.ledger replies under
 * tests/fixtures/usage-chart/ -- the same replies the library's own test
 * and the Android port read.  Every assertion is on the HTML a browser
 * would receive: the rows, their colours and bar lengths, the trend's
 * marks and hovers, the links that work with JavaScript off, and that a
 * hostile tag, model or agent reaches the page only escaped.
 *
 * TZ=UTC before anything reads the clock: the trend's days are local
 * dates.
 */

#include "clawtilla.h"

#include <glib.h>
#include <string.h>

#include "clawt-test-util.h"

#include "../clients/web/web-app.c"
#include "../clients/web/web-files.c"
#include "../clients/web/web-ui.c"
#include "../clients/web/web-style.c"
#include "../clients/web/web-spend.c"

/* The frame needs the fleet and the topbar; nothing here draws one. */
HtmxElement *
clawt_web_sidebar(ClawtWebApp *app, const gchar *selected, ClawtPage view,
                  const ClawtWebLook *look)
{
	(void)app;
	(void)selected;
	(void)view;
	(void)look;
	return HTMX_ELEMENT(htmx_div_new());
}

HtmxElement *
clawt_web_topbar(ClawtWebApp *app, const gchar *agent_id, ClawtPage view)
{
	(void)app;
	(void)agent_id;
	(void)view;
	return HTMX_ELEMENT(htmx_div_new());
}

/* ── Helpers ─────────────────────────────────────────────────────── */

/* A fixture under tests/fixtures/usage-chart/; owned by @parser. */
static JsonObject *
reply_named(
	const gchar *name,
	JsonParser  *parser
){
	g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES,
						  "usage-chart", name, NULL);
	g_autoptr(GError) error = NULL;

	if (!json_parser_load_from_file(parser, path, &error))
		g_error("%s: %s", path, error->message);

	return json_node_get_object(json_parser_get_root(parser));
}

static JsonObject *
parse_object(
	const gchar *text,
	JsonParser  *parser
){
	g_autoptr(GError) error = NULL;

	if (!json_parser_load_from_data(parser, text, -1, &error))
		g_error("%s", error->message);

	return json_node_get_object(json_parser_get_root(parser));
}

/* The view whose breakdown asks the ledger for @by. */
static guint
view_for(
	const gchar *by
){
	guint i;

	for (i = 0; i < clawt_usage_chart_view_count(); i++)
		if (g_strcmp0(clawt_usage_chart_view_by(i), by) == 0)
			return i;

	g_assert_not_reached();
	return 0;
}

/*
 * The panel's HTML for a breakdown and a trend fixture, the way the
 * page would draw it on ada's page with @agent and @tag in the query.
 */
static gchar *
render(
	const gchar *breakdown_file,
	const gchar *trend_file,
	const gchar *agent,
	const gchar *tag
){
	g_autoptr(JsonParser) bp = json_parser_new();
	g_autoptr(JsonParser) tp = json_parser_new();
	g_autoptr(JsonParser) cp = json_parser_new();
	JsonObject *breakdown = reply_named(breakdown_file, bp);
	JsonObject *trend = trend_file != NULL ? reply_named(trend_file, tp) : NULL;
	/* worker's colour is somebody's typing: it must not reach a style */
	JsonObject *colors = parse_object(
		"{\"chief\":\"#3584e4\",\"worker\":\"red;background:url(x)\"}", cp);
	g_autoptr(JsonNode) model = clawt_usage_chart_model(breakdown, trend,
							    colors);
	g_autoptr(HtmxElement) panel = NULL;
	SpendQuery q;

	q.period = clawt_usage_chart_period_default();
	q.view = view_for(json_object_get_string_member(breakdown, "by"));
	q.agent = (gchar *)agent;
	q.tag = (gchar *)tag;
	q.page = (gchar *)"ada";

	panel = spend_render_panel(&q, json_node_get_object(model), NULL);

	return htmx_element_render(panel);
}

static guint
count_of(
	const gchar *haystack,
	const gchar *needle
){
	guint n = 0;
	const gchar *p = haystack;

	while ((p = strstr(p, needle)) != NULL) {
		n++;
		p += strlen(needle);
	}

	return n;
}

#define assert_has(html, needle) \
	do { \
		if (strstr((html), (needle)) == NULL) \
			g_error("missing %s in:\n%s", (needle), (html)); \
	} while (0)

#define assert_lacks(html, needle) \
	do { \
		if (strstr((html), (needle)) != NULL) \
			g_error("unexpected %s in:\n%s", (needle), (html)); \
	} while (0)

/* ── Tags ────────────────────────────────────────────────────────── */

/*
 * The Tags view: cards, the per-tag rows in the library's colours and
 * lengths, the UpSet matrix, and a trend stacked by tag.
 */
static void
test_tags_view(void)
{
	g_autofree gchar *html = render("reply-tag.json", "reply-day-tag.json",
					NULL, NULL);

	/* the live panel: swapped whole, on the spend event, debounced */
	assert_has(html, "id=\"spend-panel\"");
	assert_has(html, "hx-trigger=\"sse:spend delay:1500ms\"");
	assert_lacks(html, "hx-trigger=\"every");

	/* the cards, in the library's words */
	assert_has(html, ">Total spend<");
	assert_has(html, ">$4.15<");
	assert_has(html, ">1 turn with no price<");
	assert_has(html, ">Untagged<");
	assert_has(html, ">$0.50 of $4.15<");

	/* feature is the longest row, in the fixed palette's first colour */
	assert_has(html, "class=\"spend-row-label\">feature<");
	assert_has(html, "background:#4e79a7");
	assert_has(html, "width:100.0%;background:#4e79a7");
	assert_has(html, ">48%<");
	/* untagged in its grey */
	assert_has(html, "background:#8b9099");

	/* the UpSet: a set of two is striped in both colours, joined */
	assert_has(html, "class=\"spend-box spend-upset\"");
	assert_has(html, ">fix+verification<");
	assert_has(html, "linear-gradient(90deg,#e15759 0% 50%,#f28e2b 50% 100%)");
	assert_has(html, "class=\"spend-set-line\"");
	assert_has(html, "spend-set-off");

	/* the trend: an SVG with rounded tops, grid and ticks, hovers */
	assert_has(html, "class=\"spend-trend-svg\"");
	assert_has(html, "<path ");
	assert_has(html, "class=\"spend-grid\"");
	assert_has(html, "class=\"spend-tick\"");
	assert_has(html, "fill=\"#4e79a7\"");
	assert_has(html, "<title>feature: $2.00");
	/* Dec 2 had no turns: a dot on the baseline, and its hover says so */
	assert_has(html, "class=\"spend-dot\"");
	assert_has(html, "Nothing ran");

	/* a legend chip per series, each a link that highlights its tag */
	assert_has(html, "class=\"spend-legend\"");
	assert_has(html, "tag=feature");
}

/* Every control is a plain link, with htmx swapping the panel on top. */
static void
test_links_work_without_script(void)
{
	g_autofree gchar *html = render("reply-tag.json", "reply-day-tag.json",
					NULL, NULL);
	guint periods = clawt_usage_chart_period_count();
	guint views = clawt_usage_chart_view_count();

	/* every period and every view, as an href to ada's page */
	g_assert_cmpuint(count_of(html, "href=\"/a/ada/spend?period="), >=,
			 periods + views);
	g_assert_cmpuint(count_of(html, "hx-get=\"/f/spend?period="), >=,
			 periods + views);
	assert_has(html, "page=ada");
	assert_has(html, "hx-target=\"#spend-panel\"");
	assert_has(html, "hx-push-url=\"/a/ada/spend?");
	/* the default period is the one marked */
	g_assert_cmpuint(count_of(html, "aria-current=\"page\""), >=, 2);
	assert_has(html, ">30 days<");
	assert_has(html, ">Agents \xc3\x97 tags<");
}

/* ?tag= lights one series and dims the rest; its chip clears it. */
static void
test_tag_highlight(void)
{
	g_autofree gchar *html = render("reply-tag.json", "reply-day-tag.json",
					NULL, "fix");

	assert_has(html, "is-hi");
	assert_has(html, "is-dim");
	assert_has(html, "Show every tag");
	/* the plain page has neither */
	{
		g_autofree gchar *plain = render("reply-tag.json",
						 "reply-day-tag.json", NULL, NULL);

		assert_lacks(plain, "is-hi");
		assert_lacks(plain, "is-dim");
	}
}

/* ── Agents ──────────────────────────────────────────────────────── */

/* An agent row narrows to that agent's tags; colours are the faces. */
static void
test_agents_view(void)
{
	g_autofree gchar *html = render("reply-agent.json", "reply-day-agent.json",
					NULL, NULL);
	g_autofree gchar *narrowed = NULL;

	assert_has(html, "class=\"spend-row-label\">chief<");
	assert_has(html, "background:#3584e4");
	assert_has(html, "fill=\"#3584e4\"");
	narrowed = g_strdup_printf("view=%s&amp;agent=chief",
				   clawt_usage_chart_view_nth(view_for("agent,tag")));
	assert_has(html, narrowed);
	/* worker's typed "colour" was not one: it is nowhere on the page */
	assert_lacks(html, "url(x)");
	assert_lacks(html, "red;");
}

/* Agents × tags: a stacked bar per agent, the legend, and the filter. */
static void
test_agent_tags_view(void)
{
	g_autofree gchar *html = render("reply-agent-tag.json", "reply-day.json",
					NULL, NULL);
	g_autofree gchar *narrowed = render("reply-agent-tag.json",
					    "reply-day.json", "chief", NULL);

	assert_has(html, ">Agents by tag<");
	assert_has(html, "class=\"spend-stack-part\"");
	assert_has(html, "width:80.0%;background:#4e79a7");
	assert_has(html, "title=\"feature: $2.00 (80% of chief&#39;s)\"");
	assert_has(html, "agent=chief");
	/* one series, the day's total: no legend chip under the trend */
	assert_has(html, "fill=\"#5e81ac\"");

	/* narrowed: says so, and offers the way back */
	assert_has(narrowed, ">Only chief<");
	assert_has(narrowed, ">Show every agent<");
}

/* Models and origins are plain bars; the origin is the library's text. */
static void
test_models_and_origins(void)
{
	g_autofree gchar *models = render("reply-model.json", "reply-day.json",
					  NULL, NULL);
	g_autofree gchar *origins = render("reply-origin.json", "reply-day.json",
					   NULL, NULL);

	assert_has(models, "class=\"spend-row-label\">opus<");
	assert_lacks(models, "spend-upset");
	assert_has(origins, "class=\"spend-row-label\">trigger:forge-pr-7<");
}

/* ── Safety and failure ──────────────────────────────────────────── */

/* A model, tag or agent somebody named reaches the page escaped. */
static void
test_hostile_keys_are_escaped(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *reply = parse_object(
		"{\"by\":\"model\",\"since\":1796256000,\"now\":1796299200,"
		"\"groups\":[{\"key\":\"<script>alert(1)</script>\",\"turns\":1,"
		"\"unpriced_turns\":0,\"input_tokens\":1,\"output_tokens\":1,"
		"\"cost_micros\":1000000},"
		"{\"key\":\"\\\" onmouseover=\\\"x\",\"turns\":1,"
		"\"unpriced_turns\":0,\"input_tokens\":1,\"output_tokens\":1,"
		"\"cost_micros\":500000}],"
		"\"total\":{\"turns\":2,\"unpriced_turns\":0,\"input_tokens\":2,"
		"\"output_tokens\":2,\"cost_micros\":1500000}}", parser);
	g_autoptr(JsonNode) model = clawt_usage_chart_model(reply, NULL, NULL);
	g_autoptr(HtmxElement) panel = NULL;
	g_autofree gchar *html = NULL;
	SpendQuery q;

	q.period = 0;
	q.view = view_for("model");
	q.agent = (gchar *)"<b>&\"x";
	q.tag = NULL;
	q.page = (gchar *)"a/b?c";

	panel = spend_render_panel(&q, json_node_get_object(model), NULL);
	html = htmx_element_render(panel);

	assert_lacks(html, "<script>");
	assert_has(html, "&lt;script&gt;alert(1)&lt;/script&gt;");
	assert_lacks(html, "\" onmouseover");
	assert_lacks(html, "<b>");
	/* in a URL the agent is percent-encoded, and so is the page */
	assert_has(html, "agent=%3Cb%3E%26%22x");
	assert_has(html, "/a/a%2Fb%3Fc/spend?");
}

/* No model: the daemon's sentence, verbatim, and the controls stay. */
static void
test_error_is_said(void)
{
	g_autoptr(HtmxElement) panel = NULL;
	g_autofree gchar *html = NULL;
	SpendQuery q;

	q.period = 1;
	q.view = 0;
	q.agent = NULL;
	q.tag = NULL;
	q.page = (gchar *)"ada";

	panel = spend_render_panel(&q, NULL, "usage.ledger: the ledger is locked");
	html = htmx_element_render(panel);

	assert_has(html, "The spend figures are unavailable");
	assert_has(html, "usage.ledger: the ledger is locked");
	assert_has(html, "class=\"tabs spend-views\"");
	assert_lacks(html, "spend-trend-svg");
}

/* ── Small rules ─────────────────────────────────────────────────── */

/* The stream events the panel is re-read on, and nothing else. */
static void
test_spend_events(void)
{
	g_assert_true(event_moves_spend("turn.cost"));
	g_assert_true(event_moves_spend("usage.ledger_changed"));
	g_assert_true(event_moves_spend("spending.cap"));
	g_assert_false(event_moves_spend("turn.step"));
	g_assert_false(event_moves_spend("message"));
	g_assert_false(event_moves_spend("usage"));
	g_assert_false(event_moves_spend(NULL));
}

/* The axis' step, and a colour check that refuses anything but one. */
static void
test_tick_step_and_colors(void)
{
	g_assert_cmpint(spend_tick_step(3500000), ==, 1000000);
	g_assert_cmpint(spend_tick_step(100), ==, 25);
	g_assert_cmpint(spend_tick_step(1), ==, 1);
	g_assert_cmpint(spend_tick_step(900000), ==, 250000);

	g_assert_cmpstr(spend_color("#4e79a7"), ==, "#4e79a7");
	g_assert_cmpstr(spend_color("#abc"), ==, "#abc");
	g_assert_null(spend_color("red"));
	g_assert_null(spend_color("#12;x"));
	g_assert_null(spend_color("#1234567890"));
	g_assert_null(spend_color(NULL));
}

int
main(int argc, char *argv[])
{
	g_setenv("TZ", "UTC", TRUE);
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/web/spend/tags", test_tags_view);
	g_test_add_func("/web/spend/links-without-script",
			test_links_work_without_script);
	g_test_add_func("/web/spend/tag-highlight", test_tag_highlight);
	g_test_add_func("/web/spend/agents", test_agents_view);
	g_test_add_func("/web/spend/agent-tags", test_agent_tags_view);
	g_test_add_func("/web/spend/models-origins", test_models_and_origins);
	g_test_add_func("/web/spend/escaped", test_hostile_keys_are_escaped);
	g_test_add_func("/web/spend/error", test_error_is_said);
	g_test_add_func("/web/spend/events", test_spend_events);
	g_test_add_func("/web/spend/ticks-colors", test_tick_step_and_colors);

	return g_test_run();
}
