/*
 * clawt-ipc-server.h - Where clients connect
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
#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-types.h"
#include "core/clawt-event-bus.h"
#include "ipc/clawt-device-store.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_IPC_SERVER (clawt_ipc_server_get_type())

G_DECLARE_FINAL_TYPE(ClawtIpcServer, clawt_ipc_server, CLAWT, IPC_SERVER,
                     GObject)

/**
 * ClawtIpcHandler:
 * @request: the frame a client sent
 * @user_data: data passed to clawt_ipc_server_set_handler()
 *
 * Answers one request.
 *
 * Returns: (transfer full): the frame to send back
 */
typedef JsonNode *(*ClawtIpcHandler)(JsonNode *request, gpointer user_data);

/**
 * ClawtIpcFederationHandler:
 * @server: the server
 * @request: a `fed.*` frame
 * @peer_fleet: (nullable): the fleet this connection proved it is with
 *   `fed.hello`, or %NULL
 * @out_peer_fleet: (out) (transfer full) (optional): set by a successful
 *   `fed.hello` to the fleet the connection now is
 * @user_data: data passed to clawt_ipc_server_set_federation_handler()
 *
 * Answers a frame from another fleet.  Called before the owner-token
 * check, since every such frame carries its own signature.
 *
 * It may answer later: it takes the right to with
 * clawt_ipc_server_defer() and returns %NULL, and a hello answered that
 * way makes the connection its fleet's with clawt_ipc_pending_set_fleet().
 *
 * Returns: (transfer full) (nullable): the reply, or %NULL for later
 */
typedef JsonNode *(*ClawtIpcFederationHandler)(ClawtIpcServer *server,
                                               JsonNode       *request,
                                               const gchar    *peer_fleet,
                                               gchar         **out_peer_fleet,
                                               gpointer        user_data);

/**
 * ClawtIpcAgentFilter:
 * @server: the server
 * @agent_id: the agent whose own socket the request arrived on
 * @request: the frame; the filter may change its payload
 * @error: (out) (optional): why it is refused, when it is
 * @user_data: data passed to clawt_ipc_server_set_agent_filter()
 *
 * Decides whether a request that arrived on an agent's own socket is
 * served, before anything else sees it -- the built-ins included.  The
 * identity is @agent_id, which comes from the connection; a filter that
 * serves a verb naming an agent in its payload makes that agent
 * @agent_id or refuses it.
 *
 * Returns: %TRUE to serve the request, %FALSE with @error set to refuse
 *   it
 */
typedef gboolean (*ClawtIpcAgentFilter)(ClawtIpcServer  *server,
                                        const gchar     *agent_id,
                                        JsonNode        *request,
                                        GError         **error,
                                        gpointer         user_data);

/**
 * ClawtIpcPending:
 *
 * A reply a handler could not give straight away.
 *
 * A #ClawtIpcHandler runs on the daemon's main context while the client
 * blocks, so a handler that waits on the network stalls every other
 * client for as long as the far end takes -- the rule that moved the
 * model cache out of daemon start, met again from the other direction.
 * A handler with real work to do calls clawt_ipc_server_defer(), returns
 * %NULL, and answers when the work finishes.
 *
 * It holds a reference to the client, so a connection that closes while
 * the answer is in flight is still there to be answered into and simply
 * drops it.
 */
typedef struct _ClawtIpcPending ClawtIpcPending;

/**
 * clawt_ipc_server_defer: (skip)
 * @self: a #ClawtIpcServer
 * @request: the frame being answered
 *
 * Claims the right to answer @request later.
 *
 * Only valid from inside a #ClawtIpcHandler, which must then return
 * %NULL: the request's answer is whatever is passed to
 * clawt_ipc_pending_respond(), and a handler that both defers and returns
 * a frame would send two.
 *
 * Returns: (transfer full) (nullable): the token to answer with
 */
ClawtIpcPending *clawt_ipc_server_defer(ClawtIpcServer *self,
                                        JsonNode       *request);

/**
 * ClawtIpcReplyStamp: (skip)
 * @user_data: what clawt_ipc_server_set_reply_gate() was given
 *
 * Marks where a request starts, for the gate to compare with later.
 *
 * Returns: an opaque stamp
 */
typedef guint64 (*ClawtIpcReplyStamp)(gpointer user_data);

