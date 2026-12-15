/*
 * clawt-point-markup.c - Point and Chat: marks drawn on the picture
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.  See clawt-point-markup.h.
 *
 * The renderer draws with coverage masks, not with a graphics library:
 * libclawt is linked by the daemon, which must not link GTK or cairo,
 * and the marks are few simple shapes.  Each shape is a set of thick
 * segments (or a ring), and a mask holds, per pixel, the most any of
 * them covers -- so a freehand line's overlapping segments darken
 * nothing twice -- before the mask is blended once in the mark's
 * colour.
 */

#include "clawtilla.h"
#include "point/clawt-point-markup.h"

#include <math.h>
#include <string.h>

/* Half the drawn width of each kind of line, in the picture's pixels. */
#define POINT_MARK_HALF_WIDTH   (2.5)
#define POINT_ARROW_HALF_WIDTH  (3.0)
/* The dark edge drawn under every mark, beyond its own half width. */
#define POINT_EDGE_EXTRA        (1.75)
#define POINT_EDGE_ALPHA        (0.6)
/* An arrow's head: each barb's length and its angle off the shaft. */
#define POINT_ARROW_BARB        (18.0)
#define POINT_ARROW_ANGLE       (0.5)     /* radians, about 29 degrees */
/* The pointer ring's four ticks, outside the ring. */
#define POINT_TICK_GAP          (5.0)
#define POINT_TICK_LENGTH       (9.0)

typedef struct {
    ClawtPointMarkKind kind;
    guint32            rgba;
    gboolean           moved;    /* a pointer ring the user moved */
    GArray            *points;   /* gdouble x, y, x, y, ... */
} PointMark;

struct _ClawtPointMarkup {
    gint       ref_count;
    GPtrArray *marks;            /* PointMark*, oldest first */
};

G_DEFINE_BOXED_TYPE(ClawtPointMarkup, clawt_point_markup,
                    clawt_point_markup_ref, clawt_point_markup_unref)

/* The colours offered, the first the pointer ring's.  A client walks
   these with _count()/_nth() and keeps no list of its own. */
static const struct {
    const gchar *name;
    guint32      rgba;
} point_colors[] = {
    { "red",    0xff3b30ffu },
    { "yellow", 0xffcc00ffu },
    { "green",  0x34c759ffu },
    { "cyan",   0x32ade6ffu },
    { "white",  0xffffffffu },
};

/* ── Marks ───────────────────────────────────────────────────────────── */

static void
point_mark_free(gpointer p)
{
    PointMark *m = p;

    g_array_unref(m->points);
    g_free(m);
}

static PointMark *
point_mark_new(ClawtPointMarkKind kind, guint32 rgba)
{
    PointMark *m = g_new0(PointMark, 1);

    m->kind = kind;
    m->rgba = rgba;
    m->points = g_array_new(FALSE, FALSE, sizeof(gdouble));
    return m;
}

static guint
mark_n_points(const PointMark *m)
{
    return m->points->len / 2;
}

static void
mark_point(const PointMark *m, guint i, gdouble *x, gdouble *y)
{
    *x = g_array_index(m->points, gdouble, 2 * i);
    *y = g_array_index(m->points, gdouble, 2 * i + 1);
}

static void
mark_append(PointMark *m, gdouble x, gdouble y)
{
    g_array_append_val(m->points, x);
    g_array_append_val(m->points, y);
}

ClawtPointMarkup *
clawt_point_markup_new(void)
{
    ClawtPointMarkup *self = g_new0(ClawtPointMarkup, 1);

    self->ref_count = 1;
    self->marks = g_ptr_array_new_with_free_func(point_mark_free);
    return self;
}

ClawtPointMarkup *
clawt_point_markup_ref(ClawtPointMarkup *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);
    return self;
}

void
clawt_point_markup_unref(ClawtPointMarkup *self)
{
    g_return_if_fail(self != NULL);

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;
    g_ptr_array_unref(self->marks);
    g_free(self);
}

