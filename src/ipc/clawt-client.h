/*
 * clawt-client.h - Talking to the daemon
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

G_BEGIN_DECLS

#define CLAWT_TYPE_CLIENT (clawt_client_get_type())

G_DECLARE_FINAL_TYPE(ClawtClient, clawt_client, CLAWT, CLIENT, GObject)

/**
 * clawt_client_new:
 * @socket_path: (nullable): the daemon's socket, or %NULL for the default
 *
 * The one object every client -- CLI, GTK, web -- uses to reach the
 * daemon.
 *
 * Returns: (transfer full): a new #ClawtClient
 */
ClawtClient *clawt_client_new(const gchar *socket_path);

/**
 * clawt_client_new_tcp:
 * @host: the daemon's host
 * @port: its port
 * @token: the shared secret
 *
 * Returns: (transfer full): a new #ClawtClient
 */
ClawtClient *clawt_client_new_tcp(const gchar *host,
                                  guint16      port,
                                  const gchar *token);

/**
 * clawt_client_set_tls:
 * @self: a #ClawtClient
 * @enabled: whether to wrap the TCP connection in TLS
 * @accept_unknown_certificate: accept a certificate that does not validate
 *
 * @accept_unknown_certificate exists for a self-signed daemon certificate
 * on a machine you control.  It disables the check that would otherwise
 * notice someone else answering on that address, so it is off by default
 * and worth saying out loud when it is on.
 */
void clawt_client_set_tls(ClawtClient *self,
                          gboolean     enabled,
                          gboolean     accept_unknown_certificate);

/**
 * clawt_client_set_tls_pin:
 * @self: a #ClawtClient
 * @pin: (nullable): the SHA-256 of the daemon's certificate (DER), hex,
 *   as clawt_tls_certificate_pin() spells it; %NULL clears it
 *
 * Speaks TLS and accepts exactly that certificate, whoever signed it --
 * for a daemon with a self-signed certificate.  Any other certificate is
 * refused, even one a CA vouches for.
 */
void clawt_client_set_tls_pin(ClawtClient *self,
                              const gchar *pin);

/**
 * clawt_tls_certificate_pin:
 * @certificate: a #GTlsCertificate
 *
 * Returns: (transfer full) (nullable): SHA-256 of its DER encoding,
 *   lowercase hex -- what `clawtilla federation status` prints and
 *   clawt_client_set_tls_pin() takes
 */
gchar *clawt_tls_certificate_pin(GTlsCertificate *certificate);

/**
 * ClawtClientHelloFunc:
 * @self: the client
 * @out_payload: (out) (transfer full) (nullable): the hello's payload
 * @user_data: closure
 *
 * Makes the handshake frame, freshly, at every (re)connect.
 *
 * Returns: (transfer none): the frame's kind, a static string
 */
typedef const gchar *(*ClawtClientHelloFunc)(ClawtClient  *self,
                                             JsonNode    **out_payload,
                                             gpointer      user_data);

/**
 * clawt_client_set_hello_func:
 * @self: a #ClawtClient
 * @func: (nullable) (scope notified): makes the handshake; %NULL is the
 *   ordinary `control.hello`
 * @user_data: data for @func
 * @destroy: (nullable): frees @user_data
 *
 * What a daemon dialling another fleet's IPC port says instead of
 * `control.hello`: a `fed.hello` with a stamp signed at that moment.
 */
void clawt_client_set_hello_func(ClawtClient          *self,
                                 ClawtClientHelloFunc  func,
                                 gpointer              user_data,
                                 GDestroyNotify        destroy);

/**
 * clawt_client_set_pairing_code:
 * @self: a #ClawtClient
 * @code: (nullable): a pairing code from `clawtilla device pair`
 * @device_name: (nullable): what this device should be called on the
 *   daemon, when the code was issued without a name
 *
 * Makes the next handshake redeem @code (`device.redeem`) instead of
 * saying `control.hello`.  On success the daemon's reply authenticates
 * the connection and hands over a token of this device's own, which
 * clawt_client_get_token() then returns and every later reconnect uses.
 * The code is spent by that one handshake whether or not it worked.
 */
void clawt_client_set_pairing_code(ClawtClient *self,
                                   const gchar *code,
                                   const gchar *device_name);

