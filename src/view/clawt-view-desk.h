/*
 * clawt-view-desk.h - remote view: the daemon's leases and calls
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The desk holds every live remote-view lease, one per room, and routes
 * an agent's call to the client connection that offered it.  Nothing
 * here waits: a call is pushed to the client as a `view.call` frame and
 * answered when that client sends `view.result` back, or when its
 * timeout fires, or when the lease ends -- whichever comes first, and
 * exactly once.
 *
 * The desk knows nothing of IPC.  It is handed a push function (send
 * this frame to that connection) and told when a connection closes; the
 * daemon wires both to #ClawtIpcServer.  That is what lets the tests
 * drive it with no sockets at all.
 */

#ifndef CLAWT_VIEW_DESK_H
#define CLAWT_VIEW_DESK_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>
#include "clawt-view-lease.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_VIEW_DESK (clawt_view_desk_get_type())
G_DECLARE_FINAL_TYPE(ClawtViewDesk, clawt_view_desk, CLAWT, VIEW_DESK, GObject)

/**
 * ClawtViewPushFunc:
 * @client: the connection to send to
 * @frame: (transfer none): the frame
 * @user_data: data given with the function
 *
 * Sends one frame to one client connection.
 *
 * Returns: %TRUE when the connection was open and took it
 */
typedef gboolean (*ClawtViewPushFunc)(guint64   client,
                                      JsonNode *frame,
                                      gpointer  user_data);

/**
 * ClawtViewCallDone:
 * @response: (nullable): the client's JSON-RPC response, or %NULL on
 *   @error
 * @error: (nullable): why there is no response: the lease ended
 *   (%CLAWT_ERROR_CANCELLED), the client did not answer in time
 *   (%CLAWT_ERROR_TIMEOUT) or could not be reached
 *   (%CLAWT_ERROR_NOT_CONNECTED)
 * @user_data: data given with the call
 *
 * How a call ends.  Called exactly once, on the desk's context, and
 * never from inside clawt_view_desk_call() itself.
 */
typedef void (*ClawtViewCallDone)(JsonNode     *response,
                                  const GError *error,
                                  gpointer      user_data);

/**
 * clawt_view_desk_new:
 * @context: (nullable): the context its timers attach to; %NULL is the
 *   thread-default at construction
 *
 * Returns: (transfer full): a new desk with no leases
 */
ClawtViewDesk *clawt_view_desk_new(GMainContext *context);

/**
 * clawt_view_desk_set_push_func:
 * @self: a desk
 * @func: (scope notified) (nullable): how frames reach a client
 * @user_data: data for @func
 * @destroy: (nullable): frees @user_data
 */
void clawt_view_desk_set_push_func(ClawtViewDesk     *self,
                                   ClawtViewPushFunc  func,
                                   gpointer           user_data,
                                   GDestroyNotify     destroy);

/**
 * clawt_view_desk_offer:
 * @self: a desk
 * @client: the connection making the offer; calls go to it alone
 * @room: the room it covers
 * @agent: the agent the room's tools are offered to
 * @endpoints: (transfer none): `{name, tools:[...]}` objects
 * @drive: whether the agent may drive
 * @expires_at: when it ends, in microseconds of real time; it must be
 *   in the future
 * @error: return location for a #GError
 *
 * Makes the room's lease.  A room has at most one: an earlier lease for
 * it, from any client, is withdrawn first (its calls fail) and emits
 * #ClawtViewDesk::withdrawn with the reason `replaced`.
 *
 * Returns: (transfer none) (nullable): the new lease
 */
ClawtViewLease *clawt_view_desk_offer(ClawtViewDesk  *self,
                                      guint64         client,
                                      const gchar    *room,
                                      const gchar    *agent,
                                      JsonArray      *endpoints,
                                      gboolean        drive,
                                      gint64          expires_at,
                                      GError        **error);

/**
 * clawt_view_desk_renew:
 * @self: a desk
 * @client: the connection asking; only the one that offered may renew
 * @lease_id: the lease
 * @expires_at: the new end
 * @error: return location for a #GError
 *
 * Returns: (transfer none) (nullable): the renewed lease
 */
ClawtViewLease *clawt_view_desk_renew(ClawtViewDesk  *self,
                                      guint64         client,
                                      const gchar    *lease_id,
                                      gint64          expires_at,
                                      GError        **error);