ClawtPointMarkup *
clawt_point_markup_copy(ClawtPointMarkup *self)
{
    ClawtPointMarkup *copy;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    copy = clawt_point_markup_new();
    for (i = 0; i < self->marks->len; i++) {
        const PointMark *m = g_ptr_array_index(self->marks, i);
        PointMark *c = point_mark_new(m->kind, m->rgba);

        c->moved = m->moved;
        g_array_append_vals(c->points, m->points->data, m->points->len);
        g_ptr_array_add(copy->marks, c);
    }
    return copy;
}

/* A coordinate a mark may hold: finite, and not so far off the picture
   that arithmetic on it stops meaning anything. */
static gboolean
coordinate_ok(gdouble v)
{
    return isfinite(v) && fabs(v) < 1.0e6;
}

gint
clawt_point_markup_add(ClawtPointMarkup   *self,
                       ClawtPointMarkKind  kind,
                       guint32             rgba,
                       gdouble             x,
                       gdouble             y)
{
    PointMark *m;

    g_return_val_if_fail(self != NULL, -1);

    if (self->marks->len >= CLAWT_POINT_MARKUP_MAX_MARKS ||
        !coordinate_ok(x) || !coordinate_ok(y))
        return -1;
    m = point_mark_new(kind, rgba);
    mark_append(m, x, y);
    g_ptr_array_add(self->marks, m);
    return (gint)self->marks->len - 1;
}

static PointMark *
mark_at(ClawtPointMarkup *self, guint index)
{
    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(index < self->marks->len, NULL);

    return g_ptr_array_index(self->marks, index);
}

void
clawt_point_markup_extend(ClawtPointMarkup *self,
                          guint             index,
                          gdouble           x,
                          gdouble           y)
{
    PointMark *m = mark_at(self, index);
    gdouble lx;
    gdouble ly;

    if (m == NULL || !coordinate_ok(x) || !coordinate_ok(y))
        return;

    /*
     * Every kind is named, with no default: a new kind has to say what
     * dragging does to it (AGENTS.md, -Wswitch).
     */
    switch (m->kind) {
    case CLAWT_POINT_MARK_POINTER:
        break;
    case CLAWT_POINT_MARK_PEN:
        mark_point(m, mark_n_points(m) - 1, &lx, &ly);
        if (mark_n_points(m) < CLAWT_POINT_MARKUP_MAX_POINTS &&
            (fabs(x - lx) >= 0.5 || fabs(y - ly) >= 0.5))
            mark_append(m, x, y);
        break;
    case CLAWT_POINT_MARK_ARROW:
    case CLAWT_POINT_MARK_BOX:
        if (mark_n_points(m) < 2) {
            mark_append(m, x, y);
        } else {
            g_array_index(m->points, gdouble, 2) = x;
            g_array_index(m->points, gdouble, 3) = y;
        }
        break;
    }
}

void
clawt_point_markup_move(ClawtPointMarkup *self,
                        guint             index,
                        gdouble           dx,
                        gdouble           dy)
{
    PointMark *m = mark_at(self, index);
    guint i;

    if (m == NULL || !coordinate_ok(dx) || !coordinate_ok(dy))
        return;
    for (i = 0; i < mark_n_points(m); i++) {
        gdouble *p = &g_array_index(m->points, gdouble, 2 * i);
        gdouble nx = p[0] + dx;
        gdouble ny = p[1] + dy;

        if (!coordinate_ok(nx) || !coordinate_ok(ny))
            return;
        p[0] = nx;
        p[1] = ny;
    }
    if (m->kind == CLAWT_POINT_MARK_POINTER && (dx != 0.0 || dy != 0.0))
        m->moved = TRUE;
}

void
clawt_point_markup_remove(ClawtPointMarkup *self, guint index)
{
    if (mark_at(self, index) == NULL)
        return;
    g_ptr_array_remove_index(self->marks, index);
}

gboolean
clawt_point_markup_undo(ClawtPointMarkup *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    if (self->marks->len == 0)
        return FALSE;
    g_ptr_array_remove_index(self->marks, self->marks->len - 1);
    return TRUE;
}

void
clawt_point_markup_clear(ClawtPointMarkup *self)
{
    g_return_if_fail(self != NULL);

    g_ptr_array_set_size(self->marks, 0);
}

