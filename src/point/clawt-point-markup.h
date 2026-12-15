/*
 * clawt-point-markup.h - Point and Chat: marks drawn on the picture
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A Point and Chat picture is a crop around the pointer, and a crop
 * alone does not say what in it was meant: an agent shown a desktop, a
 * chat client and an editor guessed the editor because it had focus,
 * when the pointer was on the wallpaper between them.  So the capture
 * puts a ring where the pointer was, and the user can move it, take it
 * away, or draw their own marks -- a freehand line, an arrow, a box --
 * before sending.
 *
 * The marks are data (ClawtPointMarkup) and one renderer draws them,
 * clawt_point_markup_render(): the GTK and lrg bubbles preview with it
 * and the picture the agent gets is made with it, so what the user saw
 * is what was sent, in both clients alike.  Coordinates are the
 * picture's own pixels, never the screen's or a widget's.
 */

#ifndef CLAWT_POINT_MARKUP_H
#define CLAWT_POINT_MARKUP_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"

G_BEGIN_DECLS

/**
 * CLAWT_POINT_MARKUP_MAX_MARKS:
 * The most marks one picture keeps.  A mark past it is refused, so a
 * runaway client (or a hostile JSON document) cannot make every render
 * walk thousands of strokes.
 */
#define CLAWT_POINT_MARKUP_MAX_MARKS (64)

/**
 * CLAWT_POINT_MARKUP_MAX_POINTS:
 * The most points one mark keeps.  A freehand line drawn for a long
 * time adds a point per motion event; past this the line stops growing
 * rather than slowing every frame of the preview.
 */
#define CLAWT_POINT_MARKUP_MAX_POINTS (2048)

/**
 * CLAWT_POINT_MARKUP_POINTER_RADIUS:
 * The radius, in the picture's pixels, of the ring that marks the
 * pointer.  Large enough to read at thumbnail size, small enough not to
 * hide what it circles.
 */
#define CLAWT_POINT_MARKUP_POINTER_RADIUS (22.0)

#define CLAWT_TYPE_POINT_MARKUP (clawt_point_markup_get_type())

/**
 * ClawtPointMarkup:
 *
 * The marks drawn on one Point and Chat picture, oldest first (a later
 * mark is drawn over an earlier one).  Reference-counted and not
 * thread-safe: one client edits it on one thread, and a worker given it
 * is given a copy (clawt_point_markup_copy()).
 *
 * Since: 0.91.0
 */
typedef struct _ClawtPointMarkup ClawtPointMarkup;

GType clawt_point_markup_get_type(void) G_GNUC_CONST;

/**
 * clawt_point_markup_new:
 *
 * Returns: (transfer full): a markup with no marks
 *
 * Since: 0.91.0
 */
ClawtPointMarkup *clawt_point_markup_new(void);

/**
 * clawt_point_markup_ref:
 * @self: a #ClawtPointMarkup
 *
 * Returns: (transfer full): @self
 *
 * Since: 0.91.0
 */
ClawtPointMarkup *clawt_point_markup_ref(ClawtPointMarkup *self);

/**
 * clawt_point_markup_unref:
 * @self: (transfer full): a #ClawtPointMarkup
 *
 * Since: 0.91.0
 */
void clawt_point_markup_unref(ClawtPointMarkup *self);

/**
 * clawt_point_markup_copy:
 * @self: a #ClawtPointMarkup
 *
 * A deep copy, for a worker that renders while the client keeps
 * editing.
 *
 * Returns: (transfer full): a new markup with the same marks
 *
 * Since: 0.91.0
 */
ClawtPointMarkup *clawt_point_markup_copy(ClawtPointMarkup *self);

/**
 * clawt_point_markup_add:
 * @self: a #ClawtPointMarkup
 * @kind: what kind of mark
 * @rgba: its colour, 0xRRGGBBAA (one of clawt_point_markup_color_nth())
 * @x: its first point's x, in the picture's pixels
 * @y: its first point's y
 *
 * Starts a mark at one point.  A pen line grows with
 * clawt_point_markup_extend(); an arrow and a box take their second
 * point the same way (each call moves the last point rather than adding
 * one); a pointer ring has only its centre.
 *
 * Returns: the new mark's index, or -1 when the markup already holds
 *   %CLAWT_POINT_MARKUP_MAX_MARKS
 *
 * Since: 0.91.0
 */
