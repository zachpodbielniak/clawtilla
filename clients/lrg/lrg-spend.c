/*
 * lrg-spend.c - The Spend page: what the fleet spent, charted
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Mirrors clients/gtk/gtk-spend.c, after Fleet under Work.  Two
 * usage.ledger reads -- the view's breakdown and its trend -- become one
 * chart model in libclawt (clawt_usage_chart_model()), and this file
 * only lays that out: segmented Period and View controls, an agent
 * filter on the views that take one, the headline cards, a stacked bar
 * per day with gridlines, cost ticks and a readout under the pointer,
 * the breakdown's bars with their colour, cost and share, the tag-set
 * matrix on Tags, and one stacked bar per agent on Agents x tags.  Every
 * number, word and colour of the data comes from the model; the theme
 * gives only the chrome around it (text, gridlines, the readout's
 * surface).  What the page decides -- the frames, the fallback to a
 * plain day trend, what a click does, the axis -- is lrg-spend-model.c,
 * tested without a window.
 *
 * The charts are LrgCustomWidgets drawing on the paint list, the way the
 * generated faces are (lrg-face.c): rounded rectangles, circles, lines
 * and text in the theme's UI font.
 *
 * Reads are coalesced like the board's: a burst of turn.cost, usage.*
 * and spending.* events is one pair of reads on the next idle, and one
 * still in flight schedules one more after it lands.  Nothing is read
 * while the page is not showing.
 */

#include "clawt-lrg.h"
#include "clawt-lrg-spend-model.h"

#include <string.h>

/* The trend's height, and the sizes of the breakdown's pieces. */
#define TREND_HEIGHT  (240.0f)
#define BAR_HEIGHT    (12.0f)
#define CHIP_SIZE     (12.0f)
#define DOT_PITCH     (20.0f)
#define CARD_WIDTH    (180.0f)
#define LABEL_WIDTH   (150.0f)
#define COST_WIDTH    (84.0f)
#define SHARE_WIDTH   (52.0f)

/* A series drawn behind a lit one is this faint. */
#define DIM_ALPHA     (0.22f)

/* Where a bar keeps its segments, for bar_add(). */
#define BAR_STATE_KEY "clawt-spend-bar"

static struct {
    ClawtLrgApp    *app;
    ClawtLrgSpend  *model;
    LrgWidget      *page;
    GPtrArray      *periods;     /* the period buttons, in library order */
    GPtrArray      *views;       /* the view buttons, in library order */
    LrgWidget      *agent_row;
    LrgWidget      *agent_slot;
    LrgWidget      *agent_combo;
    gchar          *agent_signature;
    LrgWidget      *content;

    /* ── the read in flight ── */
    guint           seq;
    gboolean        fetching;
    gboolean        again;
    guint           idle_id;
    gboolean        breakdown_done;
    gboolean        trend_done;
    JsonNode       *breakdown;   /* this read's replies, ref'd */
    JsonNode       *trend;
    gchar          *failure;     /* the daemon's sentence, verbatim */

    /* ── a click, done on the next idle ── */
    gchar          *pending_click;
    guint           click_idle;
} spend;

static void schedule_read(ClawtLrgApp *app);
static void draw(ClawtLrgApp *app);

static gboolean
page_showing(ClawtLrgApp *app)
{
    return app->page == CLAWT_PAGE_SPEND;
}

/* ── Reading JSON ─────────────────────────────────────────────────── */

static JsonObject *
array_object(JsonArray *array, guint i)
{
    JsonNode *node;

    if (array == NULL || i >= json_array_get_length(array))
        return NULL;

    node = json_array_get_element(array, i);
    return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static JsonArray *
member_array(JsonObject *object, const gchar *name)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, name))
        return NULL;

    node = json_object_get_member(object, name);
    return JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static gint64
array_int(JsonArray *array, guint i)
{
    JsonNode *node;

    if (array == NULL || i >= json_array_get_length(array))
        return 0;

    node = json_array_get_element(array, i);
    return JSON_NODE_HOLDS_VALUE(node) ? json_node_get_int(node) : 0;
}

static const gchar *
array_string(JsonArray *array, guint i)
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

/* ── Colours ──────────────────────────────────────────────────────── */

/*
 * "#rrggbb" or "#rgb" -- what clawt_usage_chart_color() hands out, and
 * an agent's own colour as typed -- in graylib's terms.  Anything else
 * is grey, the model's colour for untagged.
 */
static void
hex_color(const gchar *hex, GrlColor *out)
{
    gint digits[6];
    gsize len;
    guint i;

    out->r = out->g = out->b = 0x8b;
    out->a = 0xff;

    if (hex == NULL || hex[0] != '#')
        return;

    len = strlen(hex + 1);
    if (len != 3 && len != 6)
        return;

    for (i = 0; i < len; i++) {
        digits[i] = g_ascii_xdigit_value(hex[1 + i]);
        if (digits[i] < 0)
            return;
    }

    if (len == 3) {
        out->r = (guint8)(digits[0] * 17);
        out->g = (guint8)(digits[1] * 17);
        out->b = (guint8)(digits[2] * 17);
    } else {
        out->r = (guint8)(digits[0] * 16 + digits[1]);
        out->g = (guint8)(digits[2] * 16 + digits[3]);
        out->b = (guint8)(digits[4] * 16 + digits[5]);
    }
}

/* A theme colour at @alpha of its own, or a grey when the theme has none. */
static GrlColor
theme_color(const GrlColor *color, guint8 fallback, gfloat alpha)
{
    GrlColor out;

    out.r = out.g = out.b = fallback;
    out.a = 0xff;
    if (color != NULL)
        out = *color;

    out.a = (guint8)((gfloat)out.a * alpha);
    return out;
}

/* ── A bar: one colour, or an agent's tags side by side ───────────── */

typedef struct {
    guint    width;   /* thousandths of the bar */
    GrlColor color;
} Segment;

typedef struct {
    guint   length;    /* thousandths of the widget's width */
    GArray *segments;  /* Segment */
} BarState;

static void
bar_state_free(gpointer data)
{
    BarState *state = data;

    g_array_unref(state->segments);
    g_free(state);
}

/*
 * A rounded track the full width and the bar over it.  Only the outer
 * ends are rounded, so an agent's segments meet edge to edge and read as
 * one bar.
 */
static void
bar_paint(LrgCustomWidget *widget, LrgPaintList *list, gfloat x, gfloat y,
          gfloat width, gfloat height, gpointer user_data)
{
    BarState *state = user_data;
    LrgTheme *theme = lrg_widget_get_theme(LRG_WIDGET(widget));
    GrlColor track = theme_color(lrg_theme_get_border_color(theme), 0x80,
                                 0.28f);
    gfloat thick = MIN(BAR_HEIGHT, height);
    gfloat top = y + (height - thick) / 2.0f;
    gfloat radius = thick / 2.0f;
    gfloat whole = width * (gfloat)state->length / 1000.0f;
    gfloat at = x;
    guint last = 0;
    guint i;

    lrg_paint_list_rect(list, x, top, width, thick, radius, &track);

    if (whole <= 0.0f)
        return;

    /* the last segment with any width takes the rounded right end */
    for (i = 0; i < state->segments->len; i++)
        if (g_array_index(state->segments, Segment, i).width > 0)
            last = i;

    for (i = 0; i < state->segments->len; i++) {
        Segment *one = &g_array_index(state->segments, Segment, i);
        gfloat w = whole * (gfloat)one->width / 1000.0f;
        LrgCornerRadii radii = { 0.0f, 0.0f, 0.0f, 0.0f };

        if (one->width == 0)
            continue;

        if (at <= x + 0.5f)
            radii.top_left = radii.bottom_left = radius;
        if (i == last)
            radii.top_right = radii.bottom_right = radius;

        /* a sliver still shows: a priced row never draws as nothing */
        lrg_paint_list_rect_ex(list, at, top, MAX(w, 2.0f), thick, &radii,
                               &one->color, NULL, 0.0f, NULL);
        at += w;
    }
}

