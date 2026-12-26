/*
 * clawt-call-source.h - The caller's camera or screen, as pictures
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

#include "call/clawt-call-media.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_CALL_SOURCE (clawt_call_source_get_type())
G_DECLARE_FINAL_TYPE(ClawtCallSource, clawt_call_source, CLAWT, CALL_SOURCE,
                     GObject)

/**
 * clawt_call_source_new:
 * @from: the camera or the screen
 * @input: (nullable): what to open, as GStreamer describes it; %NULL for
 *   the desktop's camera, or for a screen the person picks
 *
 * What a client shows an agent on a call: a JPEG a second at most, and
 * only while it is started.  Runs on the thread-default context it is made
 * under.
 *
 * Returns: (transfer full): a source that is off
 *
 * Since: 0.108.0
 */
ClawtCallSource *clawt_call_source_new(ClawtCallPicture  from,
                                       const gchar      *input);

/**
 * clawt_call_source_start_async:
 * @self: a source that is off, and has never been on
 * @parent_window: (nullable): the window the desktop's picker belongs to,
 *   as the portals write it (`wayland:HANDLE`, `x11:XID`)
 * @cancellable: (nullable): stops waiting; the picker is taken down
 * @callback: called when it is on, or is not going to be
 * @user_data: for @callback
 *
 * Opens it.  For the screen the desktop asks the person which one, every
 * time: no answer is kept.
 *
 * Since: 0.108.0
 */
void clawt_call_source_start_async(ClawtCallSource     *self,
                                   const gchar         *parent_window,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data);

/**
 * clawt_call_source_start_finish:
 * @self: a source
 * @result: from the callback
 * @error: return location for a #GError; %G_IO_ERROR_CANCELLED when the
 *   person picked nothing
 *
 * Returns: whether it is on
 *
 * Since: 0.108.0
 */
gboolean clawt_call_source_start_finish(ClawtCallSource  *self,
                                        GAsyncResult     *result,
                                        GError          **error);

/**
 * clawt_call_source_stop:
 * @self: a source
 *
 * Closes the camera, or tells the desktop the screen is no longer shared.
 * No picture comes after it.  A second time does nothing.
 *
 * Since: 0.108.0
 */
void clawt_call_source_stop(ClawtCallSource *self);

/**
 * clawt_call_source_get_from:
 * @self: a source
 *
 * Returns: the camera or the screen
 *
 * Since: 0.108.0
 */
ClawtCallPicture clawt_call_source_get_from(ClawtCallSource *self);

G_END_DECLS