guint
clawt_point_markup_get_count(ClawtPointMarkup *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->marks->len;
}

ClawtPointMarkKind
clawt_point_markup_get_kind(ClawtPointMarkup *self, guint index)
{
    PointMark *m = mark_at(self, index);

    return m != NULL ? m->kind : CLAWT_POINT_MARK_POINTER;
}

guint32
clawt_point_markup_get_color(ClawtPointMarkup *self, guint index)
{
    PointMark *m = mark_at(self, index);

    return m != NULL ? m->rgba : 0;
}

guint
clawt_point_markup_get_n_points(ClawtPointMarkup *self, guint index)
{
    PointMark *m = mark_at(self, index);

    return m != NULL ? mark_n_points(m) : 0;
}

void
clawt_point_markup_get_point(ClawtPointMarkup *self,
                             guint             index,
                             guint             point,
                             gdouble          *out_x,
                             gdouble          *out_y)
{
    PointMark *m = mark_at(self, index);
    gdouble x = 0.0;
    gdouble y = 0.0;

    if (m != NULL && point < mark_n_points(m))
        mark_point(m, point, &x, &y);
    if (out_x != NULL)
        *out_x = x;
    if (out_y != NULL)
        *out_y = y;
}

gint
clawt_point_markup_find(ClawtPointMarkup *self, ClawtPointMarkKind kind)
{
    guint i;

    g_return_val_if_fail(self != NULL, -1);

    for (i = 0; i < self->marks->len; i++)
        if (((PointMark *)g_ptr_array_index(self->marks, i))->kind == kind)
            return (gint)i;
    return -1;
}

/* ── Geometry ────────────────────────────────────────────────────────── */

/* The distance from (px, py) to the segment (x0, y0)-(x1, y1). */
static gdouble
segment_distance(gdouble px, gdouble py,
                 gdouble x0, gdouble y0, gdouble x1, gdouble y1)
{
    gdouble dx = x1 - x0;
    gdouble dy = y1 - y0;
    gdouble len2 = dx * dx + dy * dy;
    gdouble t = 0.0;

    if (len2 > 0.0) {
        t = ((px - x0) * dx + (py - y0) * dy) / len2;
        t = CLAMP(t, 0.0, 1.0);
    }
    dx = px - (x0 + t * dx);
    dy = py - (y0 + t * dy);
    return sqrt(dx * dx + dy * dy);
}

/*
 * The segments a mark is drawn with, called once each; a pointer ring
 * draws its circle separately.  An arrow is its shaft and two barbs;
 * a box its four sides; a pen line each pair of neighbours (a single
 * point is a zero-length segment, which draws a dot).
 */
typedef void (*SegmentFunc)(gdouble x0, gdouble y0, gdouble x1, gdouble y1,
                            gpointer user_data);

static void
mark_segments(const PointMark *m, SegmentFunc fn, gpointer user_data)
{
    guint n = mark_n_points(m);
    gdouble x0;
    gdouble y0;
    gdouble x1;
    gdouble y1;
    guint i;

    mark_point(m, 0, &x0, &y0);
    if (n >= 2)
        mark_point(m, n - 1, &x1, &y1);
    else {
        x1 = x0;
        y1 = y0;
    }

    switch (m->kind) {
    case CLAWT_POINT_MARK_POINTER: {
        /* Four ticks outside the ring, like a sight: they say where the
           centre is even where the ring crosses busy detail. */
        gdouble a = CLAWT_POINT_MARKUP_POINTER_RADIUS + POINT_TICK_GAP;
        gdouble b = a + POINT_TICK_LENGTH;

        fn(x0 - b, y0, x0 - a, y0, user_data);
        fn(x0 + a, y0, x0 + b, y0, user_data);
        fn(x0, y0 - b, x0, y0 - a, user_data);
        fn(x0, y0 + a, x0, y0 + b, user_data);
        break;
    }
    case CLAWT_POINT_MARK_PEN:
        if (n == 1)
            fn(x0, y0, x0, y0, user_data);
        for (i = 1; i < n; i++) {
            gdouble ax;
            gdouble ay;
            gdouble bx;
            gdouble by;

            mark_point(m, i - 1, &ax, &ay);
            mark_point(m, i, &bx, &by);
            fn(ax, ay, bx, by, user_data);
        }
        break;
    case CLAWT_POINT_MARK_ARROW: {
        gdouble angle = atan2(y1 - y0, x1 - x0);
        gdouble len = sqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
        gdouble barb = MIN(POINT_ARROW_BARB, MAX(len * 0.6, 6.0));

        fn(x0, y0, x1, y1, user_data);
        if (len >= 1.0) {
            fn(x1, y1, x1 - barb * cos(angle - POINT_ARROW_ANGLE),
               y1 - barb * sin(angle - POINT_ARROW_ANGLE), user_data);
            fn(x1, y1, x1 - barb * cos(angle + POINT_ARROW_ANGLE),
               y1 - barb * sin(angle + POINT_ARROW_ANGLE), user_data);
        }
        break;
    }
    case CLAWT_POINT_MARK_BOX:
        fn(x0, y0, x1, y0, user_data);
        fn(x1, y0, x1, y1, user_data);
        fn(x1, y1, x0, y1, user_data);
        fn(x0, y1, x0, y0, user_data);
        break;
    }
}