static const LrgCustomWidgetFuncs bar_funcs = {
    NULL, bar_paint, NULL, NULL, { NULL }
};

/* @length in thousandths of the row; fill it with bar_add() */
static LrgWidget *
bar_new(guint length)
{
    LrgCustomWidget *bar = lrg_custom_widget_new();
    BarState *state = g_new0(BarState, 1);

    state->length = MIN(length, 1000u);
    state->segments = g_array_new(FALSE, TRUE, sizeof(Segment));

    /* borrowed: the funcs' destroy frees it with the widget */
    g_object_set_data(G_OBJECT(bar), BAR_STATE_KEY, state);
    lrg_custom_widget_set_paint_box(bar, FALSE);
    lrg_custom_widget_set_preferred_width(bar, 80.0f);
    lrg_custom_widget_set_preferred_height(bar, BAR_HEIGHT + 4.0f);
    lrg_custom_widget_set_funcs(bar, &bar_funcs, state, bar_state_free);
    lrg_widget_set_fill_weight(LRG_WIDGET(bar), 2.0f);
    lrg_widget_set_valign(LRG_WIDGET(bar), LRG_ALIGN_CENTER);

    return LRG_WIDGET(bar);
}

/* one more segment, @width thousandths of the bar, in the model's colour */
static void
bar_add(LrgWidget *bar, guint width, const gchar *color, gboolean dim)
{
    BarState *state = g_object_get_data(G_OBJECT(bar), BAR_STATE_KEY);
    Segment one;

    if (state == NULL)
        return;

    one.width = width;
    hex_color(color, &one.color);
    if (dim)
        one.color.a = (guint8)(255.0f * DIM_ALPHA);
    g_array_append_val(state->segments, one);
}

/* ── A chip: a series' key in the legend and on its row ───────────── */

static void
chip_paint(LrgCustomWidget *widget, LrgPaintList *list, gfloat x, gfloat y,
           gfloat width, gfloat height, gpointer user_data)
{
    GrlColor *color = user_data;
    gfloat side = MIN(CHIP_SIZE, MIN(width, height));

    (void)widget;
    lrg_paint_list_rect(list, x + (width - side) / 2.0f,
                        y + (height - side) / 2.0f, side, side,
                        side / 3.0f, color);
}

static const LrgCustomWidgetFuncs chip_funcs = {
    NULL, chip_paint, NULL, NULL, { NULL }
};

static LrgWidget *
chip_new(const gchar *color)
{
    LrgCustomWidget *chip = lrg_custom_widget_new();
    GrlColor *state = g_new0(GrlColor, 1);

    hex_color(color, state);
    lrg_custom_widget_set_paint_box(chip, FALSE);
    lrg_custom_widget_set_funcs(chip, &chip_funcs, state, g_free);
    lrg_widget_set_min_size(LRG_WIDGET(chip), CHIP_SIZE + 4.0f,
                            CHIP_SIZE + 4.0f);
    lrg_widget_set_max_size(LRG_WIDGET(chip), CHIP_SIZE + 4.0f,
                            CHIP_SIZE + 4.0f);
    lrg_widget_set_valign(LRG_WIDGET(chip), LRG_ALIGN_CENTER);

    return LRG_WIDGET(chip);
}

/* ── The tag-set matrix's dots ────────────────────────────────────── */

typedef struct {
    GArray *colors;    /* GrlColor per column */
    GArray *member;    /* gboolean per column */
} DotsState;

static void
dots_state_free(gpointer data)
{
    DotsState *state = data;

    g_array_unref(state->colors);
    g_array_unref(state->member);
    g_free(state);
}

/*
 * One row of the UpSet matrix: a dot per tag column, filled in the
 * tag's colour when the set has it and a faint dot when not, with a line
 * joining the set's dots -- so "fix" and "fix+verification" are told
 * apart at a glance.
 */
static void
dots_paint(LrgCustomWidget *widget, LrgPaintList *list, gfloat x, gfloat y,
           gfloat width, gfloat height, gpointer user_data)
{
    DotsState *state = user_data;
    LrgTheme *theme = lrg_widget_get_theme(LRG_WIDGET(widget));
    GrlColor faint = theme_color(lrg_theme_get_border_color(theme), 0x80,
                                 0.45f);
    GrlColor joint = theme_color(lrg_theme_get_text_secondary_color(theme),
                                 0x90, 0.55f);
    gfloat cy = y + height / 2.0f;
    gint first = -1;
    gint last = -1;
    guint i;

    (void)width;

    for (i = 0; i < state->member->len; i++) {
        if (!g_array_index(state->member, gboolean, i))
            continue;
        if (first < 0)
            first = (gint)i;
        last = (gint)i;
    }

    if (first >= 0 && last > first)
        lrg_paint_list_line(list,
                            x + DOT_PITCH * ((gfloat)first + 0.5f), cy,
                            x + DOT_PITCH * ((gfloat)last + 0.5f), cy,
                            2.0f, &joint);

    for (i = 0; i < state->member->len; i++) {
        gfloat cx = x + DOT_PITCH * ((gfloat)i + 0.5f);

        if (g_array_index(state->member, gboolean, i))
            lrg_paint_list_circle(list, cx, cy, 6.0f,
                                  &g_array_index(state->colors, GrlColor, i));
        else
            lrg_paint_list_circle(list, cx, cy, 3.5f, &faint);
    }
}

static const LrgCustomWidgetFuncs dots_funcs = {
    NULL, dots_paint, NULL, NULL, { NULL }
};

/* the columns' colours are the tags' own, from the library */
static LrgWidget *
dots_new(GPtrArray *columns, JsonObject *set)
{
    LrgCustomWidget *dots = lrg_custom_widget_new();
    DotsState *state = g_new0(DotsState, 1);
    gfloat width = DOT_PITCH * (gfloat)MAX(columns->len, 1u);
    guint i;

    state->colors = g_array_new(FALSE, TRUE, sizeof(GrlColor));
    state->member = g_array_new(FALSE, TRUE, sizeof(gboolean));

    for (i = 0; i < columns->len; i++) {
        const gchar *tag = g_ptr_array_index(columns, i);
        GrlColor color;
        gboolean has = clawt_lrg_spend_set_has(set, tag);

        hex_color(clawt_usage_tag_color(tag), &color);
        g_array_append_val(state->colors, color);
        g_array_append_val(state->member, has);
    }

    lrg_custom_widget_set_paint_box(dots, FALSE);
    lrg_custom_widget_set_funcs(dots, &dots_funcs, state, dots_state_free);
    lrg_widget_set_min_size(LRG_WIDGET(dots), width, 20.0f);
    lrg_widget_set_max_size(LRG_WIDGET(dots), width, 20.0f);
    lrg_widget_set_valign(LRG_WIDGET(dots), LRG_ALIGN_CENTER);

    return LRG_WIDGET(dots);
}

