/*
 * gtk-spend.c - The Spend page: what the fleet spent, charted
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Work > Spend, after Fleet (docs/spending.org, "The Spend page").  A
 * refresh is two usage.ledger reads -- the view's breakdown and its
 * trend -- and one agent.list for the faces, handed to
 * clawt_usage_chart_model().  Everything the page *says* comes out of
 * that model: every colour, label, share, bar length and the day list
 * with its empty days.  This file only lays it out, so the web,
 * libregnum and Android pages cannot draw a different chart from the
 * same replies.  The only colour chosen here is the theme's own text
 * colour, at low alpha, for grid lines and troughs, so the chart
 * follows light, dark and a palette without a second rule.
 *
 * The page is read again on turn.cost, usage.* and spending.* while it
 * is shown, coalesced into one read per SPEND_SETTLE_MS: a busy fleet
 * prices a turn every few seconds, and three requests per turn would
 * be the page competing with the work it is charting.
 */

#include "clawt-window-private.h"

#include <string.h>

/* How long a burst of cost events has to settle before one re-read. */
#define SPEND_SETTLE_MS (800)

/* The trend's drawing area. */
#define TREND_HEIGHT    (240)
#define TREND_BAR_MAX   (34.0)
#define TREND_RADIUS    (4.0)

/* A breakdown bar, and a colour chip. */
#define BAR_HEIGHT      (8)
#define CHIP_SIZE       (10)

/* One UpSet column. */
#define DOT_STEP        (18.0)
#define DOT_RADIUS      (5.0)

/*
 * What a bar draws, owned by its drawing area.  A copy rather than a
 * pointer into the model: a refresh replaces the model while GTK may
 * still be painting a row that is about to go.
 */
typedef struct {
	gint		 bar;		/* thousandths of the longest row */
	gchar		*color;		/* one colour: a plain row */
	JsonArray	*segments;	/* Agents x tags: [{color, width, ...}] */
	JsonArray	*colors;	/* an UpSet set: its tags' colours */
} SpendBar;

/* An UpSet row's dot matrix: which columns the set fills. */
typedef struct {
	JsonArray	*columns;	/* the Tags view's rows: [{key, label, color}] */
	JsonArray	*tags;		/* this set's tags */
} SpendDots;

/* Where the trend's plot sits in its area, shared by draw and hover. */
typedef struct {
	gdouble		 plot_x;
	gdouble		 plot_y;
	gdouble		 plot_w;
	gdouble		 plot_h;
	gdouble		 slot;
	gint64		 top;		/* micros at the top of the plot */
	gint64		 step;		/* micros between grid lines */
	guint		 n_days;
} TrendGeometry;

/*
 * One per window, hung on it: a second window's page used to take the
 * process's one over, and the first window's Spend page was blank for
 * good (#1001).
 */
typedef struct {
	GtkWidget	*root;
	GtkWidget	*periods[8];
	GtkWidget	*views[8];
	GtkWidget	*agent_box;
	GtkDropDown	*agent_drop;
	GPtrArray	*agent_ids;	/* parallel to the drop-down; [0] is "" */
	GtkWidget	*banner;
	GtkWidget	*cards;
	GtkWidget	*trend_card;
	GtkWidget	*trend_area;
	GtkWidget	*trend_legend;
	GtkWidget	*breakdown_title;
	GtkWidget	*breakdown_legend;
	GtkWidget	*breakdown;
	GtkWidget	*sets_card;
	GtkWidget	*sets;
	GtkWidget	*note;
	GtkSizeGroup	*share_group;
	GtkSizeGroup	*cost_group;
	guint		 period;
	guint		 view;
	gchar		*agent;		/* the agent filter, or NULL */
	gchar		*highlight;	/* the series drawn at full strength */
	JsonNode	*model;
	gint		 hover;
	GtkWidget	*tip;		/* the hover's widget, kept per day */
	gint		 tip_day;
	GSource		*settle;
	gboolean	 filling;
} Spend;

static void
spend_clear(
	Spend *spend
){
	if (spend->settle != NULL) {
		g_source_destroy(spend->settle);
		g_clear_pointer(&spend->settle, g_source_unref);
	}
	g_clear_object(&spend->tip);
	g_clear_object(&spend->share_group);
	g_clear_object(&spend->cost_group);
	g_clear_pointer(&spend->model, json_node_unref);
	g_clear_pointer(&spend->agent_ids, g_ptr_array_unref);
	g_clear_pointer(&spend->agent, g_free);
	g_clear_pointer(&spend->highlight, g_free);
	memset(spend, 0, sizeof(*spend));
	spend->hover = -1;
}

static void
spend_free(
	gpointer data
){
	spend_clear(data);
	g_free(data);
}

/* @self's own page state, made the first time it is asked for. */
static Spend *
spend_of(
	ClawtWindow *self
){
	Spend *spend = g_object_get_data(G_OBJECT(self), "clawt-spend");

	if (spend == NULL) {
		spend = g_new0(Spend, 1);
		spend->hover = -1;
		g_object_set_data_full(G_OBJECT(self), "clawt-spend", spend,
				       spend_free);
	}

	return spend;
}

/* ── Small drawing helpers ───────────────────────────────────────── */

/* The theme's text colour: what grid lines and troughs are cut from. */
static void
ink(
	GtkWidget	*widget,
	GdkRGBA		*out
){
	gtk_widget_get_color(widget, out);
}

/* A model colour; the text colour when it does not parse. */
static void
model_rgba(
	GtkWidget	*widget,
	const gchar	*color,
	GdkRGBA		*out
){
	if (color == NULL || !gdk_rgba_parse(out, color))
		ink(widget, out);
}

static void
set_ink_alpha(
	cairo_t		*cr,
	const GdkRGBA	*rgba,
	gdouble		 alpha
){
	cairo_set_source_rgba(cr, rgba->red, rgba->green, rgba->blue,
			      rgba->alpha * alpha);
}

static void
path_rounded(
	cairo_t	*cr,
	gdouble	 x,
	gdouble	 y,
	gdouble	 w,
	gdouble	 h,
	gdouble	 r
){
	r = MIN(r, MIN(w, h) / 2.0);
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2.0, 0.0);
	cairo_arc(cr, x + w - r, y + h - r, r, 0.0, G_PI / 2.0);
	cairo_arc(cr, x + r, y + h - r, r, G_PI / 2.0, G_PI);
	cairo_arc(cr, x + r, y + r, r, G_PI, 3.0 * G_PI / 2.0);
	cairo_close_path(cr);
}

/* Rounded at the top only: a column stands on the baseline. */
static void
path_rounded_top(
	cairo_t	*cr,
	gdouble	 x,
	gdouble	 y,
	gdouble	 w,
	gdouble	 h,
	gdouble	 r
){
	r = MIN(r, MIN(w / 2.0, h));
	cairo_new_sub_path(cr);
	cairo_move_to(cr, x, y + h);
	cairo_line_to(cr, x, y + r);
	if (r > 0.0) {
		cairo_arc(cr, x + r, y + r, r, G_PI, 3.0 * G_PI / 2.0);
		cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2.0, 0.0);
	} else {
		cairo_line_to(cr, x + w, y);
	}
	cairo_line_to(cr, x + w, y + h);
	cairo_close_path(cr);
}

/* A small layout in the widget's font, tabular figures, caption size. */
static PangoLayout *
small_layout(
	GtkWidget	*widget,
	const gchar	*text
){
	PangoLayout *layout = gtk_widget_create_pango_layout(widget, text);
	PangoAttrList *attrs = pango_attr_list_new();

	pango_attr_list_insert(attrs, pango_attr_scale_new(0.8));
	pango_attr_list_insert(attrs, pango_attr_font_features_new("tnum 1"));
	pango_layout_set_attributes(layout, attrs);
	pango_attr_list_unref(attrs);

	return layout;
}

static JsonObject *
model_object(Spend *spend)
{
	if (spend->model == NULL || !JSON_NODE_HOLDS_OBJECT(spend->model))
		return NULL;

	return json_node_get_object(spend->model);
}