gint clawt_point_markup_add(ClawtPointMarkup   *self,
                            ClawtPointMarkKind  kind,
                            guint32             rgba,
                            gdouble             x,
                            gdouble             y);

/**
 * clawt_point_markup_extend:
 * @self: a #ClawtPointMarkup
 * @index: the mark
 * @x: the new point's x, in the picture's pixels
 * @y: the new point's y
 *
 * Continues a mark as the pointer is dragged: a pen line gains a point
 * (until %CLAWT_POINT_MARKUP_MAX_POINTS, and not when it is within
 * half a pixel of the last one), an arrow or a box sets its second
 * point, a pointer ring is unchanged.
 *
 * Since: 0.91.0
 */
void clawt_point_markup_extend(ClawtPointMarkup *self,
                               guint             index,
                               gdouble           x,
                               gdouble           y);

/**
 * clawt_point_markup_move:
 * @self: a #ClawtPointMarkup
 * @index: the mark
 * @dx: how far right, in the picture's pixels
 * @dy: how far down
 *
 * Moves a whole mark: how the ring is put on what was really meant.
 *
 * Since: 0.91.0
 */
void clawt_point_markup_move(ClawtPointMarkup *self,
                             guint             index,
                             gdouble           dx,
                             gdouble           dy);

/**
 * clawt_point_markup_remove:
 * @self: a #ClawtPointMarkup
 * @index: the mark
 *
 * Takes one mark away; later marks move down an index.
 *
 * Since: 0.91.0
 */
void clawt_point_markup_remove(ClawtPointMarkup *self, guint index);

/**
 * clawt_point_markup_undo:
 * @self: a #ClawtPointMarkup
 *
 * Takes the newest mark away.
 *
 * Returns: %TRUE when there was one to take
 *
 * Since: 0.91.0
 */
gboolean clawt_point_markup_undo(ClawtPointMarkup *self);

/**
 * clawt_point_markup_clear:
 * @self: a #ClawtPointMarkup
 *
 * Takes every mark away, the pointer ring included.
 *
 * Since: 0.91.0
 */
void clawt_point_markup_clear(ClawtPointMarkup *self);

/**
 * clawt_point_markup_get_count:
 * @self: a #ClawtPointMarkup
 *
 * Returns: how many marks there are
 *
 * Since: 0.91.0
 */
guint clawt_point_markup_get_count(ClawtPointMarkup *self);

/**
 * clawt_point_markup_get_kind:
 * @self: a #ClawtPointMarkup
 * @index: the mark
 *
 * Returns: what kind of mark it is
 *
 * Since: 0.91.0
 */
ClawtPointMarkKind clawt_point_markup_get_kind(ClawtPointMarkup *self,
                                               guint             index);

/**
 * clawt_point_markup_get_color:
 * @self: a #ClawtPointMarkup
 * @index: the mark
 *
 * Returns: its colour, 0xRRGGBBAA
 *
 * Since: 0.91.0
 */
guint32 clawt_point_markup_get_color(ClawtPointMarkup *self, guint index);

/**
 * clawt_point_markup_get_n_points:
 * @self: a #ClawtPointMarkup
 * @index: the mark
 *
 * Returns: how many points the mark has
 *
 * Since: 0.91.0
 */
guint clawt_point_markup_get_n_points(ClawtPointMarkup *self, guint index);

/**
 * clawt_point_markup_get_point:
 * @self: a #ClawtPointMarkup
 * @index: the mark
 * @point: which of its points
 * @out_x: (out): the point's x, in the picture's pixels
 * @out_y: (out): the point's y
 *
 * Since: 0.91.0
 */
void clawt_point_markup_get_point(ClawtPointMarkup *self,
                                  guint             index,
                                  guint             point,
                                  gdouble          *out_x,
                                  gdouble          *out_y);

/**
 * clawt_point_markup_find:
 * @self: a #ClawtPointMarkup
 * @kind: a kind of mark
 *
 * Returns: the index of the first mark of @kind, or -1
 *
 * Since: 0.91.0
 */
gint clawt_point_markup_find(ClawtPointMarkup   *self,
                             ClawtPointMarkKind  kind);