/* ── The trend ────────────────────────────────────────────────────── */

typedef struct {
    JsonNode          *chart;   /* ref'd: the trend object lives in it */
    JsonObject        *trend;
    ClawtLrgSpendAxis  axis;
    gint               hover;   /* the day under the pointer, -1 for none */
    gfloat             plot_x;  /* where the bars were last drawn */
    gfloat             plot_w;
    guint              n_days;
} TrendState;

static void
trend_state_free(gpointer data)
{
    TrendState *state = data;

    g_clear_pointer(&state->chart, json_node_unref);
    g_free(state);
}

/*
 * The readout for the day under the pointer: a lifted surface beside
 * the bar (left of it when the right would leave the plot) with the
 * date, the cost and turns, and each series that spent with its chip.
 */
static void
paint_readout(LrgPaintList *list, LrgTheme *theme, TrendState *state,
              gfloat slot, gfloat top, gfloat bottom)
{
    g_autoptr(GPtrArray) lines = clawt_lrg_spend_day_readout(
        state->trend, (guint)state->hover);
    GrlFont *font = lrg_theme_get_ui_font(theme);
    gfloat body = lrg_theme_get_metric(theme, LRG_THEME_METRIC_FONT_SIZE);
    gfloat small = lrg_theme_get_metric(theme,
                                        LRG_THEME_METRIC_FONT_SIZE_SMALL);
    GrlColor surface = theme_color(lrg_theme_get_surface_color(theme), 0x30,
                                   0.97f);
    GrlColor edge = theme_color(lrg_theme_get_border_color(theme), 0x80,
                                0.6f);
    GrlColor ink = theme_color(lrg_theme_get_text_color(theme), 0xee, 1.0f);
    GrlColor muted = theme_color(lrg_theme_get_text_secondary_color(theme),
                                 0xaa, 1.0f);
    GrlColor shadow = { 0, 0, 0, 0x60 };
    LrgCornerRadii round = { 10.0f, 10.0f, 10.0f, 10.0f };
    gfloat pad = 10.0f;
    gfloat line_h = small * 1.45f;
    gfloat chip = 0.0f;
    gfloat width = 0.0f;
    gfloat height;
    gfloat x;
    gfloat y = top + 4.0f;
    gfloat centre;
    guint i;

    if (lines->len == 0)
        return;

    /* ── measure: the widest line, and room for chips if any has one ── */
    for (i = 0; i < lines->len; i++) {
        ClawtLrgSpendLine *line = g_ptr_array_index(lines, i);
        gfloat w = 0.0f;

        lrg_paint_measure_text(font, line->text, i == 0 ? body : small, 1.0f,
                               &w, NULL);
        width = MAX(width, w);
        if (line->color != NULL)
            chip = 16.0f;
    }

    width += chip + pad * 2.0f;
    height = body * 1.5f + line_h * (gfloat)(lines->len - 1) + pad * 2.0f;
    height = MIN(height, bottom - top - 4.0f);

    /* ── place it beside the hovered bar, inside the plot ── */
    centre = state->plot_x + slot * ((gfloat)state->hover + 0.5f);
    x = centre + slot / 2.0f + 8.0f;
    if (x + width > state->plot_x + state->plot_w)
        x = centre - slot / 2.0f - 8.0f - width;
    x = MAX(x, state->plot_x);

    lrg_paint_list_shadow(list, x, y, width, height, 10.0f, 18.0f, 0.0f,
                          0.0f, 6.0f, &shadow);
    lrg_paint_list_rect_ex(list, x, y, width, height, &round, &surface, NULL,
                           1.0f, &edge);

    /* ── the lines: the date larger, then the figures ── */
    for (i = 0; i < lines->len; i++) {
        ClawtLrgSpendLine *line = g_ptr_array_index(lines, i);
        gfloat ly = (i == 0) ? y + pad
                             : y + pad + body * 1.5f + line_h * (gfloat)(i - 1);

        if (ly + small > y + height)
            break;

        if (line->color != NULL) {
            GrlColor color;

            hex_color(line->color, &color);
            lrg_paint_list_rect(list, x + pad, ly + (small - 9.0f) / 2.0f + 1.0f,
                                9.0f, 9.0f, 3.0f, &color);
        }

        lrg_paint_list_text(list, font, line->text, x + pad + chip, ly,
                            i == 0 ? body : small, 1.0f,
                            i == 0 ? &ink : &muted);
    }
}

/* one day's stacked bar, from the bottom up, rounded on top */
static void
paint_day(LrgPaintList *list, JsonArray *series, JsonObject *day,
          gfloat bx, gfloat bar_w, gfloat base, gfloat bh)
{
    JsonArray *parts = member_array(day, "parts");
    gfloat radius = MIN(bar_w / 2.0f, 6.0f);
    gfloat at = base;
    gint top_series = -1;
    guint n = (series != NULL) ? json_array_get_length(series) : 0;
    guint s;

    /* the last series with a part is the one the rounded top goes on */
    for (s = 0; s < n; s++)
        if (array_int(parts, s) > 0)
            top_series = (gint)s;

    for (s = 0; s < n; s++) {
        JsonObject *one = array_object(series, s);
        gint64 part = array_int(parts, s);
        gfloat sh = bh * (gfloat)part / 1000.0f;
        LrgCornerRadii radii = { 0.0f, 0.0f, 0.0f, 0.0f };
        GrlColor color;

        if (part <= 0)
            continue;

        hex_color(clawt_ipc_payload_string(one, "color"), &color);
        if (clawt_lrg_spend_dimmed(spend.model,
                                   clawt_ipc_payload_string(one, "key")))
            color.a = (guint8)(255.0f * DIM_ALPHA);

        if ((gint)s == top_series)
            radii.top_left = radii.top_right = radius;

        /* a hairline between stacked segments keeps them apart */
        lrg_paint_list_rect_ex(list, bx, at - sh, bar_w,
                               ((gint)s == top_series || sh < 3.0f)
                                   ? sh : sh - 1.0f,
                               &radii, &color, NULL, 0.0f, NULL);
        at -= sh;
    }
}

/*
 * The whole trend: cost ticks down the left with a gridline at each, a
 * stacked bar per day, an empty day a faint stub on the baseline, the
 * dates under it thinned to what fits, and the readout over the day
 * under the pointer.
 */
