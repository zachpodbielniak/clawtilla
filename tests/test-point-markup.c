/*
 * test-point-markup.c - Point and Chat: the marks drawn on the picture
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * ClawtPointMarkup (src/point/clawt-point-markup.c): building, moving
 * and taking marks away; the renderer both bubbles preview with and the
 * sent picture is made with, asserted on the pixels it writes; picking
 * a mark up; the line the agent reads and the line the person reads;
 * and the JSON form, including everything it refuses.
 */

#include <clawtilla.h>

#include <math.h>
#include <string.h>

#include "clawt-test-util.h"

#define W (120)
#define H (90)

/* A flat mid-grey picture: a mark changes it, and nothing else does. */
static GBytes *
grey_picture(void)
{
	guint8 *px = g_malloc((gsize)W * H * 4);
	gsize i;

	for (i = 0; i < (gsize)W * H; i++) {
		px[i * 4 + 0] = 128;
		px[i * 4 + 1] = 128;
		px[i * 4 + 2] = 128;
		px[i * 4 + 3] = 255;
	}
	return g_bytes_new_take(px, (gsize)W * H * 4);
}

static const guint8 *
pixel(GBytes *rgba, gint x, gint y)
{
	return (const guint8 *)g_bytes_get_data(rgba, NULL) +
	       ((gsize)y * W + (gsize)x) * 4;
}

static gboolean
is_grey(GBytes *rgba, gint x, gint y)
{
	const guint8 *p = pixel(rgba, x, y);

	return p[0] == 128 && p[1] == 128 && p[2] == 128 && p[3] == 255;
}

/* A pixel as close to the colour as an antialiased edge allows. */
static gboolean
is_color(GBytes *rgba, gint x, gint y, guint32 color)
{
	const guint8 *p = pixel(rgba, x, y);

	return abs((gint)p[0] - (gint)((color >> 24) & 0xff)) <= 2 &&
	       abs((gint)p[1] - (gint)((color >> 16) & 0xff)) <= 2 &&
	       abs((gint)p[2] - (gint)((color >> 8) & 0xff)) <= 2;
}

/* ── Building ───────────────────────────────────────────────────── */

static void
test_add_extend_move_remove(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	guint32 red = clawt_point_markup_color_nth(0, NULL);
	gdouble x;
	gdouble y;
	gint pen;
	gint arrow;

	g_assert_cmpuint(clawt_point_markup_get_count(m), ==, 0);
	g_assert_cmpint(clawt_point_markup_add(m, CLAWT_POINT_MARK_POINTER, red,
	                                       10, 20), ==, 0);

	/* A ring keeps its one point whatever the drag does */
	clawt_point_markup_extend(m, 0, 50, 50);
	g_assert_cmpuint(clawt_point_markup_get_n_points(m, 0), ==, 1);

	/* A pen line grows, but not by a point it is already on */
	pen = clawt_point_markup_add(m, CLAWT_POINT_MARK_PEN, red, 0, 0);
	clawt_point_markup_extend(m, (guint)pen, 0.2, 0.2);
	clawt_point_markup_extend(m, (guint)pen, 5, 5);
	clawt_point_markup_extend(m, (guint)pen, 9, 5);
	g_assert_cmpuint(clawt_point_markup_get_n_points(m, (guint)pen), ==, 3);

	/* An arrow has two points; dragging moves the second */
	arrow = clawt_point_markup_add(m, CLAWT_POINT_MARK_ARROW, red, 1, 1);
	clawt_point_markup_extend(m, (guint)arrow, 30, 30);
	clawt_point_markup_extend(m, (guint)arrow, 40, 35);
	g_assert_cmpuint(clawt_point_markup_get_n_points(m, (guint)arrow), ==, 2);
	clawt_point_markup_get_point(m, (guint)arrow, 1, &x, &y);
	g_assert_cmpfloat(x, ==, 40.0);
	g_assert_cmpfloat(y, ==, 35.0);

	/* Moving moves every point */
	clawt_point_markup_move(m, (guint)arrow, -1, 2);
	clawt_point_markup_get_point(m, (guint)arrow, 0, &x, &y);
	g_assert_cmpfloat(x, ==, 0.0);
	g_assert_cmpfloat(y, ==, 3.0);

	g_assert_cmpint(clawt_point_markup_find(m, CLAWT_POINT_MARK_ARROW), ==,
	                arrow);
	clawt_point_markup_remove(m, (guint)pen);
	g_assert_cmpuint(clawt_point_markup_get_count(m), ==, 2);
	g_assert_cmpint(clawt_point_markup_get_kind(m, 1), ==,
	                CLAWT_POINT_MARK_ARROW);
	g_assert_true(clawt_point_markup_undo(m));
	g_assert_cmpint(clawt_point_markup_find(m, CLAWT_POINT_MARK_ARROW), ==,
	                -1);
	clawt_point_markup_clear(m);
	g_assert_cmpuint(clawt_point_markup_get_count(m), ==, 0);
	g_assert_false(clawt_point_markup_undo(m));
}