/**
 * ClawtIpcReplyGate: (skip)
 * @pending: (transfer full): the reply's token
 * @stamp: the stamp taken when its request was dispatched
 * @response: (transfer full): the reply
 * @user_data: what clawt_ipc_server_set_reply_gate() was given
 *
 * Decides whether a reply may go now.  Returning %TRUE takes both
 * @pending and @response: the gate sends them later with
 * clawt_ipc_pending_respond(), which then sends without asking again.
 * Returning %FALSE takes neither, and the reply goes at once.
 *
 * Returns: %TRUE when the gate holds the reply
 */
typedef gboolean (*ClawtIpcReplyGate)(ClawtIpcPending *pending,
                                      guint64          stamp,
                                      JsonNode        *response,
                                      gpointer         user_data);

/**
 * clawt_ipc_server_set_reply_gate: (skip)
 * @self: a #ClawtIpcServer
 * @stamp: (nullable): taken as each request is dispatched
 * @gate: (nullable): asked before each reply is sent
 * @user_data: (nullable): for both; not owned
 *
 * Holds replies back until what they depend on has landed (VENTURE
 * #358): the daemon writes agents' rendered files on a worker, and a
 * request that changed one must not be answered before the file says so.
 * Every reply, direct or deferred, passes the gate once.
 */
void clawt_ipc_server_set_reply_gate(ClawtIpcServer     *self,
                                     ClawtIpcReplyStamp  stamp,
                                     ClawtIpcReplyGate   gate,
                                     gpointer            user_data);

/**
 * clawt_ipc_server_can_defer: (skip)
 * @self: (nullable): a #ClawtIpcServer
 *
 * Whether a handler running now could defer its answer: only while a
 * connection's request is being dispatched.  A handler that can answer
 * either way -- a request made in-process, or by a test, has no
 * connection to answer later -- asks first rather than having
 * clawt_ipc_server_defer() warn.
 *
 * Returns: %TRUE inside a connection's request
 */
gboolean clawt_ipc_server_can_defer(ClawtIpcServer *self);

/**
 * clawt_ipc_pending_respond: (skip)
 * @self: (transfer full): a #ClawtIpcPending
 * @response: (transfer full) (nullable): the frame to send
 *
 * Sends the answer and releases the token.
 *
 * Consumes both, so it cannot be called twice and there is nothing left
 * to leak on the paths that answer early.
 */
void clawt_ipc_pending_respond(ClawtIpcPending *self, JsonNode *response);

/**
 * clawt_ipc_pending_is_connected: (skip)
 * @self: a #ClawtIpcPending
 *
 * Returns: whether the connection that asked can still be answered
 *
 * Since: 0.99.0
 */
gboolean clawt_ipc_pending_is_connected(ClawtIpcPending *self);

/**
 * clawt_ipc_pending_set_fleet: (skip)
 * @self: a deferred `fed.hello`
 * @fleet: the fleet it proved to be from
 *
 * Makes the connection that asked @fleet's, as a #ClawtIpcFederationHandler
 * does by setting @out_peer_fleet when it answers at once.
 *
 * Since: 0.99.0
 */
void clawt_ipc_pending_set_fleet(ClawtIpcPending *self,
                                 const gchar     *fleet);

/**
 * clawt_ipc_pending_set_secret_member: (skip)
 * @self: a #ClawtIpcPending
 * @member: a string member of the reply's payload that is a secret
 *
 * Marks the reply as carrying a secret: once it has been written to the
 * connection -- after the reply gate, if the gate holds it -- its
 * serialised line and @member's string in the reply are overwritten
 * before they are freed.  The connection's write buffer is not.
 *
 * Since: 0.94.0
 */
void clawt_ipc_pending_set_secret_member(ClawtIpcPending *self,
                                         const gchar     *member);

/**
 * clawt_ipc_server_count_secret_scrubs: (skip)
 *
 * For tests: how many secret reply members this process has scrubbed.
 *
 * Returns: the count
 *
 * Since: 0.94.0
 */
guint clawt_ipc_server_count_secret_scrubs(void);

/**
 * ClawtIpcPendingDispatch: (skip)
 * @request: the frame being answered
 * @user_data: data given with it
 *
 * Answers @request, as a #ClawtIpcHandler does.
 *
 * Returns: (transfer full) (nullable): the reply, or %NULL when it was
 *   deferred once more
 */
typedef JsonNode *(*ClawtIpcPendingDispatch)(JsonNode *request,
                                             gpointer  user_data);