static gdouble
mark_half_width(const PointMark *m)
{
    return m->kind == CLAWT_POINT_MARK_ARROW ? POINT_ARROW_HALF_WIDTH
                                             : POINT_MARK_HALF_WIDTH;
}

typedef struct {
    gdouble px;
    gdouble py;
    gdouble best;
} HitProbe;

static void
hit_segment(gdouble x0, gdouble y0, gdouble x1, gdouble y1, gpointer data)
{
    HitProbe *h = data;

    h->best = MIN(h->best, segment_distance(h->px, h->py, x0, y0, x1, y1));
}

gint
clawt_point_markup_hit(ClawtPointMarkup *self,
                       gdouble           x,
                       gdouble           y,
                       gdouble           slop)
{
    gint i;

    g_return_val_if_fail(self != NULL, -1);

    /* Newest first: the mark drawn on top is the one under the press. */
    for (i = (gint)self->marks->len - 1; i >= 0; i--) {
        const PointMark *m = g_ptr_array_index(self->marks, i);
        HitProbe h = { x, y, G_MAXDOUBLE };

        if (m->kind == CLAWT_POINT_MARK_POINTER) {
            gdouble cx;
            gdouble cy;

            mark_point(m, 0, &cx, &cy);
            if (sqrt((x - cx) * (x - cx) + (y - cy) * (y - cy)) <=
                CLAWT_POINT_MARKUP_POINTER_RADIUS + slop)
                return i;
        }
        mark_segments(m, hit_segment, &h);
        if (h.best <= mark_half_width(m) + slop)
            return i;
    }
    return -1;
}

/* ── Rendering ───────────────────────────────────────────────────────── */

/*
 * One pass of one mark: a coverage mask the size of the picture, and
 * the box it was written in, so blending and clearing touch only that.
 */
typedef struct {
    guint8 *mask;
    gint    width;
    gint    height;
    gdouble half_width;
    gint    x0;
    gint    y0;
    gint    x1;               /* exclusive */
    gint    y1;
} Coverage;

/* Widens the written box to [x0, x1) x [y0, y1), clipped to the
   picture; FALSE when nothing of it is on the picture. */
static gboolean
coverage_box(Coverage *c, gdouble fx0, gdouble fy0, gdouble fx1, gdouble fy1,
             gint *x0, gint *y0, gint *x1, gint *y1)
{
    *x0 = (gint)floor(MAX(fx0, 0.0));
    *y0 = (gint)floor(MAX(fy0, 0.0));
    *x1 = (gint)ceil(MIN(fx1, (gdouble)c->width));
    *y1 = (gint)ceil(MIN(fy1, (gdouble)c->height));
    if (*x0 >= *x1 || *y0 >= *y1)
        return FALSE;
    c->x0 = MIN(c->x0, *x0);
    c->y0 = MIN(c->y0, *y0);
    c->x1 = MAX(c->x1, *x1);
    c->y1 = MAX(c->y1, *y1);
    return TRUE;
}

