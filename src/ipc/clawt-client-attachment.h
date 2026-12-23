/*
 * clawt-client-attachment.h - A file of any allowed size over the daemon's socket
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_CLIENT_ATTACHMENT_H
#define CLAWT_CLIENT_ATTACHMENT_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "ipc/clawt-client.h"
#include "ipc/clawt-ipc-proto.h"

G_BEGIN_DECLS

/**
 * CLAWT_ATTACHMENT_FRAME_BYTES:
 *
 * The most of a file one frame carries: what is left of
 * %CLAWT_IPC_MAX_FRAME_BYTES once base64 has added its third, with
 * 64 KiB kept for the file's name and the frame around it.
 *
 * A file up to this size goes in one `attachment.put`, as it always did,
 * so a daemon older than 0.101.0 still takes it.
 *
 * Since: 0.101.0
 */
#define CLAWT_ATTACHMENT_FRAME_BYTES \
    ((CLAWT_IPC_MAX_FRAME_BYTES - 64 * 1024) / 4 * 3)

/**
 * CLAWT_ATTACHMENT_PIECE_BYTES:
 *
 * How much of a larger file goes in each frame.  Well under
 * %CLAWT_ATTACHMENT_FRAME_BYTES, so that events and other requests get
 * their turn between two pieces and each piece has a deadline of its own
 * on a slow link.
 *
 * Since: 0.101.0
 */
#define CLAWT_ATTACHMENT_PIECE_BYTES (2 * 1024 * 1024)

/**
 * CLAWT_ATTACHMENT_MAX_UPLOADS:
 *
 * How many files one connection may have half sent.
 *
 * Since: 0.101.0
 */
#define CLAWT_ATTACHMENT_MAX_UPLOADS (4)

/**
 * CLAWT_ATTACHMENT_MAX_UPLOAD_BYTES:
 *
 * How many bytes the half-sent files of one connection may add up to,
 * by the sizes they were begun with: two files at
 * %CLAWT_ATTACHMENT_MAX_BYTES.  The daemon holds them in memory until
 * the last piece, so this is what one client can make it hold.
 *
 * Since: 0.101.0
 */
#define CLAWT_ATTACHMENT_MAX_UPLOAD_BYTES (64 * 1024 * 1024)

/**
 * clawt_client_put_attachment_async: (finish-func clawt_client_put_attachment_finish)
 * @self: a connected #ClawtClient
 * @agent: whose exchange the file goes in
 * @name: the file's name
 * @bytes: its contents
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the daemon has the whole file
 * @user_data: data for @callback
 *
 * Sends a file to the daemon: one `attachment.put` when it fits a frame,
 * else `attachment.begin` and as many `attachment.piece` as it takes.
 * One over %CLAWT_ATTACHMENT_MAX_BYTES is refused before anything is
 * sent.
 *
 * One file is on its way at a time per client, whatever is asked for at
 * once; the rest wait their turn.  So a message with ten files never
 * meets the daemon's limits on unfinished uploads.
 *
 * Since: 0.101.0
 */
void clawt_client_put_attachment_async(ClawtClient         *self,
                                       const gchar         *agent,
                                       const gchar         *name,
                                       GBytes              *bytes,
                                       GCancellable        *cancellable,
                                       GAsyncReadyCallback  callback,
                                       gpointer             user_data);

/**
 * clawt_client_put_attachment_finish:
 * @self: a #ClawtClient
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the payload `attachment.put`
 *   answers -- `name`, `host_path`, `path`, `bytes` and `id` -- however
 *   the file travelled
 *
 * Since: 0.101.0
 */
JsonNode *clawt_client_put_attachment_finish(ClawtClient   *self,
                                             GAsyncResult  *result,
                                             GError       **error);

/**
 * clawt_client_put_attachment:
 * @self: a connected #ClawtClient
 * @agent: whose exchange the file goes in
 * @name: the file's name
 * @bytes: its contents
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_client_put_attachment_async(), waited for the way
 * clawt_client_request() waits: the client's context keeps running.
 *
 * Returns: (transfer full) (nullable): as
 *   clawt_client_put_attachment_finish()
 *
 * Since: 0.101.0
 */
JsonNode *clawt_client_put_attachment(ClawtClient  *self,
                                      const gchar  *agent,
                                      const gchar  *name,
                                      GBytes       *bytes,
                                      GError      **error);

/**
 * clawt_client_get_attachment_async: (finish-func clawt_client_get_attachment_finish)
 * @self: a connected #ClawtClient
 * @id: the daemon's id for the file
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the whole file is here
 * @user_data: data for @callback
 *
 * Reads the daemon's copy of a file, a piece at a time.  It takes its
 * turn with every other file this client is sending or reading.
 *
 * Since: 0.101.0
 */
void clawt_client_get_attachment_async(ClawtClient         *self,
                                       const gchar         *id,
                                       GCancellable        *cancellable,
                                       GAsyncReadyCallback  callback,
                                       gpointer             user_data);

/**
 * clawt_client_get_attachment_finish:
 * @self: a #ClawtClient
 * @result: the #GAsyncResult
 * @name: (out) (optional) (transfer full) (nullable): the file's name
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the file, whole, or %NULL
 *
 * Since: 0.101.0
 */
GBytes *clawt_client_get_attachment_finish(ClawtClient   *self,
                                           GAsyncResult  *result,
                                           gchar        **name,
                                           GError       **error);

/**
 * clawt_client_get_attachment:
 * @self: a connected #ClawtClient
 * @id: the daemon's id for the file
 * @name: (out) (optional) (transfer full) (nullable): the file's name
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_client_get_attachment_async(), waited for the way
 * clawt_client_request() waits.
 *
 * Returns: (transfer full) (nullable): the file, whole, or %NULL
 *
 * Since: 0.101.0
 */
GBytes *clawt_client_get_attachment(ClawtClient  *self,
                                    const gchar  *id,
                                    gchar       **name,
                                    GError      **error);

G_END_DECLS

#endif /* CLAWT_CLIENT_ATTACHMENT_H */
