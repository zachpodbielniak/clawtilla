/*
 * clawt-zoom.h - App-wide zoom steps, shared by the GTK and lrg clients
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One table, one clamp, one scroll accumulator.  Both graphical clients
 * that draw their own zoom link this file.  It is not part of libclawt:
 * the introspection scanner treats an unregistered record in the library
 * as an error, and a zoom level is a client concern, not a daemon one.
 * The web client does not link it; the browser already zooms.
 */

#pragma once

#include <gio/gio.h>
#include <glib.h>

G_BEGIN_DECLS

/**
 * ClawtZoom:
 *
 * The current step, the fractional notch not yet spent, and a debounced
 * write of that step.  Plain memory: no display, no widget.
 */
typedef struct _ClawtZoom ClawtZoom;

/**
 * clawt_zoom_new:
 *
 * A zoom level at 100%, saved to clawt_zoom_default_path() 500 ms after
 * the last clawt_zoom_save_soon().
 *
 * Returns: (transfer full): a new zoom level
 */
ClawtZoom *clawt_zoom_new(void);

/**
 * clawt_zoom_free:
 * @self: (nullable): a zoom level
 *
 * Drops @self.  A write already handed to a worker is left to finish;
 * this does not wait for it, because the caller may be the main loop.
 */
void clawt_zoom_free(ClawtZoom *self);

/**
 * clawt_zoom_get_percent:
 * @self: a zoom level
 *
 * Returns: the current step, as a percent (50 .. 300)
 */
gint clawt_zoom_get_percent(ClawtZoom *self);

/**
 * clawt_zoom_get_factor:
 * @self: a zoom level
 *
 * Returns: the current step as a multiplier (1.0 at 100%)
 */
gdouble clawt_zoom_get_factor(ClawtZoom *self);

/**
 * clawt_zoom_get_index:
 * @self: a zoom level
 *
 * Returns: the index of the current step in clawt_zoom_step_percent()
 */
gint clawt_zoom_get_index(ClawtZoom *self);

/**
 * clawt_zoom_n_steps:
 *
 * Returns: how many steps the table has
 */
guint clawt_zoom_n_steps(void);

/**
 * clawt_zoom_step_percent:
 * @index: a step index
 *
 * Returns: that step's percent, or 0 if @index is past the table
 */
gint clawt_zoom_step_percent(guint index);

/**
 * clawt_zoom_zoom_in:
 * @self: a zoom level
 *
 * Moves up one step.  At the top step the level stays put and nothing
 * is logged.
 *
 * Returns: the percent after the move
 */
gint clawt_zoom_zoom_in(ClawtZoom *self);

/**
 * clawt_zoom_zoom_out:
 * @self: a zoom level
 *
 * Moves down one step.  At the bottom step the level stays put and
 * nothing is logged.
 *
 * Returns: the percent after the move
 */
gint clawt_zoom_zoom_out(ClawtZoom *self);

/**
 * clawt_zoom_reset:
 * @self: a zoom level
 *
 * Returns to 100%.
 *
 * Returns: 100
 */
gint clawt_zoom_reset(ClawtZoom *self);

/**
 * clawt_zoom_scroll:
 * @self: a zoom level
 * @delta: notch fraction this event; positive zooms in
 *
 * Adds @delta to a running sum.  Each time the sum reaches a whole
 * notch (1.0, in either direction) the level moves one step and that
 * notch is spent, including at the ends of the table so a held gesture
 * cannot bank notches and spend them all when the level comes back.
 * A fraction too small to be a thousandth of a notch is dropped.
 *
 * Returns: how many whole notches this call spent
 */
gint clawt_zoom_scroll(ClawtZoom *self, gdouble delta);

/**
 * clawt_zoom_set_percent:
 * @self: a zoom level
 * @percent: a percent, snapped to the nearest step
 *
 * Snaps @percent onto the table.  A tie keeps the lower step.
 */
void clawt_zoom_set_percent(ClawtZoom *self, gint percent);

/**
 * clawt_zoom_set_index:
 * @self: a zoom level
 * @index: a step index, clamped into the table
 */
void clawt_zoom_set_index(ClawtZoom *self, guint index);

/**
 * clawt_zoom_default_path:
 *
 * Returns: (transfer full): `$XDG_CONFIG_HOME/clawtilla/ui-zoom.yaml`
 */
gchar *clawt_zoom_default_path(void);

/**
 * clawt_zoom_set_path:
 * @self: a zoom level
 * @path: (nullable): file the next save and load use; %NULL restores
 *   the default
 */
void clawt_zoom_set_path(ClawtZoom *self, const gchar *path);

/**
 * clawt_zoom_set_save_delay:
 * @self: a zoom level
 * @delay_ms: how long after the last change to wait before writing
 */
void clawt_zoom_set_save_delay(ClawtZoom *self, guint delay_ms);

/**
 * clawt_zoom_save_soon:
 * @self: a zoom level
 *
 * Arms a single write of the current percent.  Calling it again before
 * the delay elapses postpones that write, so a burst becomes one write,
 * done on a worker thread rather than on the caller.
 */
void clawt_zoom_save_soon(ClawtZoom *self);

/**
 * clawt_zoom_load_async:
 * @self: a zoom level
 * @callback: (scope async) (nullable): called on the main context with
 *   the percent that was on disk
 * @user_data: for @callback
 *
 * Reads the file on a worker.  A missing file is 100%, not an error.
 * This does not change @self; the caller applies clawt_zoom_load_finish().
 */
void clawt_zoom_load_async(ClawtZoom *self, GAsyncReadyCallback callback,
                           gpointer user_data);

/**
 * clawt_zoom_load_finish:
 * @result: the result passed to the callback
 * @error: (nullable): a read that failed for a reason other than a
 *   missing file
 *
 * Returns: the percent on disk, snapped by the caller, or -1 on error
 */
gint clawt_zoom_load_finish(GAsyncResult *result, GError **error);

/**
 * clawt_zoom_worker_active:
 * @self: a zoom level
 *
 * Returns: 1 while a save worker is inside its write, else 0
 */
gint clawt_zoom_worker_active(ClawtZoom *self);

/**
 * clawt_zoom_writes_started:
 * @self: a zoom level
 *
 * Returns: how many save workers have started since @self was created
 */
gint clawt_zoom_writes_started(ClawtZoom *self);

G_END_DECLS