static void
trend_paint(LrgCustomWidget *widget, LrgPaintList *list, gfloat x, gfloat y,
            gfloat width, gfloat height, gpointer user_data)
{
    TrendState *state = user_data;
    LrgTheme *theme = lrg_widget_get_theme(LRG_WIDGET(widget));
    GrlFont *font = lrg_theme_get_ui_font(theme);
    gfloat small = lrg_theme_get_metric(theme,
                                        LRG_THEME_METRIC_FONT_SIZE_SMALL);
    GrlColor grid = theme_color(lrg_theme_get_border_color(theme), 0x80,
                                0.35f);
    GrlColor baseline = theme_color(lrg_theme_get_border_color(theme), 0x80,
                                    0.9f);
    GrlColor muted = theme_color(lrg_theme_get_text_secondary_color(theme),
                                 0xaa, 1.0f);
    GrlColor stub = theme_color(lrg_theme_get_border_color(theme), 0x80,
                                0.55f);
    GrlColor column = theme_color(lrg_theme_get_text_color(theme), 0xee,
                                  0.07f);
    JsonArray *series = member_array(state->trend, "series");
    JsonArray *days = member_array(state->trend, "days");
    gfloat gutter = 0.0f;
    gfloat plot_y;
    gfloat plot_h;
    gfloat base;
    gfloat slot;
    gfloat bar_w;
    gfloat label_w = 0.0f;
    guint fit;
    guint stride;
    guint i;

    state->n_days = (days != NULL) ? json_array_get_length(days) : 0;

    /* ── the frame: a gutter as wide as the widest cost ── */
    for (i = 0; i <= state->axis.n_ticks; i++) {
        g_autofree gchar *tick = clawt_lrg_spend_tick_label(&state->axis, i);
        gfloat w = 0.0f;

        lrg_paint_measure_text(font, tick, small, 1.0f, &w, NULL);
        gutter = MAX(gutter, w);
    }
    gutter += 12.0f;

    state->plot_x = x + gutter;
    state->plot_w = MAX(width - gutter - 4.0f, 1.0f);
    plot_y = y + 10.0f;
    plot_h = MAX(height - 10.0f - small * 1.6f - 8.0f, 1.0f);
    base = plot_y + plot_h;

    /* ── gridlines and their costs ── */
    for (i = 0; i <= state->axis.n_ticks; i++) {
        g_autofree gchar *tick = clawt_lrg_spend_tick_label(&state->axis, i);
        gfloat gy = base - plot_h *
            (gfloat)clawt_lrg_spend_tick_position(&state->axis, i) / 1000.0f;
        gfloat w = 0.0f;

        lrg_paint_measure_text(font, tick, small, 1.0f, &w, NULL);
        lrg_paint_list_text(list, font, tick, state->plot_x - 10.0f - w,
                            gy - small / 2.0f, small, 1.0f, &muted);

        if (i > 0)
            lrg_paint_list_line(list, state->plot_x, gy,
                                state->plot_x + state->plot_w, gy, 1.0f,
                                &grid);
    }
    lrg_paint_list_line(list, state->plot_x, base,
                        state->plot_x + state->plot_w, base, 1.0f, &baseline);

    if (state->n_days == 0)
        return;

    slot = state->plot_w / (gfloat)state->n_days;
    bar_w = (slot >= 4.0f) ? MIN(slot * 0.68f, 44.0f) : MAX(slot - 1.0f, 1.0f);

    /* ── the hovered day's column, under its bar ── */
    if (state->hover >= 0 && (guint)state->hover < state->n_days)
        lrg_paint_list_rect(list, state->plot_x + slot * (gfloat)state->hover,
                            plot_y, slot, plot_h, MIN(slot / 2.0f, 8.0f),
                            &column);

    /* ── the bars; a day nothing priced is a stub, an empty slot ── */
    for (i = 0; i < state->n_days; i++) {
        JsonObject *day = array_object(days, i);
        guint height_k = clawt_lrg_spend_day_height(
            &state->axis, (guint)clawt_ipc_payload_int(day, "bar", 0));
        gfloat bx = state->plot_x + slot * (gfloat)i + (slot - bar_w) / 2.0f;
        gfloat bh = plot_h * (gfloat)height_k / 1000.0f;

        if (bh < 1.0f)
            lrg_paint_list_rect(list, bx, base - 3.0f, bar_w, 3.0f,
                                MIN(bar_w / 2.0f, 1.5f), &stub);
        else
            paint_day(list, series, day, bx, bar_w, base, bh);
    }

    /* ── the dates, as many as fit, always the newest ── */
    lrg_paint_measure_text(font, "Sep 30", small, 1.0f, &label_w, NULL);
    fit = (guint)(state->plot_w / (label_w + 14.0f));
    stride = clawt_lrg_spend_label_stride(state->n_days, fit);

    for (i = 0; i < state->n_days; i++) {
        const gchar *label;
        gfloat w = 0.0f;
        gfloat lx;

        if (!clawt_lrg_spend_day_labelled(state->n_days, stride, i))
            continue;

        label = clawt_ipc_payload_string(array_object(days, i), "label");
        if (label == NULL)
            continue;

        lrg_paint_measure_text(font, label, small, 1.0f, &w, NULL);
        lx = state->plot_x + slot * ((gfloat)i + 0.5f) - w / 2.0f;
        lx = CLAMP(lx, state->plot_x,
                   MAX(state->plot_x, state->plot_x + state->plot_w - w));
        lrg_paint_list_text(list, font, label, lx, base + 6.0f, small, 1.0f,
                            &muted);
    }

    if (state->hover >= 0 && (guint)state->hover < state->n_days)
        paint_readout(list, theme, state, slot, plot_y, base);
}

/* The day under the pointer, from where the bars were last drawn. */
static gboolean
trend_event(LrgCustomWidget *widget, const LrgUIEvent *event,
            gpointer user_data)
{
    TrendState *state = user_data;
    gint hover = state->hover;
    gfloat px;

    (void)widget;

    switch (lrg_ui_event_get_event_type(event)) {
    case LRG_UI_EVENT_MOUSE_MOVE:
    case LRG_UI_EVENT_POINTER_ENTER:
        px = lrg_ui_event_get_x(event) - state->plot_x;
        if (state->n_days == 0 || px < 0.0f || px >= state->plot_w)
            hover = -1;
        else
            hover = (gint)(px / (state->plot_w / (gfloat)state->n_days));
        break;
    case LRG_UI_EVENT_POINTER_LEAVE:
        hover = -1;
        break;
    default:
        return FALSE;
    }

    if (hover != state->hover) {
        state->hover = hover;
        clawt_lrg_app_wake(spend.app);
    }

    /* never consumed: the page still scrolls under the chart */
    return FALSE;
}

static const LrgCustomWidgetFuncs trend_funcs = {
    NULL, trend_paint, NULL, trend_event, { NULL }
};

static LrgWidget *
trend_new(JsonNode *chart, JsonObject *trend)
{
    LrgCustomWidget *plot = lrg_custom_widget_new();
    TrendState *state = g_new0(TrendState, 1);

    state->chart = json_node_ref(chart);
    state->trend = trend;
    state->hover = -1;
    clawt_lrg_spend_axis(clawt_ipc_payload_int(trend, "max_micros", 0),
                         &state->axis);

    lrg_custom_widget_set_paint_box(plot, FALSE);
    lrg_custom_widget_set_preferred_width(plot, 0.0f);
    lrg_custom_widget_set_preferred_height(plot, TREND_HEIGHT);
    lrg_custom_widget_set_funcs(plot, &trend_funcs, state, trend_state_free);
    lrg_widget_set_min_size(LRG_WIDGET(plot), 0.0f, TREND_HEIGHT);

    return LRG_WIDGET(plot);
}

/* ── Clickable rows ───────────────────────────────────────────────── */

