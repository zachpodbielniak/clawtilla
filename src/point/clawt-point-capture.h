/*
 * clawt-point-capture.h - Point and Chat: seeing what was pointed at
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A capture turns "the user pressed the key" into a ClawtPointContext,
 * through one of three backends behind one interface (docs/point.org):
 *
 *  - gowl: its IPC socket names the exact window under the pointer,
 *    takes its picture and reads its field's selection;
 *  - portal: the accessibility bus says which application is focused
 *    and what is selected in it, and the ScreenCast portal gives one
 *    frame with the pointer's position;
 *  - pick: the Screenshot portal's interactive mode, a region the user
 *    selects.
 *
 * Every backend works in two halves with the privacy gate between them:
 * identify() learns which window it is (cheap, reads nothing of its
 * contents), clawt_point_settings_denies() decides, and only then does
 * capture() read pixels or text.  A denied window is never read.
 *
 * Nothing here runs on the caller's main loop: clawt_point_capture_async()
 * runs both halves on a worker thread, where each backend makes its own
 * D-Bus connection and main context, and only the result comes back.
 */

#ifndef CLAWT_POINT_CAPTURE_H
#define CLAWT_POINT_CAPTURE_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"
#include "point/clawt-point.h"
#include "point/clawt-point-settings.h"

G_BEGIN_DECLS

/**
 * CLAWT_POINT_CAPTURE_TIMEOUT_MS:
 * The longest one capture may take, the user's own portal dialog
 * excepted (a first ScreenCast approval, an interactive pick).  A
 * compositor or an accessibility tree that does not answer in this
 * long is reported, not waited on.
 */
#define CLAWT_POINT_CAPTURE_TIMEOUT_MS (5000)

/**
 * ClawtPointBackendVTable:
 * @kind: which backend this is; recorded on the context
 * @identify: on the worker thread: fill the context's app id, title,
 *   focused-only flag and pointer, reading nothing of the window's
 *   contents.  It may leave per-capture state in `*state` (the window
 *   it found), so capture() reads exactly the window the gate passed.
 *   %FALSE with @error set ends the capture
 * @capture: on the worker thread, after the privacy gate passed: fill
 *   the target, text and (when @want_image) the cropped picture
 * @free_state: (nullable): frees what identify() left in `*state`
 * @free: (nullable): frees the backend's data
 *
 * One capture backend.  The three built-in ones are chosen by
 * clawt_point_capture_async(); clawt_point_capture_with_async() takes
 * any, which is how the tests drive the driver and how an embedder
 * (cmacs) can supply its own.
 *
 * Since: 0.90.0
 */
typedef struct {
    ClawtPointBackend kind;
    gboolean (*identify)(gpointer             data,
                         gpointer            *state,
                         ClawtPointContext   *context,
                         ClawtPointSettings  *settings,
                         GCancellable        *cancellable,
                         GError             **error);
    gboolean (*capture)(gpointer             data,
                        gpointer             state,
                        ClawtPointContext   *context,
                        ClawtPointSettings  *settings,
                        gboolean             want_image,
                        GCancellable        *cancellable,
                        GError             **error);
    void     (*free_state)(gpointer state);
    void     (*free)(gpointer data);
} ClawtPointBackendVTable;

/**
 * clawt_point_capture_async:
 * @settings: the settings; copied, so a change while this runs reaches
 *   the next capture only
 * @cancellable: (nullable): cancels it
 * @callback: called on the caller's thread-default main context
 * @user_data: for @callback
 *
 * Captures what is under the pointer now, with the backend the settings
 * name -- for `auto`, gowl when its socket answers, else the portals.
 * Runs on a worker thread; the caller's loop only dispatches @callback.
 */
void clawt_point_capture_async(ClawtPointSettings  *settings,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data);

