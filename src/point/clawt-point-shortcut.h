/*
 * clawt-point-shortcut.h - Point and Chat's key, through the portal
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The first of the two ways the Point and Chat key reaches a client
 * (docs/point.org, "The key"): the GlobalShortcuts portal, which GNOME
 * 48 and later, KDE and Hyprland implement.  A client binds one
 * shortcut, `point`, at start; the desktop may show its own approval
 * dialog the first time; every press then arrives as ::activated.
 * Where the portal is missing or refuses, the client falls back to an
 * ordinary desktop shortcut that runs `clawtilla point`.
 *
 * Shared by clawtilla-gtk and clawtilla-lrg.  Plain GDBus, all of it
 * asynchronous on the caller's main context: nothing here waits, and
 * nothing iterates a loop, because a client's loop is the one it would
 * be iterating.
 */

#ifndef CLAWT_POINT_SHORTCUT_H
#define CLAWT_POINT_SHORTCUT_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * CLAWT_POINT_SHORTCUT_ID:
 * The id of the one shortcut Point and Chat binds.
 */
#define CLAWT_POINT_SHORTCUT_ID "point"

/**
 * CLAWT_POINT_SHORTCUT_TRIGGER:
 * The trigger Point and Chat asks for, in the XDG shortcuts
 * specification's spelling: Super+Ctrl+period.  The desktop may give
 * another; ask clawt_point_shortcut_bind_finish() which.
 */
#define CLAWT_POINT_SHORTCUT_TRIGGER "LOGO+CTRL+period"

#define CLAWT_TYPE_POINT_SHORTCUT (clawt_point_shortcut_get_type())

/**
 * ClawtPointShortcut:
 *
 * One GlobalShortcuts portal session holding the Point and Chat key.
 * Emits ::activated on the main context it was bound from.
 *
 * Since: 0.90.0
 */
G_DECLARE_FINAL_TYPE(ClawtPointShortcut, clawt_point_shortcut,
                     CLAWT, POINT_SHORTCUT, GObject)

/**
 * clawt_point_shortcut_new:
 *
 * Returns: (transfer full): an unbound shortcut
 */
ClawtPointShortcut *clawt_point_shortcut_new(void);

/**
 * clawt_point_shortcut_bind_async:
 * @self: a #ClawtPointShortcut
 * @connection: (nullable): the session bus; %NULL gets it
 * @description: what the desktop shows the person beside the key
 * @cancellable: (nullable): cancels it
 * @callback: called on the caller's thread-default main context
 * @user_data: for @callback
 *
 * Creates the portal session and binds `point` to
 * %CLAWT_POINT_SHORTCUT_TRIGGER.  Bind once per client run.
 */
void clawt_point_shortcut_bind_async(ClawtPointShortcut  *self,
                                     GDBusConnection     *connection,
                                     const gchar         *description,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data);

/**
 * clawt_point_shortcut_bind_finish:
 * @self: a #ClawtPointShortcut
 * @result: the result
 * @out_trigger: (out) (optional) (transfer full) (nullable): the key as
 *   the desktop describes it ("Super+Ctrl+."), when it says
 * @error: return location for a #GError: %CLAWT_ERROR_NOT_SUPPORTED
 *   when the desktop has no GlobalShortcuts portal,
 *   %CLAWT_ERROR_PERMISSION_DENIED when the person or the desktop
 *   refused it -- both meaning "offer the desktop-shortcut fallback"
 *
 * Returns: %TRUE when the key is bound
 */
gboolean clawt_point_shortcut_bind_finish(ClawtPointShortcut  *self,
                                          GAsyncResult        *result,
                                          gchar              **out_trigger,
                                          GError             **error);

/**
 * clawt_point_shortcut_is_bound:
 * @self: a #ClawtPointShortcut
 *
 * Returns: whether the portal holds the key for this client now
 */
gboolean clawt_point_shortcut_is_bound(ClawtPointShortcut *self);

G_END_DECLS

#endif /* CLAWT_POINT_SHORTCUT_H */