static JsonArray *
member_array(
	JsonObject	*object,
	const gchar	*name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;

	node = json_object_get_member(object, name);

	return JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static JsonObject *
member_object(
	JsonObject	*object,
	const gchar	*name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;

	node = json_object_get_member(object, name);

	return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static gint64
array_int(
	JsonArray	*array,
	guint		 index_
){
	JsonNode *node;

	if (array == NULL || index_ >= json_array_get_length(array))
		return 0;

	node = json_array_get_element(array, index_);

	return JSON_NODE_HOLDS_VALUE(node) ? json_node_get_int(node) : 0;
}

static const gchar *
array_string(
	JsonArray	*array,
	guint		 index_
){
	JsonNode *node;

	if (array == NULL || index_ >= json_array_get_length(array))
		return NULL;

	node = json_array_get_element(array, index_);

	return JSON_NODE_HOLDS_VALUE(node) ? json_node_get_string(node) : NULL;
}

/* ── Chips ───────────────────────────────────────────────────────── */

static void
draw_chip(
	GtkDrawingArea	*area,
	cairo_t		*cr,
	gint		 width,
	gint		 height,
	gpointer	 user_data
){
	GdkRGBA rgba;

	model_rgba(GTK_WIDGET(area), user_data, &rgba);
	gdk_cairo_set_source_rgba(cr, &rgba);
	path_rounded(cr, 0.0, 0.0, width, height, 3.0);
	cairo_fill(cr);
}

/* A swatch in one of the model's colours. */
static GtkWidget *
chip_new(
	const gchar	*color
){
	GtkWidget *chip = gtk_drawing_area_new();

	gtk_widget_set_size_request(chip, CHIP_SIZE, CHIP_SIZE);
	gtk_widget_set_valign(chip, GTK_ALIGN_CENTER);
	gtk_widget_set_halign(chip, GTK_ALIGN_CENTER);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(chip), draw_chip,
				       g_strdup(color), g_free);

	return chip;
}

/* ── Breakdown bars ──────────────────────────────────────────────── */

static void
spend_bar_free(
	gpointer data
){
	SpendBar *bar = data;

	g_free(bar->color);
	g_clear_pointer(&bar->segments, json_array_unref);
	g_clear_pointer(&bar->colors, json_array_unref);
	g_free(bar);
}

/* How far a bar's fill reaches: never thinner than its round ends. */
static gdouble
bar_fill(
	const SpendBar	*bar,
	gint		 width,
	gint		 height
){
	return MAX((gdouble)width * bar->bar / 1000.0, (gdouble)height);
}

/*
 * The trough, then the bar: one colour, an agent's tags side by side
 * (widths in thousandths that add up to exactly 1000), or a tag set's
 * colours in equal parts.  Clipped to the rounded bar, so a sliver of
 * a segment at either end keeps the round ends.
 */
static void
draw_bar(
	GtkDrawingArea	*area,
	cairo_t		*cr,
	gint		 width,
	gint		 height,
	gpointer	 user_data
){
	SpendBar *bar = user_data;
	GtkWidget *widget = GTK_WIDGET(area);
	GdkRGBA trough;
	GdkRGBA rgba;
	gdouble fill;
	gdouble r = height / 2.0;

	ink(widget, &trough);
	set_ink_alpha(cr, &trough, 0.08);
	path_rounded(cr, 0.0, 0.0, width, height, r);
	cairo_fill(cr);

	if (bar->bar <= 0)
		return;

	fill = bar_fill(bar, width, height);
	cairo_save(cr);
	path_rounded(cr, 0.0, 0.0, fill, height, r);
	cairo_clip(cr);

	if (bar->segments != NULL && json_array_get_length(bar->segments) > 0) {
		gint64 running = 0;
		guint i;

		for (i = 0; i < json_array_get_length(bar->segments); i++) {
			JsonObject *segment = json_array_get_object_element(
				bar->segments, i);
			gint64 w = clawt_json_int(segment, "width", 0);
			gdouble x0 = fill * running / 1000.0;
			gdouble x1 = fill * (running + w) / 1000.0;

			running += w;
			if (w <= 0)
				continue;
			model_rgba(widget, clawt_json_string(segment, "color",
							     NULL), &rgba);
			gdk_cairo_set_source_rgba(cr, &rgba);
			cairo_rectangle(cr, x0, 0.0, x1 - x0, height);
			cairo_fill(cr);
		}
	} else if (bar->colors != NULL &&
		   json_array_get_length(bar->colors) > 0) {
		guint n = json_array_get_length(bar->colors);
		guint i;

		for (i = 0; i < n; i++) {
			model_rgba(widget, array_string(bar->colors, i), &rgba);
			gdk_cairo_set_source_rgba(cr, &rgba);
			cairo_rectangle(cr, fill * i / n, 0.0, fill / n + 0.5,
					height);
			cairo_fill(cr);
		}
	} else {
		model_rgba(widget, bar->color, &rgba);
		gdk_cairo_set_source_rgba(cr, &rgba);
		cairo_rectangle(cr, 0.0, 0.0, fill, height);
		cairo_fill(cr);
	}

	cairo_restore(cr);
}

/* Which of an agent's tags the pointer is on: its words in the hover. */
static gboolean
on_bar_tooltip(
	GtkWidget	*widget,
	gint		 x,
	gint		 y,
	gboolean	 keyboard,
	GtkTooltip	*tooltip,
	gpointer	 user_data
){
	SpendBar *bar = user_data;
	gdouble fill;
	gint64 running = 0;
	guint i;

	if (bar->segments == NULL || bar->bar <= 0)
		return FALSE;

	fill = bar_fill(bar, gtk_widget_get_width(widget),
			gtk_widget_get_height(widget));

	for (i = 0; i < json_array_get_length(bar->segments); i++) {
		JsonObject *segment = json_array_get_object_element(
			bar->segments, i);
		gint64 w = clawt_json_int(segment, "width", 0);
		gdouble x1 = fill * (running + w) / 1000.0;
		g_autofree gchar *text = NULL;

		running += w;
		if (w <= 0 || x > x1)
			continue;

		text = g_strdup_printf("%s \xc2\xb7 %s \xc2\xb7 %s",
				       clawt_json_string(segment, "label", "?"),
				       clawt_json_string(segment, "cost", ""),
				       clawt_json_string(segment, "share", ""));
		gtk_tooltip_set_text(tooltip, text);
		return TRUE;
	}

	return FALSE;
}

static GtkWidget *
bar_new(
	gint64		 thousandths,
	const gchar	*color,
	JsonArray	*segments,
	JsonArray	*colors
){
	GtkWidget *area = gtk_drawing_area_new();
	SpendBar *bar = g_new0(SpendBar, 1);

	bar->bar = (gint)CLAMP(thousandths, 0, 1000);
	bar->color = g_strdup(color);
	bar->segments = segments != NULL ? json_array_ref(segments) : NULL;
	bar->colors = colors != NULL ? json_array_ref(colors) : NULL;

	gtk_widget_set_size_request(area, -1, BAR_HEIGHT);
	gtk_widget_set_hexpand(area, TRUE);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), draw_bar, bar,
				       spend_bar_free);

	if (bar->segments != NULL) {
		gtk_widget_set_has_tooltip(area, TRUE);
		g_signal_connect(area, "query-tooltip",
				 G_CALLBACK(on_bar_tooltip), bar);
	}

	return area;
}

/* ── UpSet dots ──────────────────────────────────────────────────── */

static void
spend_dots_free(
	gpointer data
){
	SpendDots *dots = data;

	g_clear_pointer(&dots->columns, json_array_unref);
	g_clear_pointer(&dots->tags, json_array_unref);
	g_free(dots);
}

static gboolean
set_has_tag(
	JsonArray	*tags,
	const gchar	*key
){
	guint i;

	for (i = 0; tags != NULL && i < json_array_get_length(tags); i++)
		if (g_strcmp0(array_string(tags, i), key) == 0)
			return TRUE;

	return FALSE;
}

/*
 * One column per tag, in the order of the per-tag rows above: filled in
 * the tag's colour when the set has it, a faint ring when it does not,
 * and a line joining the first filled dot to the last -- the UpSet
 * matrix, so "feature+fix" reads as a shape rather than a word.
 */