/**
 * clawt_ipc_server_dispatch_pending: (skip)
 * @self: a #ClawtIpcServer
 * @pending: a reply deferred from this server
 * @func: what answers it
 * @user_data: data for @func
 *
 * Runs @func as if @pending's request were being dispatched now: its
 * connection is the current one, so clawt_ipc_server_get_current_agent()
 * names it and clawt_ipc_server_defer() may be called again.  For a
 * handler that deferred only to read something first (VENTURE #242) and
 * now answers as it would have.  @pending is not consumed.
 *
 * Returns: (transfer full) (nullable): what @func returned
 */
JsonNode *clawt_ipc_server_dispatch_pending(ClawtIpcServer          *self,
                                            ClawtIpcPending         *pending,
                                            ClawtIpcPendingDispatch  func,
                                            gpointer                 user_data);

/**
 * clawt_ipc_pending_get_request: (skip)
 * @self: a #ClawtIpcPending
 *
 * The frame being answered, kept so the reply carries its id.
 *
 * Returns: (transfer none): the request
 */
JsonNode *clawt_ipc_pending_get_request(ClawtIpcPending *self);

/**
 * clawt_ipc_server_new:
 * @socket_path: the unix socket to listen on
 *
 * Returns: (transfer full): a new #ClawtIpcServer
 */
ClawtIpcServer *clawt_ipc_server_new(const gchar *socket_path);

/**
 * clawt_ipc_server_set_handler:
 * @self: a #ClawtIpcServer
 * @handler: (scope notified): called for every request
 * @user_data: data for @handler
 * @destroy: (nullable): called when the handler is replaced
 */
/**
 * clawt_ipc_server_set_federation_handler:
 * @self: a #ClawtIpcServer
 * @handler: (nullable) (scope forever): answers fed.* frames; %NULL
 *   refuses them
 * @user_data: data for @handler
 *
 * The simple daemon connection: another fleet dialling this daemon's own
 * IPC port.  A connection that says `fed.hello` successfully becomes a
 * peer connection: it may send fed.* frames only and receives no events.
 */
void clawt_ipc_server_set_federation_handler(ClawtIpcServer            *self,
                                             ClawtIpcFederationHandler  handler,
                                             gpointer                   user_data);

/**
 * ClawtIpcMediaHandler:
 * @server: the server
 * @payload: (nullable): what the `call.media` frame said
 * @stream: the connection, or the TLS layer over it
 * @connection: the connection itself
 * @answer: the line that tells it that it was accepted
 * @user_data: data given with the handler
 * @error: (out) (optional): why it is refused
 *
 * Takes a connection that carries a call's media from here on.  A handler
 * that accepts takes its own references and writes @answer before anything
 * else; the server forgets the connection without closing it.
 *
 * Returns: whether it was accepted
 *
 * Since: 0.107.0
 */
typedef gboolean (*ClawtIpcMediaHandler)(ClawtIpcServer     *server,
                                         JsonObject         *payload,
                                         GIOStream          *stream,
                                         GSocketConnection  *connection,
                                         const gchar        *answer,
                                         gpointer            user_data,
                                         GError            **error);

/**
 * clawt_ipc_server_set_media_handler:
 * @self: a #ClawtIpcServer
 * @handler: (nullable) (scope forever): takes `call.media` connections;
 *   %NULL refuses them
 * @user_data: data for @handler
 *
 * `call.media` is the one frame a connection may send before
 * `control.hello`: the token in it, which `call.start` gave out once, is
 * what says who it is.  It has to be the first and only frame, and an
 * agent's socket and another fleet never get here.
 *
 * Since: 0.107.0
 */
void clawt_ipc_server_set_media_handler(ClawtIpcServer       *self,
                                        ClawtIpcMediaHandler  handler,
                                        gpointer              user_data);

/**
 * clawt_ipc_server_push_to_fleet:
 * @self: a #ClawtIpcServer
 * @fleet: a fleet id
 * @frame: what to send, unchanged
 *
 * Sends @frame on every connection that proved it is @fleet -- how this
 * daemon reaches a fleet with no endpoint of its own, over the
 * connection that fleet keeps open to it.
 *
 * Returns: how many connections it went to; a frame over
 *   %CLAWT_IPC_MAX_FRAME_BYTES goes to none
 */
guint clawt_ipc_server_push_to_fleet(ClawtIpcServer *self,
                                     const gchar    *fleet,
                                     JsonNode       *frame);