/**
 * clawt_client_get_token:
 * @self: a #ClawtClient
 *
 * The token this client says hello with -- the one it was built with,
 * or the one a pairing code was just traded for.  For writing into the
 * client's own 0600 connections file; never for showing anybody.
 *
 * Returns: (transfer none) (nullable): the token
 */
const gchar *clawt_client_get_token(ClawtClient *self);

/**
 * clawt_client_get_device_id:
 * @self: a #ClawtClient
 *
 * Returns: (transfer none) (nullable): the id the daemon gave this device
 *   when a pairing code was redeemed, or %NULL
 */
const gchar *clawt_client_get_device_id(ClawtClient *self);

/**
 * clawt_client_connect:
 * @self: a #ClawtClient
 * @error: (out) (optional): return location for a #GError
 *
 * Connects and exchanges `control.hello`.
 *
 * Returns: %TRUE if connected
 */
gboolean clawt_client_connect(ClawtClient *self, GError **error);

/**
 * clawt_client_connect_with_retry:
 * @self: a #ClawtClient
 * @budget_ms: how long to keep trying, in milliseconds; 0 tries once
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_client_connect(), tried again while the failure is one that a
 * moment's wait can cure: %G_IO_ERROR_WOULD_BLOCK, which is a daemon
 * whose listen backlog is full because its loop is behind, and
 * %G_IO_ERROR_CONNECTION_REFUSED or %G_IO_ERROR_NOT_FOUND, which is a
 * socket between one daemon and the next.  The wait starts at 50 ms and
 * doubles to at most a second.  Any other failure -- a refused token, a
 * hello that timed out -- is returned at once: trying it again would
 * only repeat it.
 *
 * For a short-lived caller that must have an answer, such as the policy
 * hook.  A long-lived client wants clawt_client_set_auto_reconnect().
 *
 * Returns: %TRUE if connected
 */
gboolean clawt_client_connect_with_retry(ClawtClient *self,
                                         guint        budget_ms,
                                         GError     **error);
/*
 * The non-blocking form, for a host that has lent us its main loop.
 *
 * clawt_client_connect() blocks in the socket connect and then turns the
 * context while the handshake is in flight.  A host whose loop that is --
 * cmacs, whose loop is also the editor's and, under `--gowl', the
 * compositor's -- cannot afford either: a remote daemon that is slow to
 * answer would freeze the desktop for as long as DNS and TLS take.
 */
void     clawt_client_connect_async(ClawtClient         *self,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data);
gboolean clawt_client_connect_finish(ClawtClient   *self,
                                     GAsyncResult  *result,
                                     GError       **error);

void     clawt_client_disconnect(ClawtClient *self);
gboolean clawt_client_is_connected(ClawtClient *self);

/**
 * clawt_client_set_auto_reconnect:
 * @self: a #ClawtClient
 * @enabled: whether to reconnect after the daemon goes away
 *
 * A long-lived client -- the GTK app, an editor -- should have this on:
 * the daemon restarts whenever its config changes, and a client that gave
 * up on the first drop would sit there showing stale state.  A CLI run
 * should not: it has one thing to do and should report the failure.
 */
void clawt_client_set_auto_reconnect(ClawtClient *self, gboolean enabled);

/**
 * clawt_client_set_write_timeout:
 * @self: a #ClawtClient
 * @timeout_ms: how long a frame may make no progress going out, in
 *   milliseconds; 0 restores the default of 30 seconds
 *
 * Frames are written without blocking the caller's context.  A peer that
 * stops reading -- one that suspended mid-connection -- would otherwise
 * hold every later request until the kernel gave up on it, so a write
 * that moves nothing for this long drops the connection: ::disconnected is
 * emitted and every request waiting is failed with
 * %CLAWT_ERROR_NOT_CONNECTED.
 */
void clawt_client_set_write_timeout(ClawtClient *self, guint timeout_ms);

/**
 * clawt_client_is_reconnecting:
 * @self: a #ClawtClient
 *
 * Whether this client has lost its daemon and is trying to get it back.
 *
 * Distinct from clawt_client_is_connected() being %FALSE, which is also
 * true of a client nobody has connected yet.  A client that is
 * reconnecting is one somebody was using a moment ago, and that is the
 * state worth drawing: auto-reconnect is right, but silence while it
 * happens is indistinguishable from a fleet that has simply gone quiet.
 *
 * Returns: %TRUE while a retry is scheduled
 */