static void
draw_dots(
	GtkDrawingArea	*area,
	cairo_t		*cr,
	gint		 width,
	gint		 height,
	gpointer	 user_data
){
	SpendDots *dots = user_data;
	GtkWidget *widget = GTK_WIDGET(area);
	GdkRGBA fg;
	GdkRGBA rgba;
	gdouble cy = height / 2.0;
	gint first = -1;
	gint last = -1;
	guint n = dots->columns != NULL ? json_array_get_length(dots->columns)
					: 0;
	guint i;

	ink(widget, &fg);

	for (i = 0; i < n; i++) {
		JsonObject *column = json_array_get_object_element(
			dots->columns, i);

		if (set_has_tag(dots->tags,
				clawt_json_string(column, "key", NULL))) {
			if (first < 0)
				first = (gint)i;
			last = (gint)i;
		}
	}

	if (first >= 0 && last > first) {
		set_ink_alpha(cr, &fg, 0.35);
		cairo_set_line_width(cr, 2.0);
		cairo_move_to(cr, DOT_STEP * first + DOT_STEP / 2.0, cy);
		cairo_line_to(cr, DOT_STEP * last + DOT_STEP / 2.0, cy);
		cairo_stroke(cr);
	}

	for (i = 0; i < n; i++) {
		JsonObject *column = json_array_get_object_element(
			dots->columns, i);
		gdouble cx = DOT_STEP * i + DOT_STEP / 2.0;

		cairo_new_path(cr);
		if (set_has_tag(dots->tags,
				clawt_json_string(column, "key", NULL))) {
			model_rgba(widget, clawt_json_string(column, "color",
							     NULL), &rgba);
			gdk_cairo_set_source_rgba(cr, &rgba);
			cairo_arc(cr, cx, cy, DOT_RADIUS, 0.0, 2.0 * G_PI);
			cairo_fill(cr);
		} else {
			set_ink_alpha(cr, &fg, 0.18);
			cairo_set_line_width(cr, 1.5);
			cairo_arc(cr, cx, cy, DOT_RADIUS - 1.0, 0.0,
				  2.0 * G_PI);
			cairo_stroke(cr);
		}
	}
}

/* The dot under the pointer, named: the colours alone are a legend. */
static gboolean
on_dots_tooltip(
	GtkWidget	*widget,
	gint		 x,
	gint		 y,
	gboolean	 keyboard,
	GtkTooltip	*tooltip,
	gpointer	 user_data
){
	SpendDots *dots = user_data;
	JsonObject *object;
	guint column;

	if (dots->columns == NULL || x < 0)
		return FALSE;

	column = (guint)(x / DOT_STEP);
	if (column >= json_array_get_length(dots->columns))
		return FALSE;

	object = json_array_get_object_element(dots->columns, column);
	gtk_tooltip_set_text(tooltip, clawt_json_string(object, "label", "?"));

	return TRUE;
}

static GtkWidget *
dots_new(
	JsonArray	*columns,
	JsonArray	*tags
){
	GtkWidget *area = gtk_drawing_area_new();
	SpendDots *dots = g_new0(SpendDots, 1);
	guint n = columns != NULL ? json_array_get_length(columns) : 0;

	dots->columns = columns != NULL ? json_array_ref(columns) : NULL;
	dots->tags = tags != NULL ? json_array_ref(tags) : NULL;

	gtk_widget_set_size_request(area, (gint)(DOT_STEP * MAX(n, 1)), 20);
	gtk_widget_set_valign(area, GTK_ALIGN_CENTER);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), draw_dots,
				       dots, spend_dots_free);
	gtk_widget_set_has_tooltip(area, TRUE);
	g_signal_connect(area, "query-tooltip", G_CALLBACK(on_dots_tooltip),
			 dots);

	return area;
}

/* ── The trend ───────────────────────────────────────────────────── */

static JsonObject *
trend_object(Spend *spend)
{
	return member_object(model_object(spend), "trend");
}

/*
 * Grid lines a person can read off: 1, 2, 2.5 or 5 of a power of ten,
 * about four of them, with the top of the plot on the first line at or
 * above the most expensive day.  Integer micros, so no libm and no
 * float that prints as $0.30000000004.
 */
static void
trend_ticks(
	gint64	 max_micros,
	gint64	*step,
	gint64	*top
){
	static const gint64 nice[] = { 10, 20, 25, 50, 100 };
	gint64 raw = MAX(max_micros / 4, 10);
	gint64 magnitude = 1;
	guint i;

	while (magnitude * 10 <= raw)
		magnitude *= 10;

	*step = magnitude * 10;
	for (i = 0; i < G_N_ELEMENTS(nice); i++) {
		gint64 candidate = magnitude * nice[i] / 10;

		if (candidate >= raw) {
			*step = MAX(candidate, 1);
			break;
		}
	}

	*top = MAX(max_micros, 1);
	*top = ((*top + *step - 1) / *step) * *step;
}

static gint
layout_width(
	GtkWidget	*widget,
	const gchar	*text,
	gint		*height
){
	g_autoptr(PangoLayout) layout = small_layout(widget, text);
	gint w = 0;
	gint h = 0;

	pango_layout_get_pixel_size(layout, &w, &h);
	if (height != NULL)
		*height = h;

	return w;
}

/* Where everything goes, from the size and the trend; FALSE with no days. */
static gboolean
trend_geometry(
	Spend *spend,
	GtkWidget	*widget,
	gint		 width,
	gint		 height,
	TrendGeometry	*geo
){
	JsonObject *trend = trend_object(spend);
	JsonArray *days = member_array(trend, "days");
	g_autofree gchar *top_label = NULL;
	gint label_h = 0;
	gint gutter;

	memset(geo, 0, sizeof(*geo));
	if (days == NULL || json_array_get_length(days) == 0)
		return FALSE;

	geo->n_days = json_array_get_length(days);
	trend_ticks(clawt_json_int(trend, "max_micros", 0), &geo->step,
		    &geo->top);

	/* the widest tick label is the top one */
	top_label = clawt_usage_format_cost(geo->top);
	gutter = layout_width(widget, top_label, &label_h) + 10;

	geo->plot_x = gutter;
	geo->plot_y = label_h / 2.0 + 4.0;
	geo->plot_w = MAX(width - gutter - 4.0, 1.0);
	geo->plot_h = MAX(height - geo->plot_y - label_h - 10.0, 1.0);
	geo->slot = geo->plot_w / geo->n_days;

	return TRUE;
}

/* The day under @x, or -1. */
static gint
trend_day_at(
	const TrendGeometry	*geo,
	gdouble			 x
){
	gint day;

	if (geo->n_days == 0 || x < geo->plot_x ||
	    x >= geo->plot_x + geo->plot_w)
		return -1;

	day = (gint)((x - geo->plot_x) / geo->slot);

	return day >= 0 && (guint)day < geo->n_days ? day : -1;
}

static gboolean
series_dimmed(
	Spend *spend,
	JsonArray	*series,
	guint		 index_
){
	JsonObject *one;

	if (spend->highlight == NULL || series == NULL ||
	    index_ >= json_array_get_length(series))
		return FALSE;

	one = json_array_get_object_element(series, index_);

	return g_strcmp0(clawt_json_string(one, "key", NULL),
			 spend->highlight) != 0;
}

/* One day's column: its series stacked in order, the top rounded. */
static void
draw_trend_day(
	Spend *spend,
	GtkWidget		*widget,
	cairo_t			*cr,
	const TrendGeometry	*geo,
	JsonArray		*series,
	JsonObject		*day,
	guint			 index_,
	const GdkRGBA		*fg,
	gint64			 max_micros
){
	JsonArray *parts = member_array(day, "parts");
	gdouble base = geo->plot_y + geo->plot_h;
	gdouble bar_w = MIN(geo->slot * 0.68, TREND_BAR_MAX);
	gdouble cx = geo->plot_x + geo->slot * (index_ + 0.5);
	gint64 thousandths = clawt_json_int(day, "bar", 0);
	gdouble h;
	gint64 running = 0;
	guint j;

	if (bar_w < 1.0)
		bar_w = MAX(geo->slot, 1.0);

	/*
	 * A day with nothing to stand: a dot on the baseline, so a gap
	 * reads as a day that happened rather than a hole in the axis.  A
	 * day whose turns all lack a price is a ring -- something ran,
	 * and what it cost is unknown, not zero.
	 */
	if (thousandths <= 0) {
		gdouble r = MIN(2.5, MAX(bar_w / 2.0, 1.0));

		cairo_new_path(cr);
		if (clawt_json_int(day, "turns", 0) > 0) {
			set_ink_alpha(cr, fg, 0.55);
			cairo_set_line_width(cr, 1.2);
			cairo_arc(cr, cx, base - r - 1.0, r, 0.0, 2.0 * G_PI);
			cairo_stroke(cr);
		} else {
			set_ink_alpha(cr, fg, 0.22);
			cairo_arc(cr, cx, base - r - 1.0, MIN(r, 1.8), 0.0,
				  2.0 * G_PI);
			cairo_fill(cr);
		}
		return;
	}

	/*
	 * The model's height is against the dearest day; the plot's top
	 * is the grid line just above it, so scale by the two.
	 */
	h = geo->plot_h * ((gdouble)max_micros / geo->top) * thousandths
	    / 1000.0;
	h = MAX(h, 2.0);

	cairo_save(cr);
	path_rounded_top(cr, cx - bar_w / 2.0, base - h, bar_w, h,
			 bar_w < 6.0 ? 0.0 : TREND_RADIUS);
	cairo_clip(cr);

	for (j = 0; series != NULL && j < json_array_get_length(series); j++) {
		JsonObject *one = json_array_get_object_element(series, j);
		gint64 part = array_int(parts, j);
		gdouble y0 = base - h * running / 1000.0;
		gdouble y1;
		GdkRGBA rgba;

		running += part;
		if (part <= 0)
			continue;

		y1 = base - h * running / 1000.0;
		model_rgba(widget, clawt_json_string(one, "color", NULL),
			   &rgba);
		if (series_dimmed(spend, series, j))
			rgba.alpha *= 0.22;
		gdk_cairo_set_source_rgba(cr, &rgba);
		cairo_rectangle(cr, cx - bar_w / 2.0, y1, bar_w, y0 - y1);
		cairo_fill(cr);
	}

	cairo_restore(cr);
}