/**
 * clawt_point_markup_hit:
 * @self: a #ClawtPointMarkup
 * @x: a point in the picture's pixels
 * @y: its y
 * @slop: how far from a mark's line still counts, in the picture's
 *   pixels (a client passes a few screen pixels converted to these)
 *
 * Which mark a press at (@x, @y) is on: the newest whose drawn line is
 * within @slop, the inside of the pointer ring counting too, so it can
 * be picked up by its middle.
 *
 * Returns: the mark's index, or -1
 *
 * Since: 0.91.0
 */
gint clawt_point_markup_hit(ClawtPointMarkup *self,
                            gdouble           x,
                            gdouble           y,
                            gdouble           slop);

/**
 * clawt_point_markup_render:
 * @self: a #ClawtPointMarkup
 * @rgba: the picture, 8-bit RGBA, rows packed
 * @width: its width
 * @height: its height
 *
 * Draws every mark onto a copy of the picture, antialiased, each with a
 * dark edge so it reads on a light background and a dark one alike.
 * The one renderer: the bubbles' preview and the picture that is sent
 * are both made here.
 *
 * Returns: (transfer full): the marked picture, the same size and
 *   format as @rgba
 *
 * Since: 0.91.0
 */
GBytes *clawt_point_markup_render(ClawtPointMarkup *self,
                                  GBytes           *rgba,
                                  gint              width,
                                  gint              height);

/**
 * clawt_point_markup_describe:
 * @self: a #ClawtPointMarkup
 *
 * What the marks are, for the agent: "a ring marks where the pointer
 * was" when the capture's ring is there, and "the user drew 2 arrows
 * and a box on it" for theirs, joined with "; ".
 *
 * Returns: (transfer full) (nullable): the line, or %NULL when there
 *   are no marks
 *
 * Since: 0.91.0
 */
gchar *clawt_point_markup_describe(ClawtPointMarkup *self);

/**
 * clawt_point_markup_hint:
 * @self: (nullable): a #ClawtPointMarkup, or %NULL for none
 *
 * The line both bubbles show under the picture, saying what the marks
 * on it mean to the person who will send it: "The red ring is where you
 * pointed", "The red ring is where you put it", "Your marks show what
 * you mean", or how to add some when there are none.  One rule, so the
 * two clients cannot word it differently.
 *
 * Returns: (transfer full): the line
 *
 * Since: 0.91.0
 */
gchar *clawt_point_markup_hint(ClawtPointMarkup *self);

/**
 * clawt_point_markup_to_json:
 * @self: a #ClawtPointMarkup
 *
 * The marks as a JSON array of `{kind, color, points}` objects, `color`
 * a "#rrggbbaa" string and `points` a flat array of numbers (x, y, x,
 * y, ...).
 *
 * Returns: (transfer full): the array
 *
 * Since: 0.91.0
 */
JsonNode *clawt_point_markup_to_json(ClawtPointMarkup *self);

/**
 * clawt_point_markup_new_from_json:
 * @node: a JSON array as clawt_point_markup_to_json() writes it
 * @error: return location for a #GError
 *
 * Reads marks back.  An unknown kind, a colour that is not "#rrggbbaa",
 * an odd number of coordinates, a mark with no points, a coordinate
 * that is not a finite number, or more marks or points than the limits
 * is an error: nothing is half-read.
 *
 * Returns: (transfer full) (nullable): the markup, or %NULL with
 *   @error set
 *
 * Since: 0.91.0
 */
ClawtPointMarkup *clawt_point_markup_new_from_json(JsonNode  *node,
                                                   GError   **error);

/**
 * clawt_point_markup_color_count:
 *
 * The colours a client offers for marks.  Walk them with
 * clawt_point_markup_color_nth() rather than writing a list of your own.
 *
 * Returns: how many there are
 *
 * Since: 0.91.0
 */
guint clawt_point_markup_color_count(void);

/**
 * clawt_point_markup_color_nth:
 * @n: which colour, from 0
 * @out_name: (out) (optional) (transfer none): its name ("red")
 *
 * The first colour is the pointer ring's and the default for new marks.
 *
 * Returns: the colour, 0xRRGGBBAA, or 0 when @n is out of range
 *
 * Since: 0.91.0
 */
guint32 clawt_point_markup_color_nth(guint n, const gchar **out_name);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtPointMarkup, clawt_point_markup_unref)

G_END_DECLS

#endif /* CLAWT_POINT_MARKUP_H */