/**
 * clawt_point_capture_with_async:
 * @vtable: the backend
 * @data: (transfer full) (nullable): the backend's data, freed with
 *   @vtable's free
 * @settings: as for clawt_point_capture_async()
 * @cancellable: (nullable): cancels it
 * @callback: called on the caller's thread-default main context
 * @user_data: for @callback
 *
 * clawt_point_capture_async() with a backend of the caller's.
 */
void clawt_point_capture_with_async(const ClawtPointBackendVTable *vtable,
                                    gpointer                       data,
                                    ClawtPointSettings            *settings,
                                    GCancellable                  *cancellable,
                                    GAsyncReadyCallback            callback,
                                    gpointer                       user_data);

/**
 * clawt_point_capture_finish:
 * @result: the result given to the callback
 * @error: return location for a #GError: %CLAWT_ERROR_PERMISSION_DENIED
 *   for a window on the deny list (its message names the pattern),
 *   %CLAWT_ERROR_NOT_SUPPORTED when no backend can run here
 *
 * Returns: (transfer full) (nullable): what was pointed at
 */
ClawtPointContext *clawt_point_capture_finish(GAsyncResult  *result,
                                              GError       **error);

/**
 * clawt_point_choose_backend:
 * @settings: the settings
 *
 * Which backend clawt_point_capture_async() uses: the settings' choice,
 * or for `auto` gowl when a gowl socket answers `gowl.version` and the
 * portals otherwise.  Blocks for at most a short socket timeout, so it
 * is for a worker thread (and the tests).
 *
 * Returns: a backend, never %CLAWT_POINT_BACKEND_NONE
 */
ClawtPointBackend clawt_point_choose_backend(ClawtPointSettings *settings);

/**
 * clawt_point_gowl_socket_path:
 *
 * Where gowl listens: $GOWL_SOCKET, else $XDG_RUNTIME_DIR/gowl.sock --
 * the same as gowl-msg, so cmacs --gowl and standalone gowl are both
 * found.
 *
 * Returns: (transfer full): the path
 */
gchar *clawt_point_gowl_socket_path(void);

/**
 * clawt_point_gowl_backend:
 *
 * The gowl backend: pointer.get and window.get name the exact window,
 * window.screenshot takes its picture, window.selection reads its
 * field (gowl 0.7.1; an older gowl is noted, not an error).
 *
 * Returns: (transfer none): its vtable; data is a socket path
 *   (`gchar *`, freed with g_free), %NULL for the default
 */
const ClawtPointBackendVTable *clawt_point_gowl_backend(void);

/**
 * CLAWT_POINT_KEEP_ON_TOP_WAIT_MS:
 * How long clawt_point_gowl_keep_on_top_async() looks for the bubble's
 * window to appear in gowl's list: a window is listed once it maps,
 * which is a frame or two after it is presented, and a little longer on
 * a loaded machine.
 */
#define CLAWT_POINT_KEEP_ON_TOP_WAIT_MS 3000

/**
 * clawt_point_gowl_keep_on_top_async:
 * @socket_path: (nullable): gowl's socket, or %NULL for
 *   clawt_point_gowl_socket_path()
 * @title: the bubble window's exact title
 * @width: the size to float it at, in layout pixels
 * @height: the height to float it at
 * @cancellable: (nullable): stops the wait
 * @callback: called on the caller's thread-default context
 * @user_data: for @callback
 *
 * Under gowl or cmacs --gowl: makes the Point and Chat bubble a floating
 * window that stays on top.  It finds this process's own window with
 * @title (`windows.list mine=true`, waiting up to
 * %CLAWT_POINT_KEEP_ON_TOP_WAIT_MS for it to map), floats and centres it
 * at @width x @height (`window.center`), keeps it above every other
 * floating window (`window.set_above`, gowl 0.8.0) and pins it to every
 * tag (`window.set_sticky`) -- so focusing another application, on this
 * tag or by switching to another, cannot cover or hide it.  Focus is
 * not moved.
 *
 * All of it on a worker thread: the socket is blocking, and a client's
 * loop must not wait on another program.  A gowl too old for
 * `window.set_above` still floats and pins the window and finishes
 * successfully, logging that it cannot keep it on top.
 */