/*
 * Grid and cost ticks first, the hovered day's band, the columns, then
 * the day labels -- thinned so they never overlap, counted back from
 * today so the newest day always has its label.
 */
static void
draw_trend(
	GtkDrawingArea	*area,
	cairo_t		*cr,
	gint		 width,
	gint		 height,
	gpointer	 user_data
){
	Spend *spend = user_data;
	GtkWidget *widget = GTK_WIDGET(area);
	JsonObject *trend = trend_object(spend);
	JsonArray *days = member_array(trend, "days");
	JsonArray *series = member_array(trend, "series");
	gint64 max_micros = clawt_json_int(trend, "max_micros", 0);
	TrendGeometry geo;
	GdkRGBA fg;
	gint64 tick;
	gint label_w;
	gint label_h = 0;
	guint every;
	guint i;

	if (!trend_geometry(spend, widget, width, height, &geo))
		return;

	ink(widget, &fg);

	/* the grid: baseline firmer than the rest */
	for (tick = 0; tick <= geo.top; tick += geo.step) {
		gdouble y = geo.plot_y + geo.plot_h -
			    geo.plot_h * (gdouble)tick / geo.top;
		g_autofree gchar *text = clawt_usage_format_cost(tick);
		g_autoptr(PangoLayout) layout = small_layout(widget, text);
		gint tw = 0;
		gint th = 0;

		y = (gint)y + 0.5;
		set_ink_alpha(cr, &fg, tick == 0 ? 0.22 : 0.08);
		cairo_set_line_width(cr, 1.0);
		cairo_move_to(cr, geo.plot_x, y);
		cairo_line_to(cr, geo.plot_x + geo.plot_w, y);
		cairo_stroke(cr);

		pango_layout_get_pixel_size(layout, &tw, &th);
		set_ink_alpha(cr, &fg, 0.55);
		cairo_move_to(cr, geo.plot_x - 8.0 - tw, y - th / 2.0);
		pango_cairo_show_layout(cr, layout);
	}

	if (spend->hover >= 0 && (guint)spend->hover < geo.n_days) {
		set_ink_alpha(cr, &fg, 0.06);
		path_rounded(cr, geo.plot_x + geo.slot * spend->hover + 1.0,
			     geo.plot_y - 2.0, MAX(geo.slot - 2.0, 1.0),
			     geo.plot_h + 2.0, 6.0);
		cairo_fill(cr);
	}

	for (i = 0; i < geo.n_days; i++)
		draw_trend_day(spend, widget, cr, &geo, series,
			       json_array_get_object_element(days, i), i, &fg,
			       max_micros);

	/* day labels, as many as fit */
	label_w = layout_width(widget, "Mmm 00", &label_h) + 14;
	every = (guint)MAX(1.0, (label_w + geo.slot - 1.0) / geo.slot);
	set_ink_alpha(cr, &fg, 0.6);
	for (i = 0; i < geo.n_days; i++) {
		JsonObject *day;
		g_autoptr(PangoLayout) layout = NULL;
		gint tw = 0;
		gint th = 0;
		gdouble x;

		if ((geo.n_days - 1 - i) % every != 0)
			continue;

		day = json_array_get_object_element(days, i);
		layout = small_layout(widget, clawt_json_string(day, "label",
								 ""));
		pango_layout_get_pixel_size(layout, &tw, &th);
		x = geo.plot_x + geo.slot * (i + 0.5) - tw / 2.0;
		x = CLAMP(x, geo.plot_x - 4.0, (gdouble)width - tw);
		cairo_move_to(cr, x, geo.plot_y + geo.plot_h + 6.0);
		pango_cairo_show_layout(cr, layout);
	}
}

static void
on_trend_motion(
	GtkEventControllerMotion	*motion,
	gdouble				 x,
	gdouble				 y,
	gpointer			 user_data
){
	Spend *spend = user_data;
	GtkWidget *widget = gtk_event_controller_get_widget(
		GTK_EVENT_CONTROLLER(motion));
	TrendGeometry geo;
	gint day = -1;

	if (trend_geometry(spend, widget, gtk_widget_get_width(widget),
			   gtk_widget_get_height(widget), &geo))
		day = trend_day_at(&geo, x);

	if (day != spend->hover) {
		spend->hover = day;
		gtk_widget_queue_draw(widget);
	}
}

static void
on_trend_leave(
	GtkEventControllerMotion	*motion,
	gpointer			 user_data
){
	Spend *spend = user_data;

	if (spend->hover < 0)
		return;

	spend->hover = -1;
	gtk_widget_queue_draw(gtk_event_controller_get_widget(
		GTK_EVENT_CONTROLLER(motion)));
}

static GtkWidget *
caption_label(
	const gchar	*text,
	gboolean	 dim
){
	GtkWidget *label = gtk_label_new(text);

	gtk_widget_add_css_class(label, "caption");
	gtk_widget_add_css_class(label, "numeric");
	if (dim)
		gtk_widget_add_css_class(label, "dim-label");

	return label;
}

/*
 * The hover: the day, what it cost, and each series that spent
 * anything that day with its share of the day -- the model's shares,
 * so a hover here and a tap on Android say the same percentage.
 */
static GtkWidget *
trend_tip_new(
	JsonObject	*day,
	JsonArray	*series
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *grid = gtk_grid_new();
	GtkWidget *when = gtk_label_new(clawt_json_string(day, "label", ""));
	GtkWidget *cost = gtk_label_new(clawt_json_string(day, "cost", ""));
	JsonArray *values = member_array(day, "values");
	JsonArray *shares = member_array(day, "shares");
	guint row = 0;
	guint j;

	gtk_widget_add_css_class(when, "heading");
	gtk_widget_set_hexpand(when, TRUE);
	gtk_label_set_xalign(GTK_LABEL(when), 0.0f);
	gtk_widget_add_css_class(cost, "heading");
	gtk_widget_add_css_class(cost, "numeric");
	gtk_box_append(GTK_BOX(head), when);
	gtk_box_append(GTK_BOX(head), cost);
	gtk_box_append(GTK_BOX(box), head);

	gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
	gtk_grid_set_row_spacing(GTK_GRID(grid), 2);

	for (j = 0; series != NULL && j < json_array_get_length(series); j++) {
		JsonObject *one = json_array_get_object_element(series, j);
		gint64 value = array_int(values, j);
		g_autofree gchar *money = NULL;
		GtkWidget *label;
		GtkWidget *share;
		GtkWidget *amount;

		if (value <= 0)
			continue;

		money = clawt_usage_format_cost(value);
		label = gtk_label_new(clawt_json_string(one, "label", "?"));
		share = caption_label(array_string(shares, j), TRUE);
		amount = caption_label(money, FALSE);
		gtk_widget_add_css_class(label, "caption");
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_label_set_xalign(GTK_LABEL(share), 1.0f);
		gtk_label_set_xalign(GTK_LABEL(amount), 1.0f);
		gtk_grid_attach(GTK_GRID(grid),
				chip_new(clawt_json_string(one, "color", NULL)),
				0, (gint)row, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), label, 1, (gint)row, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), share, 2, (gint)row, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), amount, 3, (gint)row, 1, 1);
		row++;
	}

	if (row > 0)
		gtk_box_append(GTK_BOX(box), grid);

	return box;
}