/* The limits hold: a runaway client cannot make every render walk
   thousands of strokes, and a coordinate that is not a number is not
   a coordinate. */
static void
test_limits(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	guint32 red = clawt_point_markup_color_nth(0, NULL);
	guint i;
	gint pen;

	for (i = 0; i < CLAWT_POINT_MARKUP_MAX_MARKS; i++)
		g_assert_cmpint(clawt_point_markup_add(m, CLAWT_POINT_MARK_BOX, red,
		                                       i, i), ==, (gint)i);
	g_assert_cmpint(clawt_point_markup_add(m, CLAWT_POINT_MARK_BOX, red, 0, 0),
	                ==, -1);

	clawt_point_markup_clear(m);
	g_assert_cmpint(clawt_point_markup_add(m, CLAWT_POINT_MARK_PEN, red, NAN,
	                                       0), ==, -1);
	g_assert_cmpint(clawt_point_markup_add(m, CLAWT_POINT_MARK_PEN, red,
	                                       INFINITY, 0), ==, -1);
	pen = clawt_point_markup_add(m, CLAWT_POINT_MARK_PEN, red, 0, 0);
	for (i = 1; i < CLAWT_POINT_MARKUP_MAX_POINTS + 50; i++)
		clawt_point_markup_extend(m, (guint)pen, i, 0);
	g_assert_cmpuint(clawt_point_markup_get_n_points(m, (guint)pen), ==,
	                 CLAWT_POINT_MARKUP_MAX_POINTS);
	clawt_point_markup_extend(m, (guint)pen, NAN, NAN);
	g_assert_cmpuint(clawt_point_markup_get_n_points(m, (guint)pen), ==,
	                 CLAWT_POINT_MARKUP_MAX_POINTS);
}

/* A copy is deep: a worker rendering one cannot see the editor's next
   stroke, and the editor's undo does not reach the worker's. */
static void
test_copy_is_deep(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	g_autoptr(ClawtPointMarkup) c = NULL;

	clawt_point_markup_add(m, CLAWT_POINT_MARK_PEN,
	                       clawt_point_markup_color_nth(1, NULL), 1, 1);
	c = clawt_point_markup_copy(m);
	clawt_point_markup_extend(m, 0, 9, 9);
	clawt_point_markup_add(m, CLAWT_POINT_MARK_BOX,
	                       clawt_point_markup_color_nth(2, NULL), 0, 0);
	g_assert_cmpuint(clawt_point_markup_get_count(c), ==, 1);
	g_assert_cmpuint(clawt_point_markup_get_n_points(c, 0), ==, 1);
}

/* ── The renderer ───────────────────────────────────────────────── */

static void
test_render_without_marks_is_the_picture(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	g_autoptr(GBytes) in = grey_picture();
	g_autoptr(GBytes) out = clawt_point_markup_render(m, in, W, H);

	g_assert_true(g_bytes_equal(in, out));
}

/*
 * The ring: its colour on its circle, a dark edge just outside it, the
 * middle left alone so what it circles still shows, ticks outside, and
 * the far corner untouched.  The input is never written to.
 */