gboolean clawt_client_is_reconnecting(ClawtClient *self);

/**
 * clawt_client_start_reconnecting:
 * @self: a #ClawtClient
 *
 * Starts the retry loop for a client that has never connected.
 *
 * Auto-reconnect is armed by a connection *going away*, so a client
 * whose very first clawt_client_connect() failed was inert for ever:
 * starting the daemon a moment later changed nothing, and the only way
 * back was to close the application and open it again.  A daemon that is
 * not up yet is the ordinary case for a desktop client launched from a
 * menu, so it is the case that has to work.
 *
 * Does nothing when the client is connected, when a retry is already
 * scheduled, or when clawt_client_set_auto_reconnect() has not been
 * turned on -- a caller with one thing to do wants the failure reported,
 * not retried behind its back.
 */
void clawt_client_start_reconnecting(ClawtClient *self);

/**
 * clawt_client_request:
 * @self: a #ClawtClient
 * @kind: the request kind
 * @payload: (transfer full) (nullable): the request body
 * @error: (out) (optional): return location for a #GError
 *
 * Sends a request and waits for its reply.
 *
 * Events that arrive while waiting are dispatched as usual rather than
 * dropped, so a synchronous call does not lose the caller's subscription.
 *
 * Returns: (transfer full) (nullable): the reply payload, or %NULL on error
 */
/**
 * clawt_client_request_full:
 * @self: a #ClawtClient
 * @kind: the frame kind
 * @payload: (nullable) (transfer full): the request payload
 * @timeout_seconds: how long to wait, or 0 for the default
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_client_request() with the waiting time named.
 *
 * The default suits a request the daemon answers out of what it already
 * knows.  It does not suit one that waits on a person: authorising a
 * connector takes as long as somebody takes to pick up a phone and type
 * a code, and a client that gave up after the default would report a
 * timeout for a flow that was about to succeed -- and then leave the
 * daemon holding a credential nobody was told about.
 *
 * The deadline is kept whether or not anything else happens on the
 * client's context: a daemon that takes the request and never answers
 * fails it with %CLAWT_ERROR_TIMEOUT once @timeout_seconds have passed.
 * A caller that must wait longer says so here; none may count on the
 * deadline being missed.
 *
 * Returns: (transfer full) (nullable): the reply payload, or %NULL
 */
JsonNode *clawt_client_request_full(ClawtClient  *self,
                                    const gchar  *kind,
                                    JsonNode     *payload,
                                    gint          timeout_seconds,
                                    GError      **error);

JsonNode *clawt_client_request(ClawtClient  *self,
                               const gchar  *kind,
                               JsonNode     *payload,
                               GError      **error);

/**
 * clawt_client_request_async:
 * @self: a #ClawtClient
 * @kind: the request kind
 * @payload: (transfer full) (nullable): the request body
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the reply arrives
 * @user_data: data for @callback
 *
 * Sends a request without blocking.
 */
void clawt_client_request_async(ClawtClient         *self,
                                const gchar         *kind,
                                JsonNode            *payload,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data);

/**
 * clawt_client_request_async_full: (finish-func clawt_client_request_finish)
 * @self: a #ClawtClient
 * @kind: the request kind
 * @payload: (transfer full) (nullable): the request body
 * @timeout_seconds: how long to wait for the answer, or 0 to wait for as
 *   long as the connection lasts (clawt_client_request_async())
 * @cancellable: (nullable): ends the request when cancelled
 * @callback: (scope async): called when the reply arrives, the deadline
 *   passes, or @cancellable is cancelled
 * @user_data: data for @callback
 *
 * clawt_client_request_async() with an end: past @timeout_seconds the
 * request fails with %CLAWT_ERROR_TIMEOUT, and once @cancellable is
 * cancelled with %CLAWT_ERROR_CANCELLED -- either way on this client's
 * context, and a reply arriving afterwards is dropped.  Whoever holds
 * what the request carried (a web page holding a password) can let it go
 * then instead of waiting on a daemon that never answers.
 *
 * Since: 0.94.0
 */