/* Coverage of a pixel whose centre is @d from the line's middle: whole
   inside the half width, none a pixel past it, a ramp between. */
static guint8
coverage_at(gdouble d, gdouble half_width)
{
    gdouble v = half_width + 0.5 - d;

    if (v <= 0.0)
        return 0;
    if (v >= 1.0)
        return 255;
    return (guint8)(v * 255.0 + 0.5);
}

static void
cover_segment(gdouble x0, gdouble y0, gdouble x1, gdouble y1, gpointer data)
{
    Coverage *c = data;
    gdouble r = c->half_width + 1.0;
    gint bx0;
    gint by0;
    gint bx1;
    gint by1;
    gint px;
    gint py;

    if (!coverage_box(c, MIN(x0, x1) - r, MIN(y0, y1) - r,
                      MAX(x0, x1) + r, MAX(y0, y1) + r,
                      &bx0, &by0, &bx1, &by1))
        return;
    for (py = by0; py < by1; py++)
        for (px = bx0; px < bx1; px++) {
            guint8 v = coverage_at(segment_distance(px + 0.5, py + 0.5,
                                                    x0, y0, x1, y1),
                                   c->half_width);
            guint8 *slot = &c->mask[(gsize)py * (gsize)c->width + (gsize)px];

            if (v > *slot)
                *slot = v;
        }
}

static void
cover_ring(Coverage *c, gdouble cx, gdouble cy, gdouble radius)
{
    gdouble r = radius + c->half_width + 1.0;
    gint bx0;
    gint by0;
    gint bx1;
    gint by1;
    gint px;
    gint py;

    if (!coverage_box(c, cx - r, cy - r, cx + r, cy + r,
                      &bx0, &by0, &bx1, &by1))
        return;
    for (py = by0; py < by1; py++)
        for (px = bx0; px < bx1; px++) {
            gdouble dx = px + 0.5 - cx;
            gdouble dy = py + 0.5 - cy;
            guint8 v = coverage_at(fabs(sqrt(dx * dx + dy * dy) - radius),
                                   c->half_width);
            guint8 *slot = &c->mask[(gsize)py * (gsize)c->width + (gsize)px];

            if (v > *slot)
                *slot = v;
        }
}

/* Blends the mask in @rgba (0xRRGGBBAA) scaled by @alpha over the
   pixels, then clears what it read, ready for the next pass. */
static void
coverage_blend(Coverage *c, guint8 *pixels, guint32 rgba, gdouble alpha)
{
    gdouble cr = (gdouble)((rgba >> 24) & 0xff);
    gdouble cg = (gdouble)((rgba >> 16) & 0xff);
    gdouble cb = (gdouble)((rgba >> 8) & 0xff);
    gdouble ca = alpha * (gdouble)(rgba & 0xff) / 255.0;
    gint px;
    gint py;

    for (py = c->y0; py < c->y1; py++)
        for (px = c->x0; px < c->x1; px++) {
            gsize at = (gsize)py * (gsize)c->width + (gsize)px;
            guint8 *p = pixels + at * 4;
            gdouble a = ca * (gdouble)c->mask[at] / 255.0;

            if (a <= 0.0)
                continue;
            p[0] = (guint8)(cr * a + p[0] * (1.0 - a) + 0.5);
            p[1] = (guint8)(cg * a + p[1] * (1.0 - a) + 0.5);
            p[2] = (guint8)(cb * a + p[2] * (1.0 - a) + 0.5);
            p[3] = (guint8)(255.0 * a + p[3] * (1.0 - a) + 0.5);
            c->mask[at] = 0;
        }
}

static void
coverage_reset(Coverage *c, gdouble half_width)
{
    c->half_width = half_width;
    c->x0 = c->width;
    c->y0 = c->height;
    c->x1 = 0;
    c->y1 = 0;
}