static void
test_render_ring(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	g_autoptr(GBytes) in = grey_picture();
	g_autoptr(GBytes) out = NULL;
	g_autoptr(GBytes) before = g_bytes_new(g_bytes_get_data(in, NULL),
	                                       g_bytes_get_size(in));
	guint32 red = clawt_point_markup_color_nth(0, NULL);
	gint r = (gint)CLAWT_POINT_MARKUP_POINTER_RADIUS;
	const guint8 *edge;

	clawt_point_markup_add(m, CLAWT_POINT_MARK_POINTER, red, 60.5, 45.5);
	out = clawt_point_markup_render(m, in, W, H);
	g_assert_true(g_bytes_equal(in, before));

	g_assert_true(is_color(out, 60 + r, 45, red));       /* on the circle */
	g_assert_true(is_color(out, 60, 45 - r, red));
	g_assert_true(is_grey(out, 60, 45));                /* the middle */
	g_assert_true(is_grey(out, 0, 0));                  /* far away */
	g_assert_true(is_color(out, 60 + r + 12, 45, red)); /* a tick */

	/* the dark edge just outside the circle, off the ticks' axes:
	   darker than the grey it is drawn over, and not red */
	edge = pixel(out, 78, 63);
	g_assert_false(is_color(out, 78, 63, red));
	g_assert_cmpuint(edge[0], <, 128);
}

static void
test_render_shapes(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	g_autoptr(GBytes) in = grey_picture();
	g_autoptr(GBytes) out = NULL;
	guint32 yellow = clawt_point_markup_color_nth(1, NULL);
	guint32 green = clawt_point_markup_color_nth(2, NULL);
	guint32 cyan = clawt_point_markup_color_nth(3, NULL);
	gint i;

	/* a box from (10,10) to (50,40) */
	i = clawt_point_markup_add(m, CLAWT_POINT_MARK_BOX, green, 10.5, 10.5);
	clawt_point_markup_extend(m, (guint)i, 50.5, 40.5);
	/* a pen line along y = 70 */
	i = clawt_point_markup_add(m, CLAWT_POINT_MARK_PEN, cyan, 10.5, 70.5);
	clawt_point_markup_extend(m, (guint)i, 40.5, 70.5);
	clawt_point_markup_extend(m, (guint)i, 60.5, 70.5);
	/* an arrow pointing left to (70,20) */
	i = clawt_point_markup_add(m, CLAWT_POINT_MARK_ARROW, yellow, 110.5, 20.5);
	clawt_point_markup_extend(m, (guint)i, 70.5, 20.5);
	out = clawt_point_markup_render(m, in, W, H);

	g_assert_true(is_color(out, 30, 10, green));    /* the box's top */
	g_assert_true(is_color(out, 50, 25, green));    /* its right side */
	g_assert_true(is_grey(out, 30, 25));            /* hollow */
	g_assert_true(is_color(out, 25, 70, cyan));     /* the line */
	g_assert_true(is_color(out, 50, 70, cyan));
	g_assert_true(is_grey(out, 90, 70));            /* past its end */
	g_assert_true(is_color(out, 95, 20, yellow));   /* the shaft */
	/* a barb: back from the point and off the shaft */
	g_assert_true(is_color(out, 80, 15, yellow) ||
	              is_color(out, 81, 15, yellow));
}

/* A mark partly off the picture is clipped, never written past it. */
static void
test_render_clips(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	g_autoptr(GBytes) in = grey_picture();
	g_autoptr(GBytes) out = NULL;
	gint i;

	clawt_point_markup_add(m, CLAWT_POINT_MARK_POINTER,
	                       clawt_point_markup_color_nth(0, NULL), -5, -5);
	i = clawt_point_markup_add(m, CLAWT_POINT_MARK_PEN,
	                           clawt_point_markup_color_nth(1, NULL),
	                           -1000, 45);
	clawt_point_markup_extend(m, (guint)i, 5000, 45);
	out = clawt_point_markup_render(m, in, W, H);
	g_assert_cmpuint(g_bytes_get_size(out), ==, g_bytes_get_size(in));
	g_assert_true(is_color(out, 60, 45,
	                       clawt_point_markup_color_nth(1, NULL)));
}

/* ── Picking a mark up ──────────────────────────────────────────── */