/**
 * clawt_ipc_server_close_fleet:
 * @self: a #ClawtIpcServer
 * @fleet: a fleet id
 *
 * Closes every connection from @fleet: a revoked link stops talking at
 * once, not at its next request.  Each stops being @fleet's at once --
 * nothing more is pushed to it and nothing it sends is served -- and is
 * closed once what was already queued for it has been written, so a
 * revoke pushed just before is not dropped with the queue.  A peer that
 * stops reading is dropped after the write timeout, as for any write.
 *
 * Returns: how many were closed
 */
guint clawt_ipc_server_close_fleet(ClawtIpcServer *self,
                                   const gchar    *fleet);

/**
 * clawt_ipc_server_get_current_fleet:
 * @self: a #ClawtIpcServer
 *
 * Only meaningful from inside a handler.
 *
 * Returns: (transfer none) (nullable): the fleet the requesting
 *   connection proved it is, or %NULL for a client
 */
const gchar *clawt_ipc_server_get_current_fleet(ClawtIpcServer *self);

void clawt_ipc_server_set_handler(ClawtIpcServer  *self,
                                  ClawtIpcHandler  handler,
                                  gpointer         user_data,
                                  GDestroyNotify   destroy);

/**
 * clawt_ipc_server_set_token:
 * @self: a #ClawtIpcServer
 * @token: (nullable): shared secret a TCP client must present
 *
 * A listener is refused at start without one.  A unix socket is protected
 * by file permissions; a TCP port is protected by nothing at all, so
 * defaulting to open would turn one careless config line into a remote
 * shell.
 *
 * Unix clients never present it, because the socket's own permissions have
 * already decided who may connect.  That is the entire check: nothing here
 * calls getsockopt(SO_PEERCRED) or asks a #GCredentials who is on the other
 * end, so a process that can open the file is trusted completely.  Two doc
 * comments claimed otherwise for a long time, one of them generated
 * verbatim into `data/default-config.yaml` -- so the security property a
 * reader was told about was one nobody had built.
 */
void clawt_ipc_server_set_token(ClawtIpcServer *self, const gchar *token);

/**
 * clawt_ipc_server_add_listener:
 * @self: a #ClawtIpcServer
 * @host: the address to bind
 * @port: the port to bind it on
 * @optional: whether failing to bind it is a warning rather than an error
 *
 * Adds a network address beside the unix socket.
 *
 * Each listener carries its own port, because the addresses a person
 * names have no reason to agree about which port they are on -- and a
 * single shared port is a limitation `clawtillad --bind` would have
 * inherited for no reason.
 *
 * @optional is for an address clawtilla chose rather than one anybody
 * asked for -- the tailnet address is the only such case today.  The unix
 * socket is the daemon's real interface and is already listening by the
 * time these are bound, so a stale process holding that port, or a
 * tailnet that came up twice, must not take the whole fleet down with it.
 * An address named in the configuration or on the command line is never
 * optional: somebody asked for it, so failing to provide it is an error.
 *
 * Adding the same address and port twice does nothing, because binding it
 * twice fails with EADDRINUSE against ourselves and reads as another
 * daemon already running.  Adding it again as non-optional does promote
 * it, so naming the tailnet address explicitly makes it mandatory.
 */
void clawt_ipc_server_add_listener(ClawtIpcServer *self,
                                   const gchar    *host,
                                   guint16         port,
                                   gboolean        optional);

/**
 * clawt_ipc_server_clear_listeners:
 * @self: a #ClawtIpcServer
 *
 * Drops every network address, leaving the unix socket alone.
 */
void clawt_ipc_server_clear_listeners(ClawtIpcServer *self);

/**
 * clawt_ipc_parse_listen_address:
 * @text: an address, optionally with `:port`
 * @default_port: the port to assume when @text does not name one
 * @out_host: (out) (transfer full): the address
 * @out_port: (out): the port
 * @error: (out) (optional): return location for a #GError
 *
 * Parses the `<ip>:<port>` form `clawtillad --bind` takes.
 *
 * IPv6 is why this is not a `strrchr(':')`: an IPv6 address is full of
 * colons, so one must be written `[fd7a::1]:8792` when it carries a port.
 * A bare `fd7a::1` is accepted as an address with @default_port, because
 * that is unambiguous -- it parses as an address whole.
 *
 * Only numeric addresses are accepted.  A name would have to be resolved,
 * which is a network round trip on the path that starts the daemon, and
 * it can resolve to an address on a different network than the one
 * intended.
 *
 * Returns: %TRUE if @text was understood
 */