static gboolean
on_trend_tooltip(
	GtkWidget	*widget,
	gint		 x,
	gint		 y,
	gboolean	 keyboard,
	GtkTooltip	*tooltip,
	gpointer	 user_data
){
	Spend *spend = user_data;
	JsonObject *trend = trend_object(spend);
	JsonArray *days = member_array(trend, "days");
	TrendGeometry geo;
	gint day;

	if (!trend_geometry(spend, widget, gtk_widget_get_width(widget),
			    gtk_widget_get_height(widget), &geo))
		return FALSE;

	day = trend_day_at(&geo, x);
	if (day < 0)
		return FALSE;

	/* one widget per day: rebuilding on every motion makes it flicker */
	if (spend->tip == NULL || spend->tip_day != day) {
		g_clear_object(&spend->tip);
		spend->tip = g_object_ref_sink(trend_tip_new(
			json_array_get_object_element(days, (guint)day),
			member_array(trend, "series")));
		spend->tip_day = day;
	}

	gtk_tooltip_set_custom(tooltip, spend->tip);

	return TRUE;
}

/* ── Highlight ───────────────────────────────────────────────────── */

static void
mark_highlight_in(
	Spend *spend,
	GtkWidget *parent
){
	GtkWidget *child;

	if (parent == NULL)
		return;

	for (child = gtk_widget_get_first_child(parent); child != NULL;
	     child = gtk_widget_get_next_sibling(child)) {
		const gchar *key = g_object_get_data(G_OBJECT(child),
						     "spend-key");

		if (key == NULL)
			mark_highlight_in(spend, child);
		else if (spend->highlight != NULL &&
			 g_strcmp0(key, spend->highlight) == 0)
			gtk_widget_add_css_class(child, "clawt-spend-on");
		else
			gtk_widget_remove_css_class(child, "clawt-spend-on");
	}
}

/* One series at full strength in the trend, the rest faded; again clears. */
static void
spend_toggle_highlight(
	Spend *spend,
	const gchar *key
){
	if (key == NULL || g_strcmp0(spend->highlight, key) == 0) {
		g_clear_pointer(&spend->highlight, g_free);
	} else {
		g_free(spend->highlight);
		spend->highlight = g_strdup(key);
	}

	mark_highlight_in(spend, spend->trend_legend);
	mark_highlight_in(spend, spend->breakdown);
	if (spend->trend_area != NULL)
		gtk_widget_queue_draw(spend->trend_area);
}

static void
on_legend_clicked(
	GtkButton	*button,
	gpointer	 user_data
){
	Spend *spend = user_data;
	spend_toggle_highlight(spend, g_object_get_data(G_OBJECT(button),
						 "spend-key"));
}

/* A legend entry: a chip and a name, a toggle for the trend's highlight. */
static GtkWidget *
legend_chip_new(
	Spend *spend,
	JsonObject	*entry,
	gboolean	 clickable
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *label = gtk_label_new(clawt_json_string(entry, "label",
							   "?"));
	GtkWidget *outer;

	gtk_widget_add_css_class(label, "caption");
	gtk_box_append(GTK_BOX(box),
		       chip_new(clawt_json_string(entry, "color", NULL)));
	gtk_box_append(GTK_BOX(box), label);

	if (!clickable) {
		gtk_widget_add_css_class(box, "clawt-spend-legend");
		return box;
	}

	outer = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(outer), box);
	gtk_widget_add_css_class(outer, "flat");
	gtk_widget_add_css_class(outer, "clawt-spend-legend");
	gtk_widget_set_tooltip_text(outer, "Highlight in the trend");
	g_object_set_data_full(G_OBJECT(outer), "spend-key",
			       g_strdup(clawt_json_string(entry, "key", "")),
			       g_free);
	g_signal_connect(outer, "clicked", G_CALLBACK(on_legend_clicked),
			 spend);

	return outer;
}

static void
fill_legend(
	Spend *spend,
	GtkWidget	*flow,
	JsonArray	*entries,
	gboolean	 clickable
){
	guint i;

	gtk_flow_box_remove_all(GTK_FLOW_BOX(flow));

	for (i = 0; entries != NULL && i < json_array_get_length(entries); i++) {
		GtkWidget *chip = legend_chip_new(spend,
			json_array_get_object_element(entries, i), clickable);

		gtk_flow_box_append(GTK_FLOW_BOX(flow), chip);
		gtk_widget_set_focusable(gtk_widget_get_parent(chip), FALSE);
	}

	gtk_widget_set_visible(flow, entries != NULL &&
			       json_array_get_length(entries) > 0);
}

/* ── Rows ────────────────────────────────────────────────────────── */

static gboolean
view_is(
	Spend *spend,
	const gchar *nick
){
	return g_strcmp0(clawt_usage_chart_view_nth(spend->view), nick) == 0;
}

/* The filter applies on Tags and Agents x tags (docs/spending.org). */
static gboolean
view_takes_agent(Spend *spend)
{
	return view_is(spend, "tags") || view_is(spend, "agent-tags");
}

/*
 * A breakdown row: chip, label and subtitle, share, cost -- the two
 * figures in size groups so every row's column lines up -- and the
 * bar under it.  @lead replaces the chip (the UpSet dots).
 */
static GtkWidget *
breakdown_row_new(
	Spend *spend,
	JsonObject	*row,
	GtkWidget	*lead,
	GtkWidget	*bar,
	gboolean	 activatable,
	const gchar	*hint
){
	GtkWidget *list_row = gtk_list_box_row_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *words = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *title = gtk_label_new(clawt_json_string(row, "label", "?"));
	GtkWidget *share = gtk_label_new(clawt_json_string(row, "share", ""));
	GtkWidget *cost = gtk_label_new(clawt_json_string(row, "cost", ""));
	const gchar *subtitle = clawt_json_string(row, "subtitle", NULL);

	gtk_widget_set_margin_top(box, 10);
	gtk_widget_set_margin_bottom(box, 10);
	gtk_widget_set_margin_start(box, 14);
	gtk_widget_set_margin_end(box, 14);

	gtk_box_append(GTK_BOX(top),
		       lead != NULL ? lead
				    : chip_new(clawt_json_string(row, "color",
								 NULL)));

	gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
	gtk_box_append(GTK_BOX(words), title);
	if (subtitle != NULL && *subtitle != '\0') {
		GtkWidget *sub = caption_label(subtitle, TRUE);

		gtk_label_set_xalign(GTK_LABEL(sub), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
		gtk_box_append(GTK_BOX(words), sub);
	}
	gtk_widget_set_hexpand(words, TRUE);
	gtk_widget_set_valign(words, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(top), words);

	gtk_widget_add_css_class(share, "dim-label");
	gtk_widget_add_css_class(share, "numeric");
	gtk_label_set_xalign(GTK_LABEL(share), 1.0f);
	gtk_size_group_add_widget(spend->share_group, share);
	gtk_box_append(GTK_BOX(top), share);

	gtk_widget_add_css_class(cost, "heading");
	gtk_widget_add_css_class(cost, "numeric");
	gtk_label_set_xalign(GTK_LABEL(cost), 1.0f);
	gtk_size_group_add_widget(spend->cost_group, cost);
	gtk_box_append(GTK_BOX(top), cost);

	gtk_box_append(GTK_BOX(box), top);
	gtk_box_append(GTK_BOX(box), bar);

	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(list_row), box);
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(list_row),
					 activatable);
	gtk_widget_add_css_class(list_row, "clawt-spend-row");
	if (hint != NULL)
		gtk_widget_set_tooltip_text(list_row, hint);
	g_object_set_data_full(G_OBJECT(list_row), "spend-key",
			       g_strdup(clawt_json_string(row, "key", "")),
			       g_free);

	return list_row;
}

static void
append_nothing(
	GtkWidget *list
){
	GtkWidget *row = adw_action_row_new();

	clawt_gtk_set_row_text(row, "Nothing recorded",
			       "No turns in this period");
	gtk_list_box_append(GTK_LIST_BOX(list), row);
}

/*
 * Agents x tags: one stacked bar per agent, its tags side by side in
 * the widths the model apportioned, with the legend saying which is
 * which.  Everything else: the model's rows, one colour each.
 */
static void
fill_breakdown(
	Spend *spend,
	JsonObject *model
){
	gboolean agent_tags = view_is(spend, "agent-tags");
	gboolean clickable = view_is(spend, "agents") ||
		view_is(spend, "tags") || agent_tags;
	JsonArray *rows = member_array(model, agent_tags ? "agents" : "rows");
	const gchar *hint = NULL;
	guint i;

	gtk_list_box_remove_all(GTK_LIST_BOX(spend->breakdown));

	if (view_is(spend, "agents"))
		hint = "Show this agent's tags";
	else if (view_is(spend, "tags"))
		hint = "Highlight in the trend";
	else if (agent_tags)
		hint = "Only this agent, or every agent again";

	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
		JsonObject *row = json_array_get_object_element(rows, i);

		gtk_list_box_append(GTK_LIST_BOX(spend->breakdown),
			breakdown_row_new(spend, row, NULL,
				bar_new(clawt_json_int(row, "bar", 0),
					clawt_json_string(row, "color", NULL),
					agent_tags ? member_array(row,
								  "segments")
						   : NULL,
					NULL),
				clickable, hint));
	}

	if (rows == NULL || json_array_get_length(rows) == 0)
		append_nothing(spend->breakdown);

	fill_legend(spend, spend->breakdown_legend,
		    agent_tags ? member_array(model, "legend") : NULL, FALSE);
	mark_highlight_in(spend, spend->breakdown);
}