static void
test_hit(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	gint ring;
	gint box;

	ring = clawt_point_markup_add(m, CLAWT_POINT_MARK_POINTER,
	                              clawt_point_markup_color_nth(0, NULL),
	                              100, 100);
	box = clawt_point_markup_add(m, CLAWT_POINT_MARK_BOX,
	                             clawt_point_markup_color_nth(1, NULL), 10, 10);
	clawt_point_markup_extend(m, (guint)box, 50, 50);

	/* the ring by its middle, the box only by its line */
	g_assert_cmpint(clawt_point_markup_hit(m, 101, 99, 4), ==, ring);
	g_assert_cmpint(clawt_point_markup_hit(m, 30, 11, 4), ==, box);
	g_assert_cmpint(clawt_point_markup_hit(m, 30, 30, 4), ==, -1);
	g_assert_cmpint(clawt_point_markup_hit(m, 300, 300, 4), ==, -1);

	/* the newest on top wins */
	clawt_point_markup_add(m, CLAWT_POINT_MARK_POINTER,
	                       clawt_point_markup_color_nth(0, NULL), 100, 100);
	g_assert_cmpint(clawt_point_markup_hit(m, 100, 100, 4), ==, 2);
}

/* ── What it says ───────────────────────────────────────────────── */

static void
test_describe(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	g_autofree gchar *none = clawt_point_markup_describe(m);
	g_autofree gchar *ring = NULL;
	g_autofree gchar *drawn = NULL;
	g_autofree gchar *moved = NULL;
	guint32 red = clawt_point_markup_color_nth(0, NULL);
	guint32 yellow = clawt_point_markup_color_nth(1, NULL);

	g_assert_null(none);
	clawt_point_markup_add(m, CLAWT_POINT_MARK_POINTER, red, 5, 5);
	ring = clawt_point_markup_describe(m);
	g_assert_cmpstr(ring, ==, "a red ring marks where the pointer was");

	/* alike marks counted together, in the order first drawn */
	clawt_point_markup_add(m, CLAWT_POINT_MARK_ARROW, yellow, 1, 1);
	clawt_point_markup_add(m, CLAWT_POINT_MARK_BOX, red, 1, 1);
	clawt_point_markup_add(m, CLAWT_POINT_MARK_ARROW, yellow, 2, 2);
	drawn = clawt_point_markup_describe(m);
	g_assert_cmpstr(drawn, ==,
	                "a red ring marks where the pointer was; the user drew "
	                "2 yellow arrows and a red box on it to show what they "
	                "mean");

	/* a ring the user moved says it is theirs */
	clawt_point_markup_move(m, 0, 10, 0);
	moved = clawt_point_markup_describe(m);
	g_assert_true(g_str_has_prefix(moved,
	              "a red ring marks what the user pointed at (they moved it "
	              "there themselves)"));
}

static void
test_hint(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	g_autofree gchar *nothing = clawt_point_markup_hint(NULL);
	g_autofree gchar *empty = clawt_point_markup_hint(m);
	g_autofree gchar *pointed = NULL;
	g_autofree gchar *put = NULL;
	g_autofree gchar *own = NULL;

	g_assert_cmpstr(nothing, ==,
	                "Double-click the picture to mark what you mean");
	g_assert_cmpstr(empty, ==, nothing);
	clawt_point_markup_add(m, CLAWT_POINT_MARK_POINTER,
	                       clawt_point_markup_color_nth(0, NULL), 5, 5);
	pointed = clawt_point_markup_hint(m);
	g_assert_cmpstr(pointed, ==, "The red ring is where you pointed");
	clawt_point_markup_move(m, 0, 3, 3);
	put = clawt_point_markup_hint(m);
	g_assert_cmpstr(put, ==, "The red ring is where you put it");
	clawt_point_markup_remove(m, 0);
	clawt_point_markup_add(m, CLAWT_POINT_MARK_BOX,
	                       clawt_point_markup_color_nth(2, NULL), 1, 1);
	own = clawt_point_markup_hint(m);
	g_assert_cmpstr(own, ==, "Your marks show what you mean");
}

static void
test_colors(void)
{
	const gchar *name = NULL;
	guint i;

	g_assert_cmpuint(clawt_point_markup_color_count(), >=, 2);
	g_assert_cmphex(clawt_point_markup_color_nth(0, &name), !=, 0);
	g_assert_cmpstr(name, ==, "red");
	for (i = 0; i < clawt_point_markup_color_count(); i++) {
		name = NULL;
		g_assert_cmphex(clawt_point_markup_color_nth(i, &name) & 0xff, ==,
		                0xff);
		g_assert_nonnull(name);
	}
	g_assert_cmphex(clawt_point_markup_color_nth(i, &name), ==, 0);
	g_assert_null(name);
}

/* ── JSON ───────────────────────────────────────────────────────── */