gboolean clawt_ipc_parse_listen_address(const gchar  *text,
                                        guint16       default_port,
                                        gchar       **out_host,
                                        guint16      *out_port,
                                        GError      **error);

/**
 * clawt_ipc_server_is_listening_on:
 * @self: a #ClawtIpcServer
 * @host: an address that was added
 * @port: the port it was added on
 *
 * Whether that listener actually bound.
 *
 * An optional listener may not have, so anything telling a person where
 * the daemon can be reached has to ask this rather than repeat back what
 * it requested -- otherwise the daemon announces an address in one line
 * and warns that it could not bind it in the next.
 *
 * Returns: %TRUE if the server is listening there
 */
gboolean clawt_ipc_server_is_listening_on(ClawtIpcServer *self,
                                          const gchar    *host,
                                          guint16         port);

/**
 * clawt_ipc_server_list_bound:
 * @self: a #ClawtIpcServer
 *
 * Every network address that actually bound, as `host:port` (IPv6 in
 * brackets).  What a device being paired needs to be told to dial --
 * and, like clawt_ipc_server_is_listening_on(), what was bound rather
 * than what was asked for.
 *
 * Returns: (transfer full) (array zero-terminated=1): the addresses,
 *   possibly none
 */
gchar **clawt_ipc_server_list_bound(ClawtIpcServer *self);

/**
 * clawt_ipc_server_set_tls:
 * @self: a #ClawtIpcServer
 * @certificate_path: (nullable): PEM certificate
 * @key_path: (nullable): PEM private key
 *
 * Wraps the TCP listener in TLS.
 */
void clawt_ipc_server_set_tls(ClawtIpcServer *self,
                              const gchar    *certificate_path,
                              const gchar    *key_path);

/**
 * clawt_ipc_server_attach_bus:
 * @self: a #ClawtIpcServer
 * @bus: (transfer none): the event bus to broadcast
 *
 * Sends every published event to every subscribed client.
 */
void clawt_ipc_server_attach_bus(ClawtIpcServer *self, ClawtEventBus *bus);

/**
 * clawt_ipc_server_start:
 * @self: a #ClawtIpcServer
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE if the server is listening
 */
gboolean clawt_ipc_server_start(ClawtIpcServer *self, GError **error);

void clawt_ipc_server_stop(ClawtIpcServer *self);

/**
 * clawt_ipc_server_set_write_timeout:
 * @self: a #ClawtIpcServer
 * @timeout_ms: how long a write to a client may make no progress, in
 *   milliseconds; 0 restores the default of 30 seconds
 *
 * Replies and events are written without blocking the daemon's loop.  A
 * client that stops reading -- a federated fleet that suspended
 * mid-connection -- would otherwise hold its queue until it grew past
 * the cap, so a write that moves nothing for this long drops the client.
 * The bound is on progress, not on a frame's size: a slow client that is
 * still reading is never dropped by it.
 */
void clawt_ipc_server_set_write_timeout(ClawtIpcServer *self,
                                        guint timeout_ms);

/**
 * clawt_ipc_server_set_agent_connections:
 * @self: a #ClawtIpcServer
 * @max_connections: how many connections each agent's own socket holds at
 *   once; 0 restores the default of 64
 *
 * At the number, the connection that has said nothing for longest, and is
 * waiting for no answer, is closed to admit the next, so an agent's processes can never take the
 * descriptors everybody else needs.  The operator's socket has no such
 * number: it is how anybody gets in to look.
 *
 * Since: 0.105.0
 */
void clawt_ipc_server_set_agent_connections(ClawtIpcServer *self,
                                            guint           max_connections);

/**
 * clawt_ipc_server_set_admission:
 * @self: a #ClawtIpcServer
 * @hello_timeout_ms: how long a network connection may go without
 *   proving who it is, in milliseconds; 0 restores the default of 10
 *   seconds
 * @max_unauthenticated: how many network connections may be waiting to
 *   prove it at once; 0 restores the default of 64
 *
 * A network connection proves who it is with control.hello and a token,
 * device.redeem, or fed.hello.  Until it does it holds a frame's worth of
 * buffer and a socket, and opening one costs the peer nothing, so both
 * the time it may take and the number that may wait are bounded: one
 * past the time is closed when the time runs out, and when the number is
 * reached the one that has waited longest is closed to admit the next --
 * so a flood cannot keep a real client, which says hello at once, out.  A unix connection is authenticated by
 * the socket's permissions and is never counted.
 *
 * Since: 0.96.0
 */