void clawt_point_gowl_keep_on_top_async(const gchar         *socket_path,
                                        const gchar         *title,
                                        gint                 width,
                                        gint                 height,
                                        GCancellable        *cancellable,
                                        GAsyncReadyCallback  callback,
                                        gpointer             user_data);

/**
 * clawt_point_gowl_keep_on_top_finish:
 * @result: the result
 * @error: return location for a #GError
 *
 * %CLAWT_ERROR_NOT_CONNECTED when no gowl answers -- the ordinary case
 * on any other desktop, and not worth reporting -- and
 * %CLAWT_ERROR_NOT_FOUND when the window never appeared.
 *
 * Returns: %TRUE when the window floats on top
 */
gboolean clawt_point_gowl_keep_on_top_finish(GAsyncResult  *result,
                                             GError       **error);

/**
 * clawt_point_portal_backend:
 *
 * The portal backend: the accessibility bus for the focused
 * application, its window and its selection, and the ScreenCast portal
 * for a frame and the pointer (with libpipewire; without it, the
 * picture is left out and a note says why).
 *
 * Returns: (transfer none): its vtable; data unused (%NULL)
 */
const ClawtPointBackendVTable *clawt_point_portal_backend(void);

/**
 * clawt_point_pick_backend:
 *
 * The pick backend: the Screenshot portal's interactive mode -- the
 * user selects a region, nothing else is known.
 *
 * Returns: (transfer none): its vtable; data unused (%NULL)
 */
const ClawtPointBackendVTable *clawt_point_pick_backend(void);

/**
 * clawt_point_crop_rect:
 * @image_width: the picture's width
 * @image_height: its height
 * @center_x: the point to centre on, in the picture's pixels
 * @center_y: likewise
 * @want_width: the crop's width
 * @want_height: its height
 * @out_x: (out): the crop's left edge
 * @out_y: (out): its top edge
 * @out_width: (out): its width: @want_width, or the picture's when that
 *   is smaller
 * @out_height: (out): its height, likewise
 *
 * A crop of the size asked for, centred on the point and moved -- not
 * shrunk -- to lie inside the picture, so a point near an edge still
 * gets a full-sized crop and never one reaching outside (into a
 * neighbouring window, when the picture is a window's).
 */
void clawt_point_crop_rect(gint  image_width,
                           gint  image_height,
                           gint  center_x,
                           gint  center_y,
                           gint  want_width,
                           gint  want_height,
                           gint *out_x,
                           gint *out_y,
                           gint *out_width,
                           gint *out_height);

/**
 * clawt_point_mark_pointer:
 * @context: a context whose picture was just set
 * @width: the picture's width
 * @height: its height
 * @x: the pointer in the picture's pixels
 * @y: likewise
 *
 * Puts the ring where the pointer was (a #ClawtPointMarkup with one
 * %CLAWT_POINT_MARK_POINTER mark, in the first colour), replacing any
 * markup the context had.  Nothing is marked when the point is not on
 * the picture: a ring at the edge for a pointer that was elsewhere
 * would point at the wrong thing with confidence.  Both live backends
 * call it after cropping, so the agent always sees which part of the
 * crop was meant.
 *
 * Since: 0.91.0
 */
void clawt_point_mark_pointer(ClawtPointContext *context,
                              gint               width,
                              gint               height,
                              gdouble            x,
                              gdouble            y);

/**
 * clawt_point_image_crop:
 * @rgba: tightly packed RGBA pixels, @width * 4 bytes a row
 * @width: the picture's width
 * @height: its height
 * @x: the crop's left edge, inside the picture
 * @y: its top edge
 * @crop_width: its width, so that @x + @crop_width <= @width
 * @crop_height: its height, likewise
 *
 * Returns: (transfer full): the crop's pixels, tightly packed
 */