static ClawtPointMarkup *
from_text(const gchar *text, GError **error)
{
	g_autoptr(JsonParser) p = json_parser_new();

	g_assert_true(json_parser_load_from_data(p, text, -1, NULL));
	return clawt_point_markup_new_from_json(json_parser_get_root(p), error);
}

static void
test_json_round_trip(void)
{
	g_autoptr(ClawtPointMarkup) m = clawt_point_markup_new();
	g_autoptr(ClawtPointMarkup) back = NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	gint pen;

	clawt_point_markup_add(m, CLAWT_POINT_MARK_POINTER,
	                       clawt_point_markup_color_nth(0, NULL), 10, 12);
	clawt_point_markup_move(m, 0, 1, 1);
	pen = clawt_point_markup_add(m, CLAWT_POINT_MARK_PEN,
	                             clawt_point_markup_color_nth(3, NULL), 0.5, 1);
	clawt_point_markup_extend(m, (guint)pen, 7.25, 8);
	node = clawt_point_markup_to_json(m);
	back = clawt_point_markup_new_from_json(node, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_point_markup_get_count(back), ==, 2);
	g_assert_cmpint(clawt_point_markup_get_kind(back, 1), ==,
	                CLAWT_POINT_MARK_PEN);
	g_assert_cmphex(clawt_point_markup_get_color(back, 1), ==,
	                clawt_point_markup_color_nth(3, NULL));

	/* the same sentence, so "moved" came back too */
	a = clawt_point_markup_describe(m);
	b = clawt_point_markup_describe(back);
	g_assert_cmpstr(a, ==, b);
}

/* Nothing is half-read: each of these is refused whole. */
static void
test_json_refuses(void)
{
	static const gchar *bad[] = {
		"{}",
		"[{\"kind\":\"circle\",\"color\":\"#ff0000ff\",\"points\":[1,2]}]",
		"[{\"kind\":\"pen\",\"color\":\"red\",\"points\":[1,2]}]",
		"[{\"kind\":\"pen\",\"color\":\"#ff0000\",\"points\":[1,2]}]",
		"[{\"kind\":\"pen\",\"color\":\"#ff0000ff\",\"points\":[1,2,3]}]",
		"[{\"kind\":\"pen\",\"color\":\"#ff0000ff\",\"points\":[]}]",
		"[{\"kind\":\"pen\",\"color\":\"#ff0000ff\",\"points\":[1,\"2\"]}]",
		"[{\"kind\":\"pen\",\"color\":\"#ff0000ff\",\"points\":[1,1e300]}]",
		"[{\"kind\":\"pen\",\"color\":\"#ff0000ff\",\"points\":[1,2],"
		"\"moved\":\"yes\"}]",
		"[3]",
	};
	GString *many = g_string_new("[");
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++) {
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtPointMarkup) m = from_text(bad[i], &error);

		g_assert_null(m);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	}

	for (i = 0; i <= CLAWT_POINT_MARKUP_MAX_MARKS; i++)
		g_string_append_printf(many, "%s{\"kind\":\"box\",\"color\":"
		                       "\"#ff0000ff\",\"points\":[1,2]}",
		                       i > 0 ? "," : "");
	g_string_append_c(many, ']');
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtPointMarkup) m = from_text(many->str, &error);

		g_assert_null(m);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	}
	g_string_free(many, TRUE);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/point-markup/add-extend-move-remove",
	                test_add_extend_move_remove);
	g_test_add_func("/point-markup/limits", test_limits);
	g_test_add_func("/point-markup/copy-is-deep", test_copy_is_deep);
	g_test_add_func("/point-markup/render/without-marks-is-the-picture",
	                test_render_without_marks_is_the_picture);
	g_test_add_func("/point-markup/render/ring", test_render_ring);
	g_test_add_func("/point-markup/render/shapes", test_render_shapes);
	g_test_add_func("/point-markup/render/clips", test_render_clips);
	g_test_add_func("/point-markup/hit", test_hit);
	g_test_add_func("/point-markup/describe", test_describe);
	g_test_add_func("/point-markup/hint", test_hint);
	g_test_add_func("/point-markup/colors", test_colors);
	g_test_add_func("/point-markup/json/round-trip", test_json_round_trip);
	g_test_add_func("/point-markup/json/refuses", test_json_refuses);
	return g_test_run();
}