static gboolean
on_click_idle(gpointer user_data)
{
    ClawtLrgApp *app = user_data;
    g_autofree gchar *key = g_steal_pointer(&spend.pending_click);

    spend.click_idle = 0;

    if (spend.model == NULL)
        return G_SOURCE_REMOVE;

    /* the row that was clicked is gone by now: drawing replaced it */
    switch (clawt_lrg_spend_click(spend.model, key)) {
    case CLAWT_LRG_SPEND_CLICK_NONE:
        break;
    case CLAWT_LRG_SPEND_CLICK_REDRAW:
        draw(app);
        break;
    case CLAWT_LRG_SPEND_CLICK_READ:
        draw(app);
        schedule_read(app);
        break;
    }

    return G_SOURCE_REMOVE;
}

/*
 * The press is taken so the release comes back here (lrg-sidebar.c's
 * rule); a release inside is the click.  What the click does rebuilds
 * the row, so it waits for an idle rather than destroying the catcher
 * inside its own handler.
 */
static gboolean
on_row_event(LrgCustomWidget *widget, LrgUIEvent *event, gpointer user_data)
{
    const gchar *key = user_data;

    if (lrg_ui_event_get_button(event) != GRL_MOUSE_BUTTON_LEFT)
        return FALSE;

    if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN)
        return TRUE;

    if (lrg_ui_event_get_event_type(event) != LRG_UI_EVENT_MOUSE_BUTTON_UP ||
        !lrg_widget_contains_point(LRG_WIDGET(widget),
                                   lrg_ui_event_get_x(event),
                                   lrg_ui_event_get_y(event)))
        return FALSE;

    g_free(spend.pending_click);
    spend.pending_click = g_strdup(key);
    if (spend.click_idle == 0)
        spend.click_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
                                           on_click_idle, spend.app, NULL);
    clawt_lrg_app_wake(spend.app);
    return TRUE;
}

/* @content under a hover surface and a click catcher, for @key */
static LrgWidget *
clickable(LrgWidget *content, const gchar *key, gboolean selected)
{
    LrgPanel *surface = lrg_panel_new();
    LrgCustomWidget *catcher = lrg_custom_widget_new();

    lrg_panel_set_fill_children(surface, TRUE);
    lrg_panel_set_elevation(surface, 0);
    lrg_panel_set_border_color(surface, NULL);
    lrg_container_set_padding(LRG_CONTAINER(surface), 0.0f);
    lrg_widget_add_class(LRG_WIDGET(surface),
                         selected ? "clawt-row-selected" : "clawt-row");
    clawt_lrg_take(LRG_WIDGET(surface), content);

    lrg_custom_widget_set_paint_box(catcher, FALSE);
    g_signal_connect_data(catcher, "event", G_CALLBACK(on_row_event),
                          g_strdup(key),
                          (GClosureNotify)(void (*)(void))g_free, 0);
    clawt_lrg_take(LRG_WIDGET(surface), LRG_WIDGET(catcher));

    return LRG_WIDGET(surface);
}

/* ── Rows ─────────────────────────────────────────────────────────── */

static LrgWidget *
right_label(const gchar *text, const gchar *style_class, gfloat width)
{
    LrgWidget *label = clawt_lrg_label(text, style_class);

    lrg_label_set_alignment(LRG_LABEL(label), LRG_TEXT_ALIGN_RIGHT);
    lrg_widget_set_min_size(label, width, 0.0f);
    lrg_widget_set_valign(label, LRG_ALIGN_CENTER);
    return label;
}

/*
 * A breakdown row: its key (a chip, or the set's dots), the name and
 * its subtitle, the bar, the cost and the share.  The name gives way
 * first in a narrow window, then the bar; the figures never do.
 */
static LrgWidget *
breakdown_row(JsonObject *row, LrgWidget *lead, LrgWidget *bar)
{
    LrgWidget *line = clawt_lrg_hbox(12.0f);
    LrgWidget *names = clawt_lrg_vbox(1.0f);
    const gchar *subtitle = clawt_ipc_payload_string(row, "subtitle");
    LrgInsets pad = { 10.0f, 6.0f, 10.0f, 6.0f };

    lrg_widget_set_margin(line, &pad);
    clawt_lrg_take(line, lead);

    clawt_lrg_take(names, clawt_lrg_one_line(
        clawt_ipc_payload_string(row, "label"), NULL));
    if (subtitle != NULL && *subtitle != '\0')
        clawt_lrg_take(names, clawt_lrg_one_line(subtitle, "caption"));
    lrg_widget_set_min_size(names, LABEL_WIDTH, 0.0f);
    lrg_widget_set_fill_weight(names, 1.0f);
    lrg_widget_set_valign(names, LRG_ALIGN_CENTER);
    clawt_lrg_take(line, names);

    clawt_lrg_take(line, bar);
    clawt_lrg_take(line, right_label(clawt_ipc_payload_string(row, "cost"),
                                     "heading", COST_WIDTH));
    clawt_lrg_take(line, right_label(clawt_ipc_payload_string(row, "share"),
                                     "muted", SHARE_WIDTH));
    return line;
}

/* a row, clickable when the view gives rows a click */
static LrgWidget *
maybe_clickable(LrgWidget *line, const gchar *key, gboolean selected)
{
    if (!clawt_lrg_spend_row_clickable(spend.model) || key == NULL ||
        g_strcmp0(key, CLAWT_USAGE_CHART_OTHER) == 0)
        return line;

    return clickable(line, key, selected);
}

/* chips and names in a wrapping row: the legend */
static LrgWidget *
legend(JsonArray *items)
{
    LrgWidget *wrap = LRG_WIDGET(lrg_wrap_box_new());
    guint i;

    lrg_container_set_spacing(LRG_CONTAINER(wrap), 14.0f);
    lrg_wrap_box_set_line_spacing(LRG_WRAP_BOX(wrap), 6.0f);
    lrg_widget_set_halign(wrap, LRG_ALIGN_FILL);

    for (i = 0; items != NULL && i < json_array_get_length(items); i++) {
        JsonObject *item = array_object(items, i);
        LrgWidget *entry = clawt_lrg_hbox(6.0f);

        clawt_lrg_take(entry, chip_new(clawt_ipc_payload_string(item,
                                                                "color")));
        clawt_lrg_take(entry, clawt_lrg_label(
            clawt_ipc_payload_string(item, "label"), "caption"));
        clawt_lrg_take(wrap, entry);
    }

    return wrap;
}

/* ── Sections of the page ─────────────────────────────────────────── */

static LrgWidget *
cards_strip(JsonObject *chart)
{
    LrgWidget *wrap = LRG_WIDGET(lrg_wrap_box_new());
    JsonArray *cards = member_array(chart, "cards");
    guint i;

    lrg_container_set_spacing(LRG_CONTAINER(wrap), 12.0f);
    lrg_wrap_box_set_line_spacing(LRG_WRAP_BOX(wrap), 12.0f);
    lrg_widget_set_halign(wrap, LRG_ALIGN_FILL);

    for (i = 0; cards != NULL && i < json_array_get_length(cards); i++) {
        JsonObject *card = array_object(cards, i);
        LrgWidget *box = clawt_lrg_vbox(2.0f);
        const gchar *detail = clawt_ipc_payload_string(card, "detail");
        LrgWidget *framed;

        clawt_lrg_take(box, clawt_lrg_label(
            clawt_ipc_payload_string(card, "label"), "caption"));
        clawt_lrg_take(box, clawt_lrg_label(
            clawt_ipc_payload_string(card, "value"), "title"));
        if (detail != NULL)
            clawt_lrg_take(box, clawt_lrg_one_line(detail, "muted"));

        framed = clawt_lrg_card(box);
        lrg_widget_set_min_size(framed, CARD_WIDTH, 0.0f);
        clawt_lrg_appear(spend.app, framed, i);
        clawt_lrg_take(wrap, framed);
    }

    return wrap;
}