/* The UpSet list: every exact set of tags, the Tags view only. */
static void
fill_sets(
	Spend *spend,
	JsonObject *model
){
	JsonArray *sets = member_array(model, "sets");
	JsonArray *columns = member_array(model, "rows");
	g_autoptr(JsonArray) named = json_array_new();
	guint i;

	gtk_list_box_remove_all(GTK_LIST_BOX(spend->sets));

	/* untagged is the empty set, not a column of its own */
	for (i = 0; columns != NULL && i < json_array_get_length(columns); i++) {
		JsonObject *column = json_array_get_object_element(columns, i);

		if (g_strcmp0(clawt_json_string(column, "key", NULL),
			      "untagged") != 0)
			json_array_add_element(named,
				json_node_copy(json_array_get_element(columns,
								      i)));
	}

	for (i = 0; sets != NULL && i < json_array_get_length(sets); i++) {
		JsonObject *set = json_array_get_object_element(sets, i);

		gtk_list_box_append(GTK_LIST_BOX(spend->sets),
			breakdown_row_new(spend, set,
				dots_new(named, member_array(set, "tags")),
				bar_new(clawt_json_int(set, "bar", 0), NULL,
					NULL, member_array(set, "colors")),
				FALSE, NULL));
	}

	gtk_widget_set_visible(spend->sets_card, view_is(spend, "tags") &&
			       sets != NULL && json_array_get_length(sets) > 0);
}

/* ── Cards ───────────────────────────────────────────────────────── */

static GtkWidget *
card_new(
	JsonObject *card
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *label = caption_label(clawt_json_string(card, "label", ""),
					 TRUE);
	GtkWidget *value = gtk_label_new(clawt_json_string(card, "value", ""));
	const gchar *detail = clawt_json_string(card, "detail", NULL);

	gtk_widget_add_css_class(box, "card");
	gtk_widget_add_css_class(box, "clawt-spend-card");
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_add_css_class(value, "title-2");
	gtk_widget_add_css_class(value, "numeric");
	gtk_label_set_xalign(GTK_LABEL(value), 0.0f);
	gtk_box_append(GTK_BOX(box), label);
	gtk_box_append(GTK_BOX(box), value);

	if (detail != NULL && *detail != '\0') {
		GtkWidget *more = caption_label(detail, TRUE);

		gtk_label_set_xalign(GTK_LABEL(more), 0.0f);
		gtk_label_set_wrap(GTK_LABEL(more), TRUE);
		/*
		 * A wrapping label asks for its unwrapped width, and the
		 * homogeneous flow box gives every card the widest one's: a
		 * long media line would push the fifth card onto a line of
		 * its own.
		 */
		gtk_label_set_max_width_chars(GTK_LABEL(more), 18);
		gtk_box_append(GTK_BOX(box), more);
	}

	return box;
}

static void
fill_cards(
	Spend *spend,
	JsonObject *model
){
	JsonArray *cards = member_array(model, "cards");
	guint i;

	gtk_flow_box_remove_all(GTK_FLOW_BOX(spend->cards));

	for (i = 0; cards != NULL && i < json_array_get_length(cards); i++) {
		GtkWidget *card = card_new(json_array_get_object_element(cards,
									  i));

		gtk_flow_box_append(GTK_FLOW_BOX(spend->cards), card);
		gtk_widget_set_focusable(gtk_widget_get_parent(card), FALSE);
	}
}

/* ── Drawing the model ───────────────────────────────────────────── */

static void
set_banner(
	Spend *spend,
	const gchar *text
){
	gtk_label_set_text(GTK_LABEL(spend->banner), text != NULL ? text : "");
	gtk_widget_set_visible(spend->banner, text != NULL);
}

static void
draw_model(Spend *spend)
{
	JsonObject *model = model_object(spend);
	JsonObject *trend = member_object(model, "trend");
	JsonArray *series = member_array(trend, "series");
	const gchar *note = clawt_json_string(model, "note", NULL);

	g_clear_object(&spend->tip);
	spend->hover = -1;

	fill_cards(spend, model);

	/* a single series is "Total": nothing to pick out of one */
	gtk_widget_set_visible(spend->trend_card, trend != NULL);
	fill_legend(spend, spend->trend_legend, series,
		    series != NULL && json_array_get_length(series) > 1);
	mark_highlight_in(spend, spend->trend_legend);
	gtk_widget_queue_draw(spend->trend_area);

	gtk_label_set_text(GTK_LABEL(spend->breakdown_title),
			   clawt_usage_chart_view_label(spend->view));
	gtk_widget_set_visible(gtk_widget_get_parent(spend->breakdown),
			       model != NULL);
	if (model != NULL) {
		fill_breakdown(spend, model);
		fill_sets(spend, model);
	} else {
		gtk_widget_set_visible(spend->sets_card, FALSE);
	}

	gtk_label_set_text(GTK_LABEL(spend->note), note != NULL ? note : "");
	gtk_widget_set_visible(spend->note, note != NULL && *note != '\0');
}

/* ── Reading ─────────────────────────────────────────────────────── */

/*
 * agent.list, for the agent filter and the faces: id -> color_resolved,
 * so an agent's bars are the colour its avatar is everywhere else.
 * The drop-down is refilled only when the ids changed, so a refresh
 * does not reset somebody's open menu.
 */
static JsonObject *
read_agents(
	Spend *spend,
	ClawtWindow *self
){
	g_autoptr(JsonNode) reply = clawt_window_request_quiet(self,
							       "agent.list",
							       NULL);
	JsonObject *root = reply != NULL ? clawt_payload_of(reply) : NULL;
	JsonArray *agents = member_array(root, "agents");
	JsonObject *colors = json_object_new();
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	gboolean same;
	guint i;

	g_ptr_array_add(ids, g_strdup(""));
	g_ptr_array_add(names, g_strdup("All agents"));

	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		JsonObject *agent = json_array_get_object_element(agents, i);
		const gchar *id = clawt_json_string(agent, "id", NULL);
		const gchar *color = clawt_json_string(agent, "color_resolved",
						       NULL);

		if (id == NULL)
			continue;
		if (color != NULL)
			json_object_set_string_member(colors, id, color);
		g_ptr_array_add(ids, g_strdup(id));
		g_ptr_array_add(names, g_strdup(clawt_json_string(agent, "name",
								  id)));
	}

	/*
	 * A filter on an agent the list no longer has keeps its entry:
	 * a menu that cannot show the current value would quietly put
	 * "All agents" in its place.
	 */
	if (spend->agent != NULL &&
	    !g_ptr_array_find_with_equal_func(ids, spend->agent, g_str_equal,
					      NULL)) {
		g_ptr_array_add(ids, g_strdup(spend->agent));
		g_ptr_array_add(names, g_strdup(spend->agent));
	}

	same = spend->agent_ids != NULL && spend->agent_ids->len == ids->len;
	for (i = 0; same && i < ids->len; i++)
		same = g_strcmp0(g_ptr_array_index(ids, i),
				 g_ptr_array_index(spend->agent_ids, i)) == 0;

	if (!same) {
		g_autoptr(GtkStringList) list = gtk_string_list_new(NULL);
		guint want = 0;

		for (i = 0; i < names->len; i++) {
			gtk_string_list_append(list,
					       g_ptr_array_index(names, i));
			if (g_strcmp0(g_ptr_array_index(ids, i),
				      spend->agent) == 0)
				want = i;
		}

		spend->filling = TRUE;
		gtk_drop_down_set_model(spend->agent_drop, G_LIST_MODEL(list));
		gtk_drop_down_set_selected(spend->agent_drop, want);
		spend->filling = FALSE;

		if (spend->agent_ids != NULL)
			g_ptr_array_unref(spend->agent_ids);
		spend->agent_ids = g_steal_pointer(&ids);
	}

	return colors;
}

/* One usage.ledger read; the GError says why when it is NULL. */
static JsonNode *
read_ledger(
	ClawtWindow	*self,
	gint64		 since,
	const gchar	*by,
	const gchar	*agent,
	GError		**error
){
	return clawt_gtk_request(self->client, "usage.ledger",
				    clawt_usage_ledger_payload(since, by, agent),
				    error);
}