void clawt_ipc_server_set_admission(ClawtIpcServer *self,
                                    guint           hello_timeout_ms,
                                    guint           max_unauthenticated);

/**
 * clawt_ipc_server_count_clients:
 * @self: a #ClawtIpcServer
 *
 * Returns: how many clients are connected
 */
guint clawt_ipc_server_count_clients(ClawtIpcServer *self);

const gchar *clawt_ipc_server_get_socket_path(ClawtIpcServer *self);

/**
 * clawt_ipc_server_set_device_store:
 * @self: a #ClawtIpcServer
 * @store: (nullable) (transfer none): the paired devices
 *
 * Lets a network client authenticate with a token of its own as well as
 * with the owner token, and lets one with neither redeem a pairing code
 * (`device.redeem`, the one frame answered before `control.hello`).
 *
 * Without a store only the owner token is accepted, which is how the
 * daemon behaved before devices existed.
 */
void clawt_ipc_server_set_device_store(ClawtIpcServer   *self,
                                       ClawtDeviceStore *store);

/**
 * clawt_ipc_server_check_credential:
 * @self: a #ClawtIpcServer
 * @token: (nullable): what a network client presented in `control.hello`
 * @now: the current time, in seconds since the epoch
 * @device_id: (out) (optional) (transfer full) (nullable): the device it
 *   belongs to, or %NULL when it is the owner token
 *
 * Whether @token lets a network client in, and as whom.
 *
 * The owner token is tried first and is untouched by anything the device
 * store does: revoking every device, or expiring them, never changes
 * what the owner token opens.  Both comparisons are constant-time.
 *
 * Returns: %TRUE when @token is accepted
 */
gboolean clawt_ipc_server_check_credential(ClawtIpcServer  *self,
                                           const gchar     *token,
                                           gint64           now,
                                           gchar          **device_id);

/**
 * clawt_ipc_server_get_current_client:
 * @self: a #ClawtIpcServer
 *
 * The connection whose request is being handled right now, as a number
 * that stays valid after the handler returns and is never reused: keep
 * it to send to that one connection later with clawt_ipc_server_push_to().
 *
 * Only meaningful from inside a #ClawtIpcHandler.
 *
 * Returns: the connection's id, or 0 outside a handler
 */
guint64 clawt_ipc_server_get_current_client(ClawtIpcServer *self);

/**
 * clawt_ipc_server_client_is_open:
 * @self: a #ClawtIpcServer
 * @id: a connection id
 *
 * Returns: %TRUE while the connection @id is open
 */
gboolean clawt_ipc_server_client_is_open(ClawtIpcServer *self,
                                         guint64         id);

/**
 * clawt_ipc_server_push_to:
 * @self: a #ClawtIpcServer
 * @id: a connection id from clawt_ipc_server_get_current_client()
 * @frame: (transfer none): what to send, unchanged
 *
 * Sends @frame on that one connection and no other.  Nothing is
 * broadcast and nothing is answered: a reply, if one is wanted, comes
 * back as a request of the client's own.
 *
 * Returns: %TRUE when the connection was open and took the frame; %FALSE
 *   too for a frame over %CLAWT_IPC_MAX_FRAME_BYTES, which is not sent
 */
gboolean clawt_ipc_server_push_to(ClawtIpcServer *self,
                                  guint64         id,
                                  JsonNode       *frame);

/**
 * clawt_ipc_server_get_current_device:
 * @self: a #ClawtIpcServer
 *
 * Who sent the request being handled right now.
 *
 * Only meaningful from inside a #ClawtIpcHandler.  %NULL means the owner:
 * a unix-socket client, or a network client that presented the owner
 * token.
 *
 * Returns: (transfer none) (nullable): the device id, or %NULL
 */
const gchar *clawt_ipc_server_get_current_device(ClawtIpcServer *self);

/**
 * clawt_ipc_server_get_current_agent:
 * @self: a #ClawtIpcServer
 *
 * Which agent's own socket the request being handled right now arrived
 * on.  Only meaningful from inside a #ClawtIpcHandler.
 *
 * Returns: (transfer none) (nullable): the agent id, or %NULL for the
 *   operator socket and the network listeners
 */