static LrgWidget *
trend_card(JsonObject *chart)
{
    JsonObject *trend = NULL;
    JsonArray *series;
    LrgWidget *box = clawt_lrg_vbox(10.0f);
    LrgWidget *head = clawt_lrg_hbox(10.0f);

    if (json_object_has_member(chart, "trend") &&
        JSON_NODE_HOLDS_OBJECT(json_object_get_member(chart, "trend")))
        trend = json_object_get_object_member(chart, "trend");

    clawt_lrg_take(head, clawt_lrg_label("Trend", "heading"));
    clawt_lrg_take(head, clawt_lrg_one_line(
        clawt_lrg_spend_trend_caption(trend), "muted"));
    clawt_lrg_take(box, head);

    if (trend == NULL) {
        clawt_lrg_take(box, clawt_lrg_paragraph(
            "The daily figures did not arrive; the breakdown below covers "
            "the whole period.", "muted"));
        return clawt_lrg_card(box);
    }

    clawt_lrg_take(box, trend_new(spend.model->chart, trend));

    /* one series is the total, and needs no key */
    series = member_array(trend, "series");
    if (series != NULL && json_array_get_length(series) > 1)
        clawt_lrg_take(box, legend(series));

    return clawt_lrg_card(box);
}

/* the sentence under the breakdown's heading: what a click will do */
static const gchar *
click_hint(void)
{
    const gchar *nick = clawt_usage_chart_view_nth(spend.model->view);

    if (g_strcmp0(nick, "tags") == 0)
        return "A turn counts under each of its tags. Click a tag to "
               "light it in the trend.";
    if (g_strcmp0(nick, "agents") == 0)
        return "Click an agent to see what kinds of work it spent on.";
    if (g_strcmp0(nick, "agent-tags") == 0)
        return clawt_lrg_spend_agent_filter(spend.model) != NULL
            ? "Click the agent again to see the whole fleet."
            : "Click an agent to narrow the page to it.";
    return NULL;
}

/* Tags, Agents, Models, Origins: one bar per row */
static void
add_plain_rows(LrgWidget *box, JsonObject *chart)
{
    JsonArray *rows = member_array(chart, "rows");
    guint i;

    for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
        JsonObject *row = array_object(rows, i);
        const gchar *key = clawt_ipc_payload_string(row, "key");
        const gchar *color = clawt_ipc_payload_string(row, "color");
        LrgWidget *bar = bar_new((guint)clawt_ipc_payload_int(row, "bar", 0));
        LrgWidget *line;

        bar_add(bar, 1000, color, clawt_lrg_spend_dimmed(spend.model, key));
        line = breakdown_row(row, chip_new(color), bar);
        line = maybe_clickable(line, key,
                               g_strcmp0(spend.model->highlight, key) == 0);
        clawt_lrg_appear(spend.app, line, i);
        clawt_lrg_take(box, line);
    }
}

/* Tags: the exact sets each turn had, with the matrix of dots */
static void
add_set_rows(LrgWidget *box, JsonObject *chart)
{
    JsonArray *sets = member_array(chart, "sets");
    g_autoptr(GPtrArray) columns = clawt_lrg_spend_set_columns(chart);
    guint i;

    if (sets == NULL || json_array_get_length(sets) == 0)
        return;

    clawt_lrg_take(box, clawt_lrg_section("Tag sets"));
    clawt_lrg_take(box, clawt_lrg_paragraph(
        "Each turn once, under the exact set of tags it had. The sets add "
        "up to the total.", "muted"));

    for (i = 0; i < json_array_get_length(sets); i++) {
        JsonObject *set = array_object(sets, i);
        JsonArray *colors = member_array(set, "colors");
        LrgWidget *bar = bar_new((guint)clawt_ipc_payload_int(set, "bar", 0));
        LrgWidget *line;

        /*
         * One tag (or untagged): its own colour.  Several: Other's grey,
         * because splitting the bar between them would claim a share the
         * ledger never measured -- the dots say which tags they are.
         */
        bar_add(bar, 1000,
                (colors != NULL && json_array_get_length(colors) == 1)
                    ? array_string(colors, 0)
                    : clawt_usage_tag_color(CLAWT_USAGE_CHART_OTHER),
                FALSE);

        line = breakdown_row(set, dots_new(columns, set), bar);
        clawt_lrg_appear(spend.app, line, i);
        clawt_lrg_take(box, line);
    }
}

/* Agents x tags: each agent one bar, segmented by its tags */
static void
add_agent_rows(LrgWidget *box, JsonObject *chart)
{
    JsonArray *agents = member_array(chart, "agents");
    const gchar *narrowed = clawt_lrg_spend_agent_filter(spend.model);
    guint i;

    for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
        JsonObject *agent = array_object(agents, i);
        const gchar *key = clawt_ipc_payload_string(agent, "key");
        JsonArray *segments = member_array(agent, "segments");
        LrgWidget *bar = bar_new((guint)clawt_ipc_payload_int(agent, "bar", 0));
        LrgWidget *line;
        guint s;

        for (s = 0; segments != NULL && s < json_array_get_length(segments);
             s++) {
            JsonObject *segment = array_object(segments, s);

            bar_add(bar, (guint)clawt_ipc_payload_int(segment, "width", 0),
                    clawt_ipc_payload_string(segment, "color"), FALSE);
        }

        line = breakdown_row(agent,
                             chip_new(clawt_ipc_payload_string(agent, "color")),
                             bar);
        line = maybe_clickable(line, key, g_strcmp0(narrowed, key) == 0);
        clawt_lrg_appear(spend.app, line, i);
        clawt_lrg_take(box, line);
    }

    if (agents != NULL && json_array_get_length(agents) > 0)
        clawt_lrg_take(box, legend(member_array(chart, "legend")));
}

static LrgWidget *
breakdown_card(JsonObject *chart)
{
    LrgWidget *box = clawt_lrg_vbox(4.0f);
    g_autofree gchar *title = clawt_lrg_spend_breakdown_title(spend.model);
    const gchar *by = clawt_ipc_payload_string(chart, "by");
    const gchar *hint = click_hint();

    clawt_lrg_take(box, clawt_lrg_label(title, "heading"));
    if (hint != NULL)
        clawt_lrg_take(box, clawt_lrg_paragraph(hint, "muted"));

    if (g_strcmp0(by, "agent,tag") == 0) {
        add_agent_rows(box, chart);
    } else {
        add_plain_rows(box, chart);
        if (g_strcmp0(by, "tag") == 0)
            add_set_rows(box, chart);
    }

    return clawt_lrg_card(box);
}