static void
refresh_spend_once(
	ClawtWindow *self
){
	Spend *spend = spend_of(self);
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) trend_error = NULL;
	g_autoptr(JsonNode) breakdown = NULL;
	g_autoptr(JsonNode) trend = NULL;
	g_autoptr(JsonObject) colors = NULL;
	const gchar *agent;
	const gchar *trend_by = clawt_usage_chart_view_trend_by(spend->view);
	gint64 since = clawt_usage_chart_period_since(
		spend->period, g_get_real_time() / G_USEC_PER_SEC);

	colors = read_agents(spend, self);
	agent = view_takes_agent(spend) ? spend->agent : NULL;
	gtk_widget_set_visible(spend->agent_box, view_takes_agent(spend));

	/*
	 * Not clawt_window_request(): a failure here would be a toast on
	 * every cost event while the page is up.  The daemon's sentence
	 * goes in the page's own line instead, verbatim.
	 */
	breakdown = read_ledger(self, since,
				clawt_usage_chart_view_by(spend->view), agent,
				&error);
	if (breakdown == NULL) {
		set_banner(spend, error != NULL ? error->message
					 : "The ledger did not answer.");
		g_clear_pointer(&spend->model, json_node_unref);
		draw_model(spend);
		return;
	}

	/*
	 * A daemon older than 0.86.0 has no day,tag or day,agent: ask for
	 * the day totals and draw one series, which the legend says.
	 */
	trend = read_ledger(self, since, trend_by, agent, &trend_error);
	if (trend == NULL && g_strcmp0(trend_by, "day") != 0 &&
	    g_error_matches(trend_error, CLAWT_ERROR,
			    CLAWT_ERROR_INVALID_ARGUMENT)) {
		g_clear_error(&trend_error);
		trend = read_ledger(self, since, "day", agent, &trend_error);
	}

	set_banner(spend, NULL);
	g_clear_pointer(&spend->model, json_node_unref);
	spend->model = clawt_usage_chart_model(
		clawt_payload_of(breakdown),
		trend != NULL ? clawt_payload_of(trend) : NULL, colors);
	draw_model(spend);
}

void
clawt_gtk_refresh_spend(
	ClawtWindow *self
){
	Spend *spend = spend_of(self);

	if (spend->root == NULL)
		return;

	if (!clawt_gtk_refresh_enter(self, CLAWT_REFRESH_SPEND))
		return;

	do {
		refresh_spend_once(self);
	} while (clawt_gtk_refresh_repeat(self, CLAWT_REFRESH_SPEND));
}

/* ── Live ────────────────────────────────────────────────────────── */

/*
 * What moves the page: a turn priced, and anything the usage or
 * spending families publish (a limit reached, a provider read).
 * Prefixes rather than a list, so a kind added to either family later
 * moves the page too.
 */
static gboolean
spend_event_refreshes(
	const gchar *kind
){
	if (kind == NULL)
		return FALSE;

	return g_strcmp0(kind, "turn.cost") == 0 ||
	       g_str_has_prefix(kind, "usage.") ||
	       g_str_has_prefix(kind, "spending.");
}

static gboolean
on_settled(
	gpointer user_data
){
	Spend *spend = spend_of(user_data);
	ClawtWindow *self = user_data;

	g_clear_pointer(&spend->settle, g_source_unref);

	if (clawt_gtk_current_page(self) == CLAWT_PAGE_SPEND)
		clawt_gtk_refresh_spend(self);

	return G_SOURCE_REMOVE;
}

void
clawt_gtk_spend_on_event(
	ClawtWindow	*self,
	ClawtEvent	*event
){
	Spend *spend = spend_of(self);
	g_autoptr(GMainContext) context = NULL;

	if (spend->root == NULL ||
	    clawt_gtk_current_page(self) != CLAWT_PAGE_SPEND ||
	    !spend_event_refreshes(clawt_event_get_kind(event)))
		return;

	/* already waiting: this event rides on that read */
	if (spend->settle != NULL)
		return;

	/* the context the source runs on is named here, where it is attached */
	context = g_main_context_ref_thread_default();
	spend->settle = g_timeout_source_new(SPEND_SETTLE_MS);
	g_source_set_callback(spend->settle, on_settled, g_object_ref(self),
			      g_object_unref);
	g_source_attach(spend->settle, context);
}

/* ── Controls ────────────────────────────────────────────────────── */

static void
on_period_toggled(
	GtkToggleButton	*button,
	gpointer	 user_data
){
	Spend *spend = spend_of(user_data);

	if (spend->filling || !gtk_toggle_button_get_active(button))
		return;

	spend->period = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button),
							  "index"));
	clawt_gtk_refresh_spend(user_data);
}

static void
select_view(
	Spend *spend,
	guint view
){
	spend->view = view;
	g_clear_pointer(&spend->highlight, g_free);

	spend->filling = TRUE;
	if (view < G_N_ELEMENTS(spend->views) && spend->views[view] != NULL)
		gtk_toggle_button_set_active(
			GTK_TOGGLE_BUTTON(spend->views[view]), TRUE);
	spend->filling = FALSE;
}

static void
on_view_toggled(
	GtkToggleButton	*button,
	gpointer	 user_data
){
	Spend *spend = spend_of(user_data);

	if (spend->filling || !gtk_toggle_button_get_active(button))
		return;

	select_view(spend, GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button),
						       "index")));
	clawt_gtk_refresh_spend(user_data);
}

static void
select_agent(
	Spend *spend,
	const gchar *id
){
	guint i;

	g_clear_pointer(&spend->agent, g_free);
	if (id != NULL && *id != '\0')
		spend->agent = g_strdup(id);

	spend->filling = TRUE;
	for (i = 0; spend->agent_ids != NULL && i < spend->agent_ids->len; i++)
		if (g_strcmp0(g_ptr_array_index(spend->agent_ids, i),
			      id != NULL ? id : "") == 0)
			gtk_drop_down_set_selected(spend->agent_drop, i);
	spend->filling = FALSE;
}

static void
on_agent_selected(
	GObject		*object,
	GParamSpec	*pspec,
	gpointer	 user_data
){
	Spend *spend = spend_of(user_data);
	guint index_ = gtk_drop_down_get_selected(spend->agent_drop);

	if (spend->filling || spend->agent_ids == NULL ||
	    index_ >= spend->agent_ids->len)
		return;

	g_clear_pointer(&spend->agent, g_free);
	if (index_ > 0)
		spend->agent = g_strdup(g_ptr_array_index(spend->agent_ids,
							 index_));
	clawt_gtk_refresh_spend(user_data);
}

/*
 * A breakdown row clicked.  Agents: that agent's tags (Agents x tags,
 * narrowed to it -- when the daemon still has it; a removed agent's
 * spend is history, and the filter would only answer "no such agent").
 * Agents x tags: narrow to it, or widen again.  Tags: highlight it.
 */
static void
on_row_activated(
	GtkListBox	*list,
	GtkListBoxRow	*row,
	gpointer	 user_data
){
	Spend *spend = spend_of(user_data);
	const gchar *key = g_object_get_data(G_OBJECT(row), "spend-key");
	g_autofree gchar *agent = NULL;

	if (key == NULL)
		return;

	if (view_is(spend, "tags")) {
		spend_toggle_highlight(spend, key);
		return;
	}

	/* the row goes in the refresh below; keep the id it carried */
	agent = g_strdup(key);

	if (view_is(spend, "agents")) {
		gboolean listed = spend->agent_ids != NULL &&
			g_ptr_array_find_with_equal_func(spend->agent_ids, agent,
							 g_str_equal, NULL);

		select_view(spend, clawt_usage_chart_view_index("agent-tags"));
		select_agent(spend, listed ? agent : NULL);
		clawt_gtk_refresh_spend(user_data);
		return;
	}

	if (view_is(spend, "agent-tags")) {
		select_agent(spend, g_strcmp0(spend->agent, agent) == 0
					    ? NULL : agent);
		clawt_gtk_refresh_spend(user_data);
	}
}

/* A row of linked toggles from a library list, one of them active. */
static GtkWidget *
toggle_group_new(
	GtkWidget	**buttons,
	guint		  max,
	guint		  count,
	const gchar	*(*label)(guint),
	guint		  active,
	GCallback	  handler,
	ClawtWindow	*self
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *first = NULL;
	guint i;

	gtk_widget_add_css_class(box, "linked");

	for (i = 0; i < count && i < max; i++) {
		GtkWidget *button = gtk_toggle_button_new_with_label(label(i));

		if (first == NULL)
			first = button;
		else
			gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button),
						    GTK_TOGGLE_BUTTON(first));
		if (i == active)
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button),
						     TRUE);
		g_object_set_data(G_OBJECT(button), "index",
				  GUINT_TO_POINTER(i));
		g_signal_connect(button, "toggled", handler, self);
		gtk_box_append(GTK_BOX(box), button);
		buttons[i] = button;
	}

	return box;
}