void clawt_client_request_async_full(ClawtClient         *self,
                                     const gchar         *kind,
                                     JsonNode            *payload,
                                     guint                timeout_seconds,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data);

/**
 * clawt_client_request_finish:
 * @self: a #ClawtClient
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the reply payload
 */
JsonNode *clawt_client_request_finish(ClawtClient   *self,
                                      GAsyncResult  *result,
                                      GError       **error);

/**
 * clawt_client_get_context:
 * @self: a #ClawtClient
 *
 * The context this client's connection is read on: the thread-default
 * one when it first needed one.
 *
 * Returns: (transfer none): the context
 *
 * Since: 0.101.0
 */
GMainContext *clawt_client_get_context(ClawtClient *self);

/**
 * clawt_client_subscribe:
 * @self: a #ClawtClient
 * @cursor: the last cursor seen, or 0 for everything the daemon still holds
 * @out_resumed: (out) (optional): %FALSE if the daemon could not replay
 *   from @cursor, so this client must re-fetch rather than assume it is
 *   up to date
 * @error: (out) (optional): return location for a #GError
 *
 * Subscribes to the event stream.
 *
 * The client keeps the epoch of the event bus its cursor came from and
 * sends it along; a reply from a daemon with another epoch -- one that
 * restarted, and counts its cursors from 1 again -- is not resumed,
 * whatever it says, and the client's cursor becomes that daemon's.
 *
 * Returns: %TRUE if subscribed
 */
gboolean clawt_client_subscribe(ClawtClient  *self,
                                guint64       cursor,
                                gboolean     *out_resumed,
                                GError      **error);
/* Non-blocking, for the same reason clawt_client_connect_async() is. */
void     clawt_client_subscribe_async(ClawtClient         *self,
                                      guint64              cursor,
                                      GCancellable        *cancellable,
                                      GAsyncReadyCallback  callback,
                                      gpointer             user_data);
gboolean clawt_client_subscribe_finish(ClawtClient   *self,
                                       GAsyncResult  *result,
                                       gboolean      *out_resumed,
                                       GError       **error);

/**
 * clawt_client_get_cursor:
 * @self: a #ClawtClient
 *
 * Returns: the most recent cursor this client has seen
 */
guint64 clawt_client_get_cursor(ClawtClient *self);

/**
 * clawt_client_default_socket_path:
 *
 * Returns: (transfer full): where the daemon listens unless told otherwise
 */
gchar *clawt_client_default_socket_path(void);

/**
 * clawt_client_count_wiped_buffers: (skip)
 *
 * For tests: how many request buffers -- serialised lines, and tails
 * queued behind a short write -- this process has overwritten before
 * freeing them.
 *
 * Returns: the count
 *
 * Since: 0.94.0
 */
guint clawt_client_count_wiped_buffers(void);

/**
 * clawt_client_set_default_timeout: (skip)
 * @timeout_seconds: the wait a request gets when its caller names none,
 *   or 0 for the built-in two minutes
 *
 * For tests: stands in for a daemon slower than the default wait.
 *
 * Since: 0.94.0
 */
void clawt_client_set_default_timeout(gint timeout_seconds);

/**
 * clawt_client_open_media_async:
 * @self: a client
 * @call: the call
 * @token: what `call.start` answered
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the daemon has answered
 * @user_data: data for @callback
 *
 * Opens a second connection to the same daemon, as @self's was opened, for
 * the sound and pictures of a call.  @self itself is not touched.
 *
 * Since: 0.107.0
 */
void clawt_client_open_media_async(ClawtClient         *self,
                                   const gchar         *call,
                                   const gchar         *token,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data);

/**
 * clawt_client_open_media_finish:
 * @self: a client
 * @result: the result
 * @first: (out) (transfer full) (nullable): media that has come already,
 *   for clawt_call_line_start()
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full): the connection, for clawt_call_line_new(), or
 *   %NULL on error
 *
 * Since: 0.107.0
 */
GIOStream *clawt_client_open_media_finish(ClawtClient   *self,
                                          GAsyncResult  *result,
                                          GBytes       **first,
                                          GError       **error);

G_END_DECLS