/* ── Drawing ──────────────────────────────────────────────────────── */

/* the segmented buttons say which period and view are chosen */
static void
mark_buttons(GPtrArray *buttons, guint chosen)
{
    guint i;

    for (i = 0; buttons != NULL && i < buttons->len; i++) {
        LrgWidget *button = g_ptr_array_index(buttons, i);

        if (i == chosen)
            lrg_widget_add_class(button, "clawt-tab-active");
        else
            lrg_widget_remove_class(button, "clawt-tab-active");
    }
}

static void
on_agent_changed(LrgComboBox *combo, gpointer user_data)
{
    if (clawt_lrg_spend_set_agent(spend.model,
                                  clawt_lrg_combo_id(LRG_WIDGET(combo))))
        schedule_read(user_data);
}

/*
 * The agent filter: rebuilt only when the fleet or the chosen agent
 * changed (a combo rebuilt under an open popup closes it), and shown
 * only on the views that take one.
 */
static void
sync_agent_filter(ClawtLrgApp *app)
{
    g_auto(GStrv) ids = NULL;
    g_auto(GStrv) labels = NULL;
    g_autofree gchar *joined = NULL;
    g_autofree gchar *signature = NULL;

    if (spend.agent_slot == NULL)
        return;

    lrg_widget_set_visible(spend.agent_row,
                           clawt_lrg_spend_narrows(spend.model));

    clawt_lrg_spend_agent_choices(app->agents, &ids, &labels);
    joined = g_strjoinv("\n", ids);
    signature = g_strconcat(joined, "\t",
                            spend.model->agent != NULL ? spend.model->agent
                                                       : "", NULL);

    if (spend.agent_combo != NULL &&
        g_strcmp0(signature, spend.agent_signature) == 0)
        return;

    g_free(spend.agent_signature);
    spend.agent_signature = g_steal_pointer(&signature);

    clawt_lrg_clear(spend.agent_slot);
    spend.agent_combo = clawt_lrg_combo((const gchar *const *)ids,
                                        (const gchar *const *)labels,
                                        spend.model->agent != NULL
                                            ? spend.model->agent : "");
    g_signal_connect(spend.agent_combo, "changed",
                     G_CALLBACK(on_agent_changed), app);
    clawt_lrg_take(spend.agent_slot, spend.agent_combo);
}

static void
draw(ClawtLrgApp *app)
{
    JsonObject *chart;
    const gchar *note;

    if (spend.content == NULL)
        return;

    mark_buttons(spend.periods, spend.model->period);
    mark_buttons(spend.views, spend.model->view);
    sync_agent_filter(app);
    clawt_lrg_clear(spend.content);

    /* ── a failed read: the daemon's own sentence ── */
    if (spend.failure != NULL) {
        clawt_lrg_take(spend.content,
                       clawt_lrg_empty_state("The ledger did not answer",
                                             spend.failure));
        clawt_lrg_app_wake(app);
        return;
    }

    chart = clawt_lrg_spend_chart(spend.model);
    if (chart == NULL) {
        clawt_lrg_take(spend.content,
                       clawt_lrg_label("Reading the ledger\xe2\x80\xa6",
                                       "muted"));
        clawt_lrg_app_wake(app);
        return;
    }

    /* ── nothing spent: say so, not a page of empty axes ── */
    if (clawt_lrg_spend_is_empty(spend.model)) {
        clawt_lrg_take(spend.content, clawt_lrg_empty_state(
            "Nothing spent",
            "No turn ran in this period. Pick a longer one, or look again "
            "once the agents have worked."));
        clawt_lrg_app_wake(app);
        return;
    }

    clawt_lrg_take(spend.content, cards_strip(chart));

    note = clawt_ipc_payload_string(chart, "note");
    if (note != NULL && *note != '\0')
        clawt_lrg_take(spend.content, clawt_lrg_paragraph(note, "muted"));

    clawt_lrg_take(spend.content, trend_card(chart));
    clawt_lrg_take(spend.content, breakdown_card(chart));
    clawt_lrg_app_wake(app);
}

/* ── Reading ──────────────────────────────────────────────────────── */

static void
keep_reply(JsonNode **slot, JsonNode *reply)
{
    g_clear_pointer(slot, json_node_unref);
    if (reply != NULL)
        *slot = json_node_ref(reply);
}

/* Both halves are in: hand them to the model and draw. */
static void
finish_read(ClawtLrgApp *app)
{
    g_autoptr(JsonObject) colors = NULL;

    if (!spend.breakdown_done || !spend.trend_done)
        return;

    spend.fetching = FALSE;

    /* the agents' face colours, as the sidebar paints them now */
    if (spend.failure == NULL) {
        colors = clawt_lrg_spend_agent_colors_new(app->agents);
        clawt_lrg_spend_take(spend.model, spend.breakdown, spend.trend,
                             colors);
    }

    g_clear_pointer(&spend.breakdown, json_node_unref);
    g_clear_pointer(&spend.trend, json_node_unref);
    draw(app);

    /* an event that arrived while this was in flight asked for more */
    if (spend.again) {
        spend.again = FALSE;
        schedule_read(app);
    }
}

static void
on_breakdown(ClawtLrgApp *app, JsonNode *reply, const GError *error,
             gpointer user_data)
{
    if (GPOINTER_TO_UINT(user_data) != spend.seq)
        return;

    spend.breakdown_done = TRUE;

    if (clawt_ipc_reply_object(reply) == NULL) {
        g_free(spend.failure);
        spend.failure = g_strdup(error != NULL
                                     ? error->message
                                     : "usage.ledger sent no reply.");
    } else {
        keep_reply(&spend.breakdown, reply);
    }

    finish_read(app);
}

static void request_trend(ClawtLrgApp *app);

static void
on_trend(ClawtLrgApp *app, JsonNode *reply, const GError *error,
         gpointer user_data)
{
    if (GPOINTER_TO_UINT(user_data) != spend.seq)
        return;

    /* an older daemon has no day,tag: ask for the plain day trend */
    if (clawt_ipc_reply_object(reply) == NULL &&
        clawt_lrg_spend_trend_refused(spend.model, error)) {
        request_trend(app);
        return;
    }

    /* any other failure draws the page without its trend */
    spend.trend_done = TRUE;
    keep_reply(&spend.trend,
               clawt_ipc_reply_object(reply) != NULL ? reply : NULL);
    finish_read(app);
}

static void
request_trend(ClawtLrgApp *app)
{
    clawt_lrg_request(app, "usage.ledger",
                      clawt_lrg_spend_trend_payload(
                          spend.model, g_get_real_time() / G_USEC_PER_SEC),
                      CLAWT_LRG_QUIET, on_trend,
                      GUINT_TO_POINTER(spend.seq), NULL);
}

static gboolean
read_idle(gpointer user_data)
{
    ClawtLrgApp *app = user_data;

    spend.idle_id = 0;

    if (spend.content == NULL || !page_showing(app))
        return G_SOURCE_REMOVE;

    /* quiet: a refusal is the page's to show, not a toast per event */
    spend.seq++;
    spend.fetching = TRUE;
    spend.breakdown_done = FALSE;
    spend.trend_done = FALSE;
    g_clear_pointer(&spend.failure, g_free);
    clawt_lrg_request(app, "usage.ledger",
                      clawt_lrg_spend_breakdown_payload(
                          spend.model, g_get_real_time() / G_USEC_PER_SEC),
                      CLAWT_LRG_QUIET, on_breakdown,
                      GUINT_TO_POINTER(spend.seq), NULL);
    request_trend(app);
    return G_SOURCE_REMOVE;
}