/* ── Building ────────────────────────────────────────────────────── */

static GtkWidget *
section_card_new(
	const gchar	*title,
	GtkWidget	**title_label
){
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	GtkWidget *label = gtk_label_new(title);

	gtk_widget_add_css_class(label, "title-4");
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_box_append(GTK_BOX(card), label);
	if (title_label != NULL)
		*title_label = label;

	return card;
}

static GtkWidget *
legend_flow_new(void)
{
	GtkWidget *flow = gtk_flow_box_new();

	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 12);
	gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 2);
	gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 2);
	gtk_widget_set_halign(flow, GTK_ALIGN_START);
	gtk_widget_set_visible(flow, FALSE);

	return flow;
}

static GtkWidget *
spend_list_new(void)
{
	GtkWidget *list = gtk_list_box_new();

	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	gtk_widget_set_valign(list, GTK_ALIGN_START);

	return list;
}

/* The page is going: nothing may draw into it or re-read for it now. */
static void
on_root_destroy(
	GtkWidget	*widget,
	gpointer	 user_data
){
	Spend *spend = user_data;

	if (spend->root == widget)
		spend_clear(spend);
}

GtkWidget *
clawt_gtk_build_spend_page(
	ClawtWindow *self
){
	Spend *spend = spend_of(self);
	GtkWidget *scroll = gtk_scrolled_window_new();
	GtkWidget *clamp = adw_clamp_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *second = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *agent_label = gtk_label_new("Agent");
	GtkWidget *views;
	GtkWidget *periods;
	GtkWidget *breakdown_card;
	GtkWidget *sets_caption;
	GtkStringList *all = gtk_string_list_new(NULL);

	spend->root = scroll;
	spend->hover = -1;
	spend->tip_day = -1;
	spend->period = clawt_usage_chart_period_default();
	spend->view = 0;
	spend->share_group = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
	spend->cost_group = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);

	/* setting the toggles' first state is building, not a change */
	spend->filling = TRUE;

	gtk_widget_set_margin_top(box, 18);
	gtk_widget_set_margin_bottom(box, 24);
	gtk_widget_set_margin_start(box, 18);
	gtk_widget_set_margin_end(box, 18);

	/* the view on the first line; the period and the agent filter under it */
	views = toggle_group_new(spend->views, G_N_ELEMENTS(spend->views),
				 clawt_usage_chart_view_count(),
				 clawt_usage_chart_view_label, spend->view,
				 G_CALLBACK(on_view_toggled), self);
	gtk_widget_set_halign(views, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(controls), views);

	periods = toggle_group_new(spend->periods, G_N_ELEMENTS(spend->periods),
				   clawt_usage_chart_period_count(),
				   clawt_usage_chart_period_label,
				   spend->period,
				   G_CALLBACK(on_period_toggled), self);
	gtk_widget_set_hexpand(periods, TRUE);
	gtk_widget_set_halign(periods, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(second), periods);

	spend->agent_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(agent_label, "dim-label");
	gtk_string_list_append(all, "All agents");
	spend->agent_drop = GTK_DROP_DOWN(gtk_drop_down_new(G_LIST_MODEL(all),
							   NULL));
	/* a fleet can be long: type to find an agent, matched on its name */
	{
		g_autoptr(GtkExpression) name = gtk_property_expression_new(
			GTK_TYPE_STRING_OBJECT, NULL, "string");

		gtk_drop_down_set_expression(spend->agent_drop, name);
	}
	gtk_drop_down_set_enable_search(spend->agent_drop, TRUE);
	gtk_box_append(GTK_BOX(spend->agent_box), agent_label);
	gtk_box_append(GTK_BOX(spend->agent_box), GTK_WIDGET(spend->agent_drop));
	gtk_box_append(GTK_BOX(second), spend->agent_box);
	gtk_box_append(GTK_BOX(controls), second);
	gtk_box_append(GTK_BOX(box), controls);

	spend->banner = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(spend->banner), TRUE);
	gtk_label_set_xalign(GTK_LABEL(spend->banner), 0.0f);
	gtk_widget_add_css_class(spend->banner, "error");
	gtk_widget_set_visible(spend->banner, FALSE);
	gtk_box_append(GTK_BOX(box), spend->banner);

	/* the headline cards, as many to a line as fit */
	spend->cards = gtk_flow_box_new();
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(spend->cards),
					GTK_SELECTION_NONE);
	gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(spend->cards), TRUE);
	gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(spend->cards), 2);
	gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(spend->cards), 5);
	gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(spend->cards), 12);
	gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(spend->cards), 12);
	gtk_box_append(GTK_BOX(box), spend->cards);

	/* the trend */
	spend->trend_card = section_card_new("Daily spend", NULL);
	gtk_widget_add_css_class(spend->trend_card, "card");
	gtk_widget_add_css_class(spend->trend_card, "clawt-spend-section");
	spend->trend_legend = legend_flow_new();
	gtk_box_append(GTK_BOX(spend->trend_card), spend->trend_legend);
	spend->trend_area = gtk_drawing_area_new();
	gtk_widget_set_size_request(spend->trend_area, -1, TREND_HEIGHT);
	gtk_widget_set_hexpand(spend->trend_area, TRUE);
	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(spend->trend_area),
				       draw_trend, spend, NULL);
	gtk_widget_set_has_tooltip(spend->trend_area, TRUE);
	g_signal_connect(spend->trend_area, "query-tooltip",
			 G_CALLBACK(on_trend_tooltip), spend);
	{
		GtkEventController *motion = gtk_event_controller_motion_new();

		g_signal_connect(motion, "motion",
				 G_CALLBACK(on_trend_motion), spend);
		g_signal_connect(motion, "leave", G_CALLBACK(on_trend_leave),
				 spend);
		gtk_widget_add_controller(spend->trend_area, motion);
	}
	gtk_box_append(GTK_BOX(spend->trend_card), spend->trend_area);
	gtk_widget_set_visible(spend->trend_card, FALSE);
	gtk_box_append(GTK_BOX(box), spend->trend_card);

	/* the breakdown */
	breakdown_card = section_card_new("", &spend->breakdown_title);
	spend->breakdown_legend = legend_flow_new();
	gtk_box_append(GTK_BOX(breakdown_card), spend->breakdown_legend);
	spend->breakdown = spend_list_new();
	g_signal_connect(spend->breakdown, "row-activated",
			 G_CALLBACK(on_row_activated), self);
	gtk_box_append(GTK_BOX(breakdown_card), spend->breakdown);
	gtk_widget_set_visible(breakdown_card, FALSE);
	gtk_box_append(GTK_BOX(box), breakdown_card);

	/* the exact tag sets, under Tags */
	spend->sets_card = section_card_new("Tag sets", NULL);
	sets_caption = caption_label(
		"Each exact set of tags a turn carried, a dot per tag in the "
		"order above.", TRUE);
	gtk_label_set_xalign(GTK_LABEL(sets_caption), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(sets_caption), TRUE);
	gtk_box_append(GTK_BOX(spend->sets_card), sets_caption);
	spend->sets = spend_list_new();
	gtk_box_append(GTK_BOX(spend->sets_card), spend->sets);
	gtk_widget_set_visible(spend->sets_card, FALSE);
	gtk_box_append(GTK_BOX(box), spend->sets_card);

	spend->note = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(spend->note), TRUE);
	gtk_label_set_xalign(GTK_LABEL(spend->note), 0.0f);
	gtk_widget_add_css_class(spend->note, "dim-label");
	gtk_widget_set_visible(spend->note, FALSE);
	gtk_box_append(GTK_BOX(box), spend->note);

	/* connected after the initial selection, so building is not a change */
	g_signal_connect(spend->agent_drop, "notify::selected",
			 G_CALLBACK(on_agent_selected), self);
	spend->filling = FALSE;
	g_signal_connect(scroll, "destroy", G_CALLBACK(on_root_destroy), spend);

	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 1100);
	adw_clamp_set_tightening_threshold(ADW_CLAMP(clamp), 800);
	adw_clamp_set_child(ADW_CLAMP(clamp), box);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), clamp);
	/* a wrapping label's natural width is unwrapped: never scroll sideways */
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
				       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);

	return scroll;
}