/* One mark: its dark edge, then itself, so it reads on any background. */
static void
render_mark(Coverage *c, guint8 *pixels, const PointMark *m)
{
    gdouble hw = mark_half_width(m);
    guint pass;

    for (pass = 0; pass < 2; pass++) {
        coverage_reset(c, pass == 0 ? hw + POINT_EDGE_EXTRA : hw);
        if (m->kind == CLAWT_POINT_MARK_POINTER) {
            gdouble cx;
            gdouble cy;

            mark_point(m, 0, &cx, &cy);
            cover_ring(c, cx, cy, CLAWT_POINT_MARKUP_POINTER_RADIUS);
        }
        mark_segments(m, cover_segment, c);
        coverage_blend(c, pixels, pass == 0 ? 0x000000ffu : m->rgba,
                       pass == 0 ? POINT_EDGE_ALPHA : 1.0);
    }
}

GBytes *
clawt_point_markup_render(ClawtPointMarkup *self,
                          GBytes           *rgba,
                          gint              width,
                          gint              height)
{
    Coverage c;
    guint8 *pixels;
    gsize size = 0;
    const guint8 *src;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(rgba != NULL, NULL);
    g_return_val_if_fail(width > 0 && height > 0, NULL);

    src = g_bytes_get_data(rgba, &size);
    g_return_val_if_fail(size == (gsize)width * (gsize)height * 4, NULL);

    pixels = g_memdup2(src, size);
    if (self->marks->len == 0)
        return g_bytes_new_take(pixels, size);

    memset(&c, 0, sizeof c);
    c.width = width;
    c.height = height;
    c.mask = g_malloc0((gsize)width * (gsize)height);
    for (i = 0; i < self->marks->len; i++)
        render_mark(&c, pixels, g_ptr_array_index(self->marks, i));
    g_free(c.mask);
    return g_bytes_new_take(pixels, size);
}

/* ── For the agent ───────────────────────────────────────────────────── */

static const gchar *
color_name(guint32 rgba)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS(point_colors); i++)
        if (point_colors[i].rgba == rgba)
            return point_colors[i].name;
    return NULL;
}

static const gchar *
kind_noun(ClawtPointMarkKind kind, gboolean plural)
{
    switch (kind) {
    case CLAWT_POINT_MARK_POINTER:
        return plural ? "rings" : "ring";
    case CLAWT_POINT_MARK_PEN:
        return plural ? "freehand lines" : "freehand line";
    case CLAWT_POINT_MARK_ARROW:
        return plural ? "arrows" : "arrow";
    case CLAWT_POINT_MARK_BOX:
        return plural ? "boxes" : "box";
    }
    return "mark";
}

gchar *
clawt_point_markup_describe(ClawtPointMarkup *self)
{
    g_autoptr(GPtrArray) parts = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) drawn = g_ptr_array_new_with_free_func(g_free);
    gboolean *counted;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    if (self->marks->len == 0)
        return NULL;

    /* The capture's ring, and whether the user put it somewhere else. */
    for (i = 0; i < self->marks->len; i++) {
        const PointMark *m = g_ptr_array_index(self->marks, i);
        const gchar *name = color_name(m->rgba);

        if (m->kind != CLAWT_POINT_MARK_POINTER)
            continue;
        g_ptr_array_add(parts, g_strdup_printf(
            m->moved ? "a %s%sring marks what the user pointed at (they "
                       "moved it there themselves)"
                     : "a %s%sring marks where the pointer was",
            name != NULL ? name : "", name != NULL ? " " : ""));
        break;
    }

    /* The user's own marks, alike ones counted together, in the order
       they were first drawn: "2 yellow arrows and a red box". */
    counted = g_new0(gboolean, self->marks->len);
    for (i = 0; i < self->marks->len; i++) {
        const PointMark *m = g_ptr_array_index(self->marks, i);
        const gchar *name = color_name(m->rgba);
        guint n = 0;
        guint j;

        if (counted[i] || m->kind == CLAWT_POINT_MARK_POINTER)
            continue;
        for (j = i; j < self->marks->len; j++) {
            const PointMark *o = g_ptr_array_index(self->marks, j);

            if (!counted[j] && o->kind == m->kind && o->rgba == m->rgba) {
                counted[j] = TRUE;
                n++;
            }
        }
        if (n == 1)
            g_ptr_array_add(drawn, g_strdup_printf(
                "%s%s%s %s", m->kind == CLAWT_POINT_MARK_ARROW &&
                             name == NULL ? "an" : "a",
                name != NULL ? " " : "", name != NULL ? name : "",
                kind_noun(m->kind, FALSE)));
        else
            g_ptr_array_add(drawn, g_strdup_printf(
                "%u%s%s %s", n, name != NULL ? " " : "",
                name != NULL ? name : "", kind_noun(m->kind, TRUE)));
    }
    g_free(counted);

    if (drawn->len > 0) {
        GString *line = g_string_new("the user drew ");

        for (i = 0; i < drawn->len; i++) {
            if (i > 0)
                g_string_append(line, i + 1 == drawn->len ? " and " : ", ");
            g_string_append(line, g_ptr_array_index(drawn, i));
        }
        g_string_append(line, " on it to show what they mean");
        g_ptr_array_add(parts, g_string_free(line, FALSE));
    }

    if (parts->len == 0)
        return NULL;
    g_ptr_array_add(parts, NULL);
    return g_strjoinv("; ", (gchar **)parts->pdata);
}