const gchar *clawt_ipc_server_get_current_agent(ClawtIpcServer *self);

/**
 * clawt_ipc_server_filtering_read_only:
 * @self: a #ClawtIpcServer
 *
 * Whether the request a #ClawtIpcAgentFilter is judging right now came in
 * on a read-only socket (clawt_ipc_server_adopt_read_socket()).  Only
 * meaningful from inside the filter.
 *
 * Returns: %TRUE when the request may change nothing
 *
 * Since: 0.110.4
 */
gboolean clawt_ipc_server_filtering_read_only(ClawtIpcServer *self);

/**
 * clawt_ipc_server_set_agent_filter:
 * @self: a #ClawtIpcServer
 * @filter: (nullable) (scope notified) (closure user_data): decides each
 *   request on an agent socket; %NULL serves none
 * @user_data: data for @filter
 * @destroy: (nullable): frees @user_data when the filter is replaced
 *
 * Installs what decides the requests on every agent socket.  Without one
 * an agent socket refuses everything, so a daemon that forgot to install
 * it fails closed.
 */
void clawt_ipc_server_set_agent_filter(ClawtIpcServer      *self,
                                       ClawtIpcAgentFilter  filter,
                                       gpointer             user_data,
                                       GDestroyNotify       destroy);

/**
 * clawt_ipc_server_add_agent_socket:
 * @self: a #ClawtIpcServer
 * @agent_id: the agent the socket is for
 * @path: where to listen
 * @error: (out) (optional): return location for a #GError
 *
 * Listens on @path for @agent_id alone.  Every connection accepted there
 * is that agent's: the daemon owns the path and makes it for exactly one
 * agent, so the identity comes from which socket was dialled rather than
 * from anything a request says.  Each request is decided by the agent
 * filter (clawt_ipc_server_set_agent_filter()).
 *
 * The directory is made 0700 and the socket 0600.  A stale socket at
 * @path is removed first, a live one refused.  Calling it again for the
 * same agent and path changes nothing.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_ipc_server_add_agent_socket(ClawtIpcServer  *self,
                                           const gchar     *agent_id,
                                           const gchar     *path,
                                           GError         **error);

/**
 * clawt_ipc_agent_socket_bind:
 * @path: where the socket goes
 *
 * The half of clawt_ipc_server_add_agent_socket() that waits on the
 * filesystem, safe on any thread: refuses a path too long for a unix
 * socket, makes its directory 0700, clears a stale socket after a
 * connect probe says nothing is listening, binds, listens and restricts
 * it to the owner.  An agent start runs it on a worker, because the
 * probe is a connect() and the daemon's main context must not wait on
 * one; clawt_ipc_server_adopt_agent_socket() then serves it.
 *
 * Returns: (transfer full) (nullable): the listening socket, or %NULL
 *   with @error set
 */
GSocket *clawt_ipc_agent_socket_bind(const gchar  *path,
                                     GError      **error);

/**
 * clawt_ipc_server_has_agent_socket:
 * @self: a #ClawtIpcServer
 * @agent_id: (nullable): an agent id
 * @path: (nullable): where it should be listening
 *
 * Returns: %TRUE when @agent_id already has its socket at @path, so a
 *   start has nothing to bind
 */
gboolean clawt_ipc_server_has_agent_socket(ClawtIpcServer *self,
                                           const gchar    *agent_id,
                                           const gchar    *path);

/**
 * clawt_ipc_server_adopt_agent_socket:
 * @self: a #ClawtIpcServer
 * @agent_id: the agent the socket belongs to
 * @path: where it was bound
 * @socket: what clawt_ipc_agent_socket_bind() returned
 * @error: return location for a #GError, or %NULL
 *
 * Serves @socket as @agent_id's own socket, on the main context, and
 * takes over unlinking @path.  Whatever the agent was listening on
 * before is closed first.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_ipc_server_adopt_agent_socket(ClawtIpcServer  *self,
                                             const gchar     *agent_id,
                                             const gchar     *path,
                                             GSocket         *socket,
                                             GError         **error);

/**
 * clawt_ipc_read_socket_bind:
 * @path: where the socket goes
 * @error: return location for a #GError, or %NULL
 *
 * clawt_ipc_agent_socket_bind() for a socket that a container connects
 * to.  With SELinux on, the socket gets the label that lets it; the
 * container's own confinement is not changed.
 *
 * Returns: (transfer full) (nullable): the listening socket, or %NULL
 *   with @error set
 *
 * Since: 0.110.4
 */