/* One pair of reads on the next idle, however many asked. */
static void
schedule_read(ClawtLrgApp *app)
{
    if (app == NULL || spend.content == NULL)
        return;

    if (spend.fetching) {
        spend.again = TRUE;
        return;
    }

    if (spend.idle_id != 0)
        return;

    spend.idle_id = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, read_idle, app,
                                    NULL);
}

/* ── Controls ─────────────────────────────────────────────────────── */

static void
on_period_clicked(LrgButton *button, gpointer user_data)
{
    guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button),
                                                     "clawt-index"));

    if (clawt_lrg_spend_set_period(spend.model, index)) {
        mark_buttons(spend.periods, spend.model->period);
        schedule_read(user_data);
    }
}

static void
on_view_clicked(LrgButton *button, gpointer user_data)
{
    guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button),
                                                     "clawt-index"));

    if (clawt_lrg_spend_set_view(spend.model, index)) {
        mark_buttons(spend.views, spend.model->view);
        sync_agent_filter(user_data);
        schedule_read(user_data);
    }
}

static void
on_refresh_clicked(LrgButton *button, gpointer user_data)
{
    (void)button;
    schedule_read(user_data);
}

static void
on_ledger_clicked(LrgButton *button, gpointer user_data)
{
    (void)button;
    clawt_lrg_open_settings(user_data, "spending");
}

/*
 * A row of buttons drawn as tabs, one per choice the library lists,
 * wrapping when the window is narrow.
 */
static LrgWidget *
segmented(ClawtLrgApp *app, GPtrArray *keep, guint count,
          const gchar *(*label_of)(guint), GCallback on_clicked)
{
    LrgWidget *wrap = LRG_WIDGET(lrg_wrap_box_new());
    guint i;

    lrg_container_set_spacing(LRG_CONTAINER(wrap), 4.0f);
    lrg_wrap_box_set_line_spacing(LRG_WRAP_BOX(wrap), 4.0f);
    lrg_widget_set_fill_weight(wrap, 1.0f);

    for (i = 0; i < count; i++) {
        LrgWidget *button = clawt_lrg_button(label_of(i), "flat", on_clicked,
                                             app);

        lrg_widget_add_class(button, "clawt-tab");
        g_object_set_data(G_OBJECT(button), "clawt-index",
                          GUINT_TO_POINTER(i));
        g_ptr_array_add(keep, button);
        clawt_lrg_take(wrap, button);
    }

    return wrap;
}

static LrgWidget *
control_row(const gchar *name, LrgWidget *control)
{
    LrgWidget *row = clawt_lrg_hbox(12.0f);
    LrgWidget *label = clawt_lrg_label(name, "caption");

    lrg_widget_set_min_size(label, 56.0f, 0.0f);
    lrg_widget_set_valign(label, LRG_ALIGN_CENTER);
    clawt_lrg_take(row, label);
    clawt_lrg_take(row, control);
    return row;
}

/* ── The page ─────────────────────────────────────────────────────── */

static LrgWidget *
build(ClawtLrgApp *app)
{
    LrgWidget *controls = clawt_lrg_vbox(8.0f);
    LrgWidget *body;

    spend.app = app;
    if (spend.model == NULL)
        spend.model = clawt_lrg_spend_new();
    if (spend.periods == NULL)
        spend.periods = g_ptr_array_new();
    if (spend.views == NULL)
        spend.views = g_ptr_array_new();
    g_ptr_array_set_size(spend.periods, 0);
    g_ptr_array_set_size(spend.views, 0);

    spend.page = clawt_lrg_page_new("Spend",
                                    "What the fleet spent, by kind of work, "
                                    "agent, model and origin");
    body = clawt_lrg_page_body(spend.page);

    /* ── Period and View, walked from the library ── */
    clawt_lrg_take(controls, control_row(
        "Period", segmented(app, spend.periods,
                            clawt_usage_chart_period_count(),
                            clawt_usage_chart_period_label,
                            G_CALLBACK(on_period_clicked))));
    clawt_lrg_take(controls, control_row(
        "View", segmented(app, spend.views, clawt_usage_chart_view_count(),
                          clawt_usage_chart_view_label,
                          G_CALLBACK(on_view_clicked))));

    /* ── the agent filter, on the views that take one ── */
    spend.agent_slot = clawt_lrg_hbox(0.0f);
    spend.agent_combo = NULL;
    g_clear_pointer(&spend.agent_signature, g_free);
    spend.agent_row = control_row("Agent", spend.agent_slot);
    clawt_lrg_add(controls, spend.agent_row);
    g_object_unref(spend.agent_row);

    clawt_lrg_take(body, clawt_lrg_card(controls));

    spend.content = clawt_lrg_vbox(16.0f);
    clawt_lrg_add(body, spend.content);
    g_object_unref(spend.content);

    clawt_lrg_take(clawt_lrg_page_toolbar(spend.page),
                   clawt_lrg_button("Ledger\xe2\x80\xa6", "flat",
                                    G_CALLBACK(on_ledger_clicked), app));
    clawt_lrg_take(clawt_lrg_page_toolbar(spend.page),
                   clawt_lrg_button("Refresh", "flat",
                                    G_CALLBACK(on_refresh_clicked), app));

    draw(app);
    return spend.page;
}

static void
refresh(ClawtLrgApp *app)
{
    /* shown anew: the daemon may have been upgraded since it refused */
    if (spend.model != NULL)
        clawt_lrg_spend_forget_refusal(spend.model);

    schedule_read(app);
}

static void
event(ClawtLrgApp *app, ClawtEvent *event)
{
    const gchar *kind = clawt_event_get_kind(event);

    if (spend.content == NULL || !page_showing(app) || kind == NULL)
        return;

    /* a priced turn, a usage change, a cap: the figures moved */
    if (g_strcmp0(kind, "turn.cost") == 0 ||
        g_str_has_prefix(kind, "usage.") ||
        g_str_has_prefix(kind, "spending."))
        schedule_read(app);
}

guint
clawt_lrg_spend_debug_show(ClawtLrgApp *app, const gchar *view,
                           JsonNode *breakdown, JsonNode *trend)
{
    g_autoptr(JsonObject) colors = NULL;

    if (spend.content == NULL || spend.model == NULL)
        return 0;

    /* what finish_read() does with two replies, without the daemon */
    clawt_lrg_spend_set_view(spend.model, clawt_usage_chart_view_index(view));
    g_clear_pointer(&spend.failure, g_free);
    colors = clawt_lrg_spend_agent_colors_new(app->agents);
    clawt_lrg_spend_take(spend.model, breakdown, trend, colors);
    draw(app);

    return g_list_length(lrg_container_get_children(
        LRG_CONTAINER(spend.content)));
}

static const ClawtLrgPage page_impl = {
    CLAWT_PAGE_SPEND, build, refresh, event
};

const ClawtLrgPage *
clawt_lrg_spend_page(void)
{
    return &page_impl;
}
