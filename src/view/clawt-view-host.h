/*
 * clawt-view-host.h - remote view: the client's side
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What a graphical client does when the operator turns the eye on: it
 * offers the room's agent the endpoints this machine has (the curated
 * `screen`, and gowl's and cmacs's own MCP servers when they run), then
 * serves the daemon's `view.call` frames until the lease ends.  Both
 * clawtilla-gtk and clawtilla-lrg use this one object, so the two cannot
 * differ about what is offered, what is refused or what is logged.
 *
 * Nothing here blocks the caller's main loop.  Probing an endpoint,
 * capturing, encoding and talking to gowl or cmacs all run on worker
 * threads; the main context only sends the answers.
 *
 * It also keeps every lease the daemon reports, whoever made it, so a
 * client draws the eye on for a room another window or the CLI turned
 * on -- and off when `clawtilla view off` ends it.
 */

#ifndef CLAWT_VIEW_HOST_H
#define CLAWT_VIEW_HOST_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include "../ipc/clawt-client.h"
#include "../point/clawt-point-settings.h"
#include "clawt-view-lease.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_VIEW_HOST (clawt_view_host_get_type())
G_DECLARE_FINAL_TYPE(ClawtViewHost, clawt_view_host, CLAWT, VIEW_HOST, GObject)

/**
 * CLAWT_VIEW_CONTEXT_TIMEOUT_MS:
 *
 * How long the per-message context may take.  A message is never held
 * longer than this for it: past it, the message goes without.
 */
#define CLAWT_VIEW_CONTEXT_TIMEOUT_MS (500)

/**
 * clawt_view_host_new:
 * @client: the client's connection to the daemon
 *
 * Returns: (transfer full): a host, following @client's leases
 *
 * Since: 0.93.0
 */
ClawtViewHost *clawt_view_host_new(ClawtClient *client);

/**
 * clawt_view_host_set_settings:
 * @self: a host
 * @settings: (nullable): point.yaml's settings: the deny list and the
 *   view_* rows; copied.  %NULL (the default) reads point.yaml afresh at
 *   every offer
 */
void clawt_view_host_set_settings(ClawtViewHost      *self,
                                  ClawtPointSettings *settings);

/**
 * clawt_view_host_set_log_path:
 * @self: a host
 * @path: (nullable): where each call is logged; %NULL is
 *   `$XDG_STATE_HOME/clawtilla/view.log`
 */
void clawt_view_host_set_log_path(ClawtViewHost *self,
                                  const gchar   *path);

/**
 * clawt_view_host_refresh:
 * @self: a host
 *
 * Asks the daemon for every lease (`view.list`), as on connecting.
 */
void clawt_view_host_refresh(ClawtViewHost *self);

/**
 * clawt_view_host_get_lease:
 * @self: a host
 * @room: (nullable): a room
 *
 * The room's lease as last reported, whoever made it.
 *
 * Returns: (transfer none) (nullable): the lease, or %NULL (off)
 */
ClawtViewLease *clawt_view_host_get_lease(ClawtViewHost *self,
                                          const gchar   *room);

/**
 * clawt_view_host_get_agent_lease:
 * @self: a host
 * @agent: an agent id
 *
 * The lease on the operator's own conversation with @agent, for a client
 * whose chat names an agent rather than a room.
 *
 * Returns: (transfer none) (nullable): the lease, or %NULL
 */
ClawtViewLease *clawt_view_host_get_agent_lease(ClawtViewHost *self,
                                                const gchar   *agent);

/**
 * clawt_view_host_is_mine:
 * @self: a host
 * @lease: a lease
 *
 * Returns: %TRUE when this host offered @lease and serves its calls
 */
gboolean clawt_view_host_is_mine(ClawtViewHost  *self,
                                 ClawtViewLease *lease);

/**
 * clawt_view_host_offer_async:
 * @self: a host
 * @room: (nullable): the room, or %NULL for the operator's own
 *   conversation with @agent
 * @agent: (nullable): the agent to show the screen to; %NULL with a
 *   @room that has exactly one agent
 * @drive: whether it may act as well as look
 * @cancellable: (nullable): cancels it
 * @callback: called on the caller's thread-default context
 * @user_data: for @callback
 *
 * Turns remote view on: finds which endpoints this machine has (on a
 * worker), then sends `view.offer`.
 */
void clawt_view_host_offer_async(ClawtViewHost       *self,
                                 const gchar         *room,
                                 const gchar         *agent,
                                 gboolean             drive,
                                 GCancellable        *cancellable,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data);

/**
 * clawt_view_host_offer_finish:
 * @self: a host
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the lease
 */
ClawtViewLease *clawt_view_host_offer_finish(ClawtViewHost  *self,
                                             GAsyncResult   *result,
                                             GError        **error);

/**
 * clawt_view_host_withdraw:
 * @self: a host
 * @lease: (nullable): the lease to end; %NULL is a no-op
 *
 * Turns it off.  Fire and forget: the `view.withdrawn` event updates
 * every client, this one included.
 */
void clawt_view_host_withdraw(ClawtViewHost  *self,
                              ClawtViewLease *lease);

/**
 * clawt_view_host_withdraw_all:
 * @self: a host
 *
 * The kill switch: ends every lease on the daemon (`view.withdraw` with
 * `all`), whoever made it.
 */
void clawt_view_host_withdraw_all(ClawtViewHost *self);

/**
 * clawt_view_host_context_async:
 * @self: a host
 * @lease: (nullable): the room's lease; %NULL, or one this host did not
 *   offer, gives no context
 * @cancellable: (nullable): cancels it
 * @callback: called on the caller's thread-default context
 * @user_data: for @callback
 *
 * The line a message carries while remote view is on: the focused
 * application and window title, checked against the deny list, no
 * picture.  Finishes within %CLAWT_VIEW_CONTEXT_TIMEOUT_MS whatever
 * happens.
 */
void clawt_view_host_context_async(ClawtViewHost       *self,
                                   ClawtViewLease      *lease,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data);

/**
 * clawt_view_host_context_finish:
 * @self: a host
 * @result: the result
 *
 * Returns: (transfer full) (nullable): the line to put before the
 *   message, or %NULL for none
 */
gchar *clawt_view_host_context_finish(ClawtViewHost *self,
                                      GAsyncResult  *result);

/**
 * clawt_view_host_find_cmacs_socket:
 *
 * The newest cmacs MCP socket whose process is alive:
 * `$XDG_RUNTIME_DIR/cmacs-mcp-PID.sock`.
 *
 * Returns: (transfer full) (nullable): its path, or %NULL
 */
gchar *clawt_view_host_find_cmacs_socket(void);

/**
 * clawt_view_host_gowl_mcp_socket:
 *
 * gowl's MCP socket: `$GOWL_MCP_SOCKET`, else
 * `$XDG_RUNTIME_DIR/gowl-mcp.sock`.
 *
 * Returns: (transfer full): its path
 */
gchar *clawt_view_host_gowl_mcp_socket(void);

G_END_DECLS

#endif /* CLAWT_VIEW_HOST_H */