gchar *
clawt_point_markup_hint(ClawtPointMarkup *self)
{
    gint ring;
    const PointMark *m;
    const gchar *name;

    if (self == NULL || self->marks->len == 0)
        return g_strdup("Double-click the picture to mark what you mean");
    ring = clawt_point_markup_find(self, CLAWT_POINT_MARK_POINTER);
    if (ring < 0)
        return g_strdup("Your marks show what you mean");
    m = g_ptr_array_index(self->marks, (guint)ring);
    name = color_name(m->rgba);
    return g_strdup_printf(m->moved ? "The %s%sring is where you put it"
                                    : "The %s%sring is where you pointed",
                           name != NULL ? name : "",
                           name != NULL ? " " : "");
}

/* ── JSON ────────────────────────────────────────────────────────────── */

JsonNode *
clawt_point_markup_to_json(ClawtPointMarkup *self)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    guint i;
    guint j;

    g_return_val_if_fail(self != NULL, NULL);

    json_builder_begin_array(b);
    for (i = 0; i < self->marks->len; i++) {
        const PointMark *m = g_ptr_array_index(self->marks, i);
        g_autofree gchar *color = g_strdup_printf("#%08x", m->rgba);

        json_builder_begin_object(b);
        json_builder_set_member_name(b, "kind");
        json_builder_add_string_value(
            b, clawt_enum_to_nick(CLAWT_TYPE_POINT_MARK_KIND, m->kind));
        json_builder_set_member_name(b, "color");
        json_builder_add_string_value(b, color);
        if (m->moved) {
            json_builder_set_member_name(b, "moved");
            json_builder_add_boolean_value(b, TRUE);
        }
        json_builder_set_member_name(b, "points");
        json_builder_begin_array(b);
        for (j = 0; j < m->points->len; j++)
            json_builder_add_double_value(
                b, g_array_index(m->points, gdouble, j));
        json_builder_end_array(b);
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
    return json_builder_get_root(b);
}

static gboolean
markup_fail(GError **error, const gchar *what)
{
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                "point markup: %s", what);
    return FALSE;
}

/* "#rrggbbaa", lower or upper case, and nothing else. */
static gboolean
parse_color(const gchar *s, guint32 *out)
{
    guint64 v;
    gchar *end = NULL;
    guint i;

    if (s == NULL || strlen(s) != 9 || s[0] != '#')
        return FALSE;
    for (i = 1; i < 9; i++)
        if (!g_ascii_isxdigit(s[i]))
            return FALSE;
    v = g_ascii_strtoull(s + 1, &end, 16);
    if (end == NULL || *end != '\0')
        return FALSE;
    *out = (guint32)v;
    return TRUE;
}

