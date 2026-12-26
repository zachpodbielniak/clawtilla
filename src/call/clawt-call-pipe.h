/*
 * clawt-call-pipe.h - A call's media, past the daemon and not through it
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

G_BEGIN_DECLS

/**
 * ClawtCallPipe:
 *
 * Carries bytes between a caller's connection and the call's helper, each
 * way on a thread of its own.  The daemon's loop never waits for either
 * end, so a caller with a slow network holds up nobody but themselves, and
 * a busy daemon does not make the sound stutter.
 *
 * Since: 0.107.0
 */
typedef struct _ClawtCallPipe ClawtCallPipe;

/**
 * clawt_call_pipe_new: (skip)
 * @caller: the caller's connection, or the TLS layer over it
 * @caller_socket: the connection itself
 * @helper: the helper's connection
 * @first: (nullable): what the caller is told before anything else
 *
 * Starts to carry.  The pipe ends when the helper's side does, after
 * everything the helper said has been handed on; a caller who goes away is
 * the end of what the helper reads.
 *
 * Returns: (transfer full): a running pipe
 *
 * Since: 0.107.0
 */
ClawtCallPipe *clawt_call_pipe_new(GIOStream         *caller,
                                   GSocketConnection *caller_socket,
                                   GSocketConnection *helper,
                                   const gchar       *first);

/**
 * clawt_call_pipe_free: (skip)
 * @self: (nullable) (transfer full): a pipe
 *
 * Stops it, whoever is still speaking, and closes both ends.
 *
 * Since: 0.107.0
 */
void clawt_call_pipe_free(ClawtCallPipe *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtCallPipe, clawt_call_pipe_free)

G_END_DECLS