GBytes *clawt_point_image_crop(GBytes *rgba,
                               gint    width,
                               gint    height,
                               gint    x,
                               gint    y,
                               gint    crop_width,
                               gint    crop_height);

/**
 * clawt_point_image_encode_png:
 * @rgba: tightly packed RGBA pixels
 * @width: the width
 * @height: the height
 * @error: return location for a #GError
 *
 * PNG-encodes pixels through GStreamer's pngenc, on the calling thread.
 * For a worker: it blocks until the encoder is done.
 *
 * Returns: (transfer full) (nullable): the PNG, or %NULL with @error set
 */
GBytes *clawt_point_image_encode_png(GBytes   *rgba,
                                     gint      width,
                                     gint      height,
                                     GError  **error);

/**
 * CLAWT_POINT_FIT_LONGEST:
 *
 * The longest side, in pixels, of a picture of a whole window or screen
 * (remote view's `view_screenshot`): enough to read text, small enough
 * to cross IPC and a model's context.
 */
#define CLAWT_POINT_FIT_LONGEST (1600)

/**
 * clawt_point_image_encode_png_fit:
 * @rgba: RGBA pixels, @width x @height
 * @width: the width
 * @height: the height
 * @longest: the longest side the picture may have
 * @out_width: (out) (optional): the picture's width
 * @out_height: (out) (optional): the picture's height
 * @error: return location for a #GError
 *
 * clawt_point_image_encode_png(), scaled down (never up) so neither side
 * is longer than @longest.  Blocking: call it on a worker thread.
 *
 * Returns: (transfer full) (nullable): the PNG
 *
 * Since: 0.93.0
 */
GBytes *clawt_point_image_encode_png_fit(GBytes   *rgba,
                                         gint      width,
                                         gint      height,
                                         gint      longest,
                                         gint     *out_width,
                                         gint     *out_height,
                                         GError  **error);

/**
 * clawt_point_image_decode_png:
 * @png: a PNG file's bytes
 * @out_width: (out): its width
 * @out_height: (out): its height
 * @error: return location for a #GError
 *
 * Decodes a PNG to tightly packed RGBA through GStreamer's pngdec, on
 * the calling thread.
 *
 * Returns: (transfer full) (nullable): the pixels, or %NULL with @error
 *   set
 */
GBytes *clawt_point_image_decode_png(GBytes   *png,
                                     gint     *out_width,
                                     gint     *out_height,
                                     GError  **error);


/**
 * clawt_point_gowl_list_windows:
 * @socket_path: (nullable): gowl's IPC socket, or %NULL for
 *   clawt_point_gowl_socket_path()
 * @settings: for the deny list
 * @error: return location for a #GError
 *
 * Every window gowl knows and each monitor's tags, with a denied
 * window's name and title withheld (`private: true`).  Blocking.
 *
 * Returns: (transfer full) (nullable): `{backend, windows, monitors}`
 *
 * Since: 0.93.0
 */
JsonNode *clawt_point_gowl_list_windows(const gchar         *socket_path,
                                        ClawtPointSettings  *settings,
                                        GError             **error);

/**
 * clawt_point_list_windows_async:
 * @settings: the settings: the backend and the deny list
 * @cancellable: (nullable): cancels it
 * @callback: called on the caller's thread-default main context
 * @user_data: for @callback
 *
 * The open windows, on a worker thread: exact under gowl; under the
 * portals, the focused window alone and a note saying why.
 *
 * Since: 0.93.0
 */
void clawt_point_list_windows_async(ClawtPointSettings  *settings,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data);

/**
 * clawt_point_list_windows_finish:
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): `{backend, windows, ...}`
 *
 * Since: 0.93.0
 */
JsonNode *clawt_point_list_windows_finish(GAsyncResult  *result,
                                          GError       **error);

G_END_DECLS

#endif /* CLAWT_POINT_CAPTURE_H */