/**
 * clawt_view_desk_withdraw:
 * @self: a desk
 * @client: the connection asking, or 0 for the operator acting from
 *   anywhere (the CLI's `view off`, a hotkey), who may end any lease
 * @lease_id: (nullable): the lease, or %NULL with @room
 * @room: (nullable): the room whose lease to end, when @lease_id is %NULL
 * @reason: why, for the event: `off`, `closed`, `expired`, ...
 *
 * Ends a lease: every call in flight fails at once with
 * %CLAWT_ERROR_CANCELLED, and #ClawtViewDesk::withdrawn is emitted.
 *
 * Returns: %TRUE when a lease was ended
 */
gboolean clawt_view_desk_withdraw(ClawtViewDesk *self,
                                  guint64        client,
                                  const gchar   *lease_id,
                                  const gchar   *room,
                                  const gchar   *reason);

/**
 * clawt_view_desk_withdraw_all:
 * @self: a desk
 * @reason: why
 *
 * Ends every lease.
 *
 * Returns: how many were ended
 */
guint clawt_view_desk_withdraw_all(ClawtViewDesk *self,
                                   const gchar   *reason);

/**
 * clawt_view_desk_client_closed:
 * @self: a desk
 * @client: a connection that has gone
 *
 * Ends every lease that connection offered, with the reason `closed`.
 */
void clawt_view_desk_client_closed(ClawtViewDesk *self, guint64 client);

/**
 * clawt_view_desk_find:
 * @self: a desk
 * @agent: the calling agent
 * @room: (nullable): the room it is calling from
 *
 * The lease a call from @agent in @room may use: the room's lease, and
 * only if it was offered to @agent.  A %NULL room finds nothing -- not
 * knowing which conversation asked is not permission to pick one.
 *
 * Returns: (transfer none) (nullable): the lease, or %NULL ("off")
 */
ClawtViewLease *clawt_view_desk_find(ClawtViewDesk *self,
                                     const gchar   *agent,
                                     const gchar   *room);

/**
 * clawt_view_desk_get_room_lease:
 * @self: a desk
 * @room: a room
 *
 * Returns: (transfer none) (nullable): the room's lease, whoever it is for
 */
ClawtViewLease *clawt_view_desk_get_room_lease(ClawtViewDesk *self,
                                               const gchar   *room);

/**
 * clawt_view_desk_get_lease_client:
 * @self: a desk
 * @lease_id: a lease
 *
 * Returns: the connection that offered it, or 0
 */
guint64 clawt_view_desk_get_lease_client(ClawtViewDesk *self,
                                         const gchar   *lease_id);

/**
 * clawt_view_desk_dup_leases:
 * @self: a desk
 *
 * Returns: (transfer full) (element-type ClawtViewLease): every live
 *   lease
 */
GPtrArray *clawt_view_desk_dup_leases(ClawtViewDesk *self);

/**
 * clawt_view_desk_call:
 * @self: a desk
 * @lease: a live lease, from clawt_view_desk_find()
 * @endpoint: the endpoint to call
 * @tool: the tool on it
 * @arguments: (nullable): its arguments
 * @timeout_ms: how long the client has to answer
 * @done: (scope async): how the call ends
 * @user_data: data for @done
 *
 * Sends `view.call` to the lease's client with a JSON-RPC `tools/call`
 * for @tool, and arranges for @done to be called exactly once.  The
 * class of the tool (observe or drive) is the caller's to have checked:
 * the desk routes, it does not judge.
 */
void clawt_view_desk_call(ClawtViewDesk     *self,
                          ClawtViewLease    *lease,
                          const gchar       *endpoint,
                          const gchar       *tool,
                          JsonObject        *arguments,
                          guint              timeout_ms,
                          ClawtViewCallDone  done,
                          gpointer           user_data);

/**
 * clawt_view_desk_result:
 * @self: a desk
 * @client: the connection the answer came from
 * @call_id: the call it answers
 * @response: (transfer none): the JSON-RPC response
 *
 * Delivers a client's answer.  Dropped, and %FALSE, when there is no
 * such call (it already ended: timed out, withdrawn) or when @client is
 * not the connection the call was sent to -- one client cannot answer
 * another's call.
 *
 * Returns: %TRUE when the answer ended a call
 */
gboolean clawt_view_desk_result(ClawtViewDesk *self,
                                guint64        client,
                                const gchar   *call_id,
                                JsonNode      *response);

/**
 * clawt_view_desk_count_calls:
 * @self: a desk
 *
 * Returns: how many calls are in flight
 */
guint clawt_view_desk_count_calls(ClawtViewDesk *self);

G_END_DECLS

#endif /* CLAWT_VIEW_DESK_H */
