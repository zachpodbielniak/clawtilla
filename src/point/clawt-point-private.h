/*
 * clawt-point-private.h - Point and Chat: the pieces under the backends
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not installed and not in <clawtilla.h>: the accessibility-bus reader,
 * the PipeWire frame grab and the portal request helper the portal and
 * pick backends are made of.  Declared here so the tests can drive each
 * against a fake (a private bus with a fake accessibility tree; mutter's
 * own ScreenCast for the frame) without a desktop's dialogs.
 */

#ifndef CLAWT_POINT_PRIVATE_H
#define CLAWT_POINT_PRIVATE_H

#include <gio/gio.h>

G_BEGIN_DECLS

/* ── The accessibility bus (clawt-point-atspi.c) ─────────────────────── */

/*
 * What the accessibility bus says about the focused window: its
 * application's name, the active window's title, and -- when asked for
 * the text -- the focused element's selection, whether it is a text
 * field at all, and the name of the element under the pointer.
 */
typedef struct {
    gchar    *app_name;
    gchar    *window_title;
    gchar    *selected_text;
    gboolean  focused_is_text;
    gchar    *element_text;
    gchar    *element_role;
    gchar    *note;           /* one sentence on what was not read */
} ClawtPointAtspiFocus;

void clawt_point_atspi_focus_clear(ClawtPointAtspiFocus *focus);

/*
 * The accessibility bus, from the session bus's org.a11y.Bus, as a
 * connection bound to the calling thread's default context.  NULL with
 * @error set when the desktop runs none.
 */
GDBusConnection *clawt_point_atspi_open(GDBusConnection  *session,
                                        GCancellable     *cancellable,
                                        GError          **error);

/*
 * The active window and its application, walking the registry's
 * applications on @a11y (the registry at @registry, normally
 * org.a11y.atspi.Registry).  With @read_text, also the focused
 * element's selection and, given a pointer in screen coordinates, the
 * element under it.  Bounded: at most a few hundred nodes and
 * CLAWT_POINT_CAPTURE_TIMEOUT_MS, whichever ends first; what was cut
 * short is in ->note.  FALSE with @error when no window is active.
 */
gboolean clawt_point_atspi_focus(GDBusConnection       *a11y,
                                 const gchar           *registry,
                                 gboolean               read_text,
                                 gboolean               have_pointer,
                                 gint                   pointer_x,
                                 gint                   pointer_y,
                                 ClawtPointAtspiFocus  *out,
                                 GCancellable          *cancellable,
                                 GError               **error);

/* ── One PipeWire frame (clawt-point-pipewire.c) ─────────────────────── */

/*
 * One frame of PipeWire node @node, as tightly packed RGBA, and the
 * cursor's position in it when the stream carries cursor metadata.
 * @fd is a PipeWire remote from the ScreenCast portal (taken: closed
 * here), or -1 for the user's default PipeWire.  Waits a few frames for
 * cursor metadata before taking a frame without.  @settle_ms, when not
 * 0, keeps taking frames for that long after the first and returns the
 * newest: the first frame after a ScreenCast dialog still shows the
 * dialog closing, and a compositor sends a fresh frame once its area is
 * redrawn.  FALSE with @error
 * when this build has no libpipewire (CLAWT_ERROR_NOT_SUPPORTED).
 */
gboolean clawt_point_pipewire_grab(gint          fd,
                                   guint32       node,
                                   guint         settle_ms,
                                   GBytes      **out_rgba,
                                   gint         *out_width,
                                   gint         *out_height,
                                   gboolean     *out_has_cursor,
                                   gint         *out_cursor_x,
                                   gint         *out_cursor_y,
                                   GError      **error);

/* Whether this build can grab a PipeWire frame. */
gboolean clawt_point_pipewire_available(void);

/* ── Portal requests (clawt-point-portal.c) ──────────────────────────── */

/*
 * A portal call on @bus whose answer is a Request object's Response
 * signal: subscribes to the request path made from @bus's unique name
 * and @handle_token before calling, then iterates the calling thread's
 * default context until the response arrives or @timeout_ms passes.
 * @parameters must carry `handle_token` = @handle_token in its options.
 * Returns the response's results (a{sv}); a response other than 0
 * (cancelled by the user, refused) is CLAWT_ERROR_PERMISSION_DENIED.
 */
GVariant *clawt_point_portal_request(GDBusConnection  *bus,
                                     const gchar      *interface,
                                     const gchar      *method,
                                     GVariant         *parameters,
                                     const gchar      *handle_token,
                                     guint             timeout_ms,
                                     GCancellable     *cancellable,
                                     GError          **error);

/* A fresh handle token: "clawt_" and random hex. */
gchar *clawt_point_portal_token(void);

/*
 * The ScreenCast restore token's file, so the portal's one approval is
 * kept: $XDG_STATE_HOME/clawtilla/point-screencast.token.
 */
gchar *clawt_point_portal_token_path(void);

G_END_DECLS

#endif /* CLAWT_POINT_PRIVATE_H */