static gboolean
read_mark(JsonNode *node, PointMark **out, GError **error)
{
    JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node)
                                                 : NULL;
    JsonNode *n;
    JsonArray *pts;
    const gchar *s;
    gint kind = 0;
    guint32 rgba = 0;
    PointMark *m;
    guint i;

    if (o == NULL)
        return markup_fail(error, "a mark must be an object");

    n = json_object_get_member(o, "kind");
    s = (n != NULL && JSON_NODE_HOLDS_VALUE(n) &&
         json_node_get_value_type(n) == G_TYPE_STRING)
        ? json_node_get_string(n) : NULL;
    if (s == NULL ||
        !clawt_enum_from_nick(CLAWT_TYPE_POINT_MARK_KIND, s, &kind))
        return markup_fail(error, "a mark's 'kind' is not one it knows");

    n = json_object_get_member(o, "color");
    s = (n != NULL && JSON_NODE_HOLDS_VALUE(n) &&
         json_node_get_value_type(n) == G_TYPE_STRING)
        ? json_node_get_string(n) : NULL;
    if (!parse_color(s, &rgba))
        return markup_fail(error, "a mark's 'color' must be \"#rrggbbaa\"");

    n = json_object_get_member(o, "points");
    pts = (n != NULL && JSON_NODE_HOLDS_ARRAY(n)) ? json_node_get_array(n)
                                                  : NULL;
    if (pts == NULL || json_array_get_length(pts) == 0 ||
        json_array_get_length(pts) % 2 != 0 ||
        json_array_get_length(pts) / 2 > CLAWT_POINT_MARKUP_MAX_POINTS)
        return markup_fail(error, "a mark's 'points' must be pairs of "
                                  "numbers, at least one pair");

    m = point_mark_new((ClawtPointMarkKind)kind, rgba);
    for (i = 0; i < json_array_get_length(pts); i++) {
        JsonNode *e = json_array_get_element(pts, i);
        GType t = JSON_NODE_HOLDS_VALUE(e) ? json_node_get_value_type(e)
                                           : G_TYPE_INVALID;
        gdouble v;

        if (t != G_TYPE_DOUBLE && t != G_TYPE_INT64) {
            point_mark_free(m);
            return markup_fail(error, "a mark's points must be numbers");
        }
        v = json_node_get_double(e);
        if (!coordinate_ok(v)) {
            point_mark_free(m);
            return markup_fail(error, "a mark's point is out of range");
        }
        g_array_append_val(m->points, v);
    }

    n = json_object_get_member(o, "moved");
    if (n != NULL) {
        if (!JSON_NODE_HOLDS_VALUE(n) ||
            json_node_get_value_type(n) != G_TYPE_BOOLEAN) {
            point_mark_free(m);
            return markup_fail(error, "a mark's 'moved' must be a boolean");
        }
        m->moved = json_node_get_boolean(n);
    }
    *out = m;
    return TRUE;
}

ClawtPointMarkup *
clawt_point_markup_new_from_json(JsonNode *node, GError **error)
{
    g_autoptr(ClawtPointMarkup) self = NULL;
    JsonArray *a;
    guint i;

    g_return_val_if_fail(error == NULL || *error == NULL, NULL);

    a = (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
        ? json_node_get_array(node) : NULL;
    if (a == NULL) {
        markup_fail(error, "not a JSON array");
        return NULL;
    }
    if (json_array_get_length(a) > CLAWT_POINT_MARKUP_MAX_MARKS) {
        markup_fail(error, "too many marks");
        return NULL;
    }

    self = clawt_point_markup_new();
    for (i = 0; i < json_array_get_length(a); i++) {
        PointMark *m = NULL;

        if (!read_mark(json_array_get_element(a, i), &m, error))
            return NULL;
        g_ptr_array_add(self->marks, m);
    }
    return g_steal_pointer(&self);
}

/* ── Colours ─────────────────────────────────────────────────────────── */

guint
clawt_point_markup_color_count(void)
{
    return G_N_ELEMENTS(point_colors);
}

guint32
clawt_point_markup_color_nth(guint n, const gchar **out_name)
{
    if (n >= G_N_ELEMENTS(point_colors)) {
        if (out_name != NULL)
            *out_name = NULL;
        return 0;
    }
    if (out_name != NULL)
        *out_name = point_colors[n].name;
    return point_colors[n].rgba;
}