GSocket *clawt_ipc_read_socket_bind(const gchar  *path,
                                    GError      **error);

/**
 * clawt_ipc_server_has_read_socket:
 * @self: a #ClawtIpcServer
 * @agent_id: (nullable): an agent id
 * @path: (nullable): where it should be listening
 *
 * Returns: %TRUE when @agent_id's container already has its read-only
 *   socket at @path
 *
 * Since: 0.110.4
 */
gboolean clawt_ipc_server_has_read_socket(ClawtIpcServer *self,
                                          const gchar    *agent_id,
                                          const gchar    *path);

/**
 * clawt_ipc_server_adopt_read_socket:
 * @self: a #ClawtIpcServer
 * @agent_id: the agent whose container it is for
 * @path: where it was bound
 * @socket: what clawt_ipc_read_socket_bind() returned
 * @error: return location for a #GError, or %NULL
 *
 * Serves @socket as the read-only socket of @agent_id's container, beside
 * the agent's own socket.  Requests on it go through the same agent
 * filter, which learns from clawt_ipc_server_filtering_read_only() that
 * they may change nothing, and their connections are counted apart.
 *
 * Returns: %TRUE on success
 *
 * Since: 0.110.4
 */
gboolean clawt_ipc_server_adopt_read_socket(ClawtIpcServer  *self,
                                            const gchar     *agent_id,
                                            const gchar     *path,
                                            GSocket         *socket,
                                            GError         **error);

/**
 * clawt_ipc_server_remove_read_socket:
 * @self: a #ClawtIpcServer
 * @agent_id: an agent id
 *
 * Closes the read-only socket of @agent_id's container and the
 * connections on it, and unlinks its path.  The agent's own socket stays.
 *
 * Returns: how many connections were closed
 *
 * Since: 0.110.4
 */
guint clawt_ipc_server_remove_read_socket(ClawtIpcServer *self,
                                          const gchar    *agent_id);

/**
 * clawt_ipc_server_remove_agent_socket:
 * @self: a #ClawtIpcServer
 * @agent_id: an agent id
 *
 * Closes @agent_id's socket, every connection that came in on it, and
 * unlinks its path.  Nothing happens for an agent with no socket.
 *
 * Returns: how many connections were closed
 */
guint clawt_ipc_server_remove_agent_socket(ClawtIpcServer *self,
                                           const gchar    *agent_id);

/**
 * clawt_ipc_server_get_agent_socket:
 * @self: a #ClawtIpcServer
 * @agent_id: an agent id
 *
 * Returns: (transfer none) (nullable): where @agent_id's socket is
 *   listening, or %NULL when it has none
 */
const gchar *clawt_ipc_server_get_agent_socket(ClawtIpcServer *self,
                                               const gchar    *agent_id);

/**
 * clawt_ipc_server_device_is_connected:
 * @self: a #ClawtIpcServer
 * @id: a device id
 *
 * Returns: %TRUE when @id has a connection open now
 */
gboolean clawt_ipc_server_device_is_connected(ClawtIpcServer *self,
                                              const gchar    *id);

/**
 * clawt_ipc_server_close_device:
 * @self: a #ClawtIpcServer
 * @id: a device id
 *
 * Closes every connection that authenticated as @id.
 *
 * Revoking a token only refuses the *next* hello; a client already
 * connected never says hello again, so without this a revoked laptop
 * kept its live session -- events and all -- until it next lost its
 * network.
 *
 * Returns: how many connections were closed
 */
guint clawt_ipc_server_close_device(ClawtIpcServer *self, const gchar *id);

/**
 * clawt_ipc_server_sweep_devices:
 * @self: a #ClawtIpcServer
 * @now: the current time, in seconds since the epoch
 *
 * Marks every connected device as seen, then expires the idle ones and
 * closes whatever they still had open.
 *
 * In that order, because a device that has been connected for the whole
 * idle window never presented its token in it, and expiring it would cut
 * off somebody who is using it.
 *
 * Returns: (transfer full) (element-type utf8): the ids that expired
 */
GPtrArray *clawt_ipc_server_sweep_devices(ClawtIpcServer *self, gint64 now);

G_END_DECLS
