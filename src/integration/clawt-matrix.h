/*
 * clawt-matrix.h - Signing in to Matrix, and finding the rooms
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * libreclaw's Matrix channel wants a homeserver, a user id and an access
 * token.  The first two a person knows; the third is the one nobody has
 * to hand, and the usual way to get it -- open Element, find Help &
 * About, scroll to the bottom, reveal the token, copy it -- is both
 * tedious and the single most common place a Matrix agent goes wrong.
 *
 * So clawtilla logs in for you.  The password is used once, in the
 * daemon, and is never written anywhere; the token that comes back is
 * written straight to a file that only the daemon can read and referred
 * to from the config by path.  It is never returned to the client that
 * asked for the login -- a secret's value has no business in an IPC
 * response, and here it does not need to be in one.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

#include "clawt-types.h"

G_BEGIN_DECLS

/**
 * ClawtMatrixLogin:
 * @user_id: the full user id the server says this is, e.g. `@agent:example.org`
 * @device_id: the device the server created for this session
 * @access_token: the token itself
 * @refresh_token: (nullable): a token that can renew @access_token, when
 *   the server issued one
 * @expires_at: unix time the access token expires, or 0 when it does not
 *
 * What a successful login gave back.
 *
 * @user_id comes from the server rather than from what was typed: a
 * person signs in as `agent` and the account is `@agent:example.org`, and
 * writing the short form into the config produces a channel that
 * authenticates and matches no mention.
 */
typedef struct {
    gchar *user_id;
    gchar *device_id;
    gchar *access_token;
    gchar *refresh_token;
    gint64 expires_at;
} ClawtMatrixLogin;

#define CLAWT_TYPE_MATRIX_LOGIN (clawt_matrix_login_get_type())

GType clawt_matrix_login_get_type(void) G_GNUC_CONST;

ClawtMatrixLogin *clawt_matrix_login_copy(ClawtMatrixLogin *self);

/**
 * clawt_matrix_login_free:
 * @self: (transfer full) (nullable): a #ClawtMatrixLogin
 *
 * Frees it, wiping the token first.
 */
void clawt_matrix_login_free(ClawtMatrixLogin *self);

/**
 * ClawtMatrixRoom:
 * @id: the room id, e.g. `!abcdef:example.org`
 * @name: (nullable): its name, if it has one
 * @alias: (nullable): its canonical alias, if it has one
 *
 * One room the account is in.
 */
typedef struct {
    gchar *id;
    gchar *name;
    gchar *alias;
} ClawtMatrixRoom;

#define CLAWT_TYPE_MATRIX_ROOM (clawt_matrix_room_get_type())

GType clawt_matrix_room_get_type(void) G_GNUC_CONST;

ClawtMatrixRoom *clawt_matrix_room_copy(ClawtMatrixRoom *self);
void             clawt_matrix_room_free(ClawtMatrixRoom *self);

/**
 * clawt_matrix_room_describe:
 * @self: a #ClawtMatrixRoom
 *
 * What to show a person choosing rooms: the name if it has one, the
 * alias if not, and the id as a last resort.
 *
 * Returns: (transfer full): a label
 */
gchar *clawt_matrix_room_describe(ClawtMatrixRoom *self);

/**
 * clawt_matrix_cleartext_problem:
 * @url: a homeserver or a token endpoint
 *
 * An http URL whose host is not loopback. 127.0.0.0/8, ::1 and
 * localhost are loopback. https, and anything that is not http, has
 * no cleartext problem.
 *
 * Returns: (transfer none) (nullable): a static sentence, or %NULL
 * Since: 0.93.0
 */
const gchar *clawt_matrix_cleartext_problem(const gchar *url);

/*
 * Discovery and token documents are parsed on the daemon context.
 * Anything larger than this is refused before that parse.
 */
#define CLAWT_MATRIX_HTTP_BODY_MAX ((gsize)256 * 1024)

/**
 * clawt_matrix_same_origin:
 * @left: a URL
 * @right: a URL
 *
 * Same scheme, host and port. An omitted port matches the scheme
 * default, 443 for https and 80 for http. The path is not part of
 * the origin.
 *
 * Returns: %TRUE when both URLs have that origin
 * Since: 0.93.0
 */
gboolean clawt_matrix_same_origin(const gchar *left, const gchar *right);

/**
 * clawt_matrix_base_url:
 * @homeserver: whatever was typed into the homeserver field
 *
 * Normalises a homeserver into a base URL.
 *
 * People type `matrix.example.org`, `https://matrix.example.org/` and
 * `https://matrix.example.org/_matrix` interchangeably, and the first
 * two are the same server.  A missing scheme becomes https, a trailing
 * slash is dropped, and a path is refused rather than guessed at --
 * appending our own path to somebody's is how a request ends up at
 * `/_matrix/_matrix/client/v3/login`.  http is refused unless the host
 * is loopback, because a login token or a bearer must not cross the
 * network in the clear.
 *
 * Returns: (transfer full) (nullable): the base URL, or %NULL if it is
 *   not usable as one
 */
gchar *clawt_matrix_base_url(const gchar *homeserver);

/**
 * clawt_matrix_parse_login:
 * @json: a login response body
 * @error: (out) (optional): return location for a #GError
 *
 * Pure, so the shape of a real response can be asserted on without a
 * homeserver -- including the error shape, which is the half that
 * matters: a wrong password is an ordinary outcome and has to reach the
 * person as the server's own words.
 *
 * Returns: (transfer full) (nullable): the login, or %NULL
 */
ClawtMatrixLogin *clawt_matrix_parse_login(const gchar *json, GError **error);

/**
 * clawt_matrix_parse_joined_rooms:
 * @json: a `/joined_rooms` response body
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable) (element-type ClawtMatrixRoom): the
 *   rooms, with ids only
 */
GPtrArray *clawt_matrix_parse_joined_rooms(const gchar *json, GError **error);

/**
 * clawt_matrix_login_async:
 * @homeserver: the homeserver, in any of the forms people type
 * @user: the user id or its local part
 * @password: the password, used once and never stored
 * @device_name: (nullable): what to call this session on the account's device list
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it finishes
 * @user_data: data for @callback
 *
 * Exchanges a password for an access token.
 */
void clawt_matrix_login_async(const gchar         *homeserver,
                              const gchar         *user,
                              const gchar         *password,
                              const gchar         *device_name,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data);

/**
 * clawt_matrix_login_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the login
 */
ClawtMatrixLogin *clawt_matrix_login_finish(GAsyncResult  *result,
                                            GError       **error);

/**
 * clawt_matrix_rooms_async:
 * @homeserver: the homeserver
 * @access_token: a token for the account
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it finishes
 * @user_data: data for @callback
 *
 * Lists the rooms the account is joined to, with their names.
 *
 * Two round trips deep: the id list, then one name lookup per room.  A
 * room with no name is not an error -- a direct chat usually has none --
 * so a failed lookup leaves the id and carries on rather than failing
 * the whole listing for one room.
 */
void clawt_matrix_rooms_async(const gchar         *homeserver,
                              const gchar         *access_token,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data);

/**
 * clawt_matrix_rooms_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable) (element-type ClawtMatrixRoom): the rooms
 */
GPtrArray *clawt_matrix_rooms_finish(GAsyncResult *result, GError **error);

/**
 * clawt_matrix_send_text_async:
 * @homeserver: the homeserver, as typed
 * @access_token: the account's access token
 * @room_id: a Matrix room id (`!abc:example.org`)
 * @text: what to post
 * @txn_seed: (nullable): what the transaction id is made from; the
 *   same seed is the same transaction, so a retry posts once
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when the homeserver has answered
 * @user_data: for @callback
 *
 * Posts @text in @room_id as an `m.notice` -- the message type a bot
 * uses for what it reports rather than what it says, which clients draw
 * apart and other bots do not answer.
 *
 * Since: 0.33.0
 */
void clawt_matrix_send_text_async(const gchar         *homeserver,
                                  const gchar         *access_token,
                                  const gchar         *room_id,
                                  const gchar         *text,
                                  const gchar         *txn_seed,
                                  GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data);

/**
 * clawt_matrix_send_text_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE when the homeserver took the message
 *
 * Since: 0.33.0
 */
gboolean clawt_matrix_send_text_finish(GAsyncResult  *result,
                                       GError       **error);

/**
 * ClawtMatrixFlow:
 * @type: `password`, `sso` or `oidc`
 * @id: (nullable): the identity provider id, or the OIDC issuer
 * @name: (nullable): what to call this on a sign-in form
 * @brand: (nullable): the provider's brand, when it named one
 *
 * One way a homeserver is willing to sign a client in.
 *
 * Since: 0.93.0
 */
typedef struct _ClawtMatrixFlow ClawtMatrixFlow;
struct _ClawtMatrixFlow {
    gchar *type;
    gchar *id;
    gchar *name;
    gchar *brand;
};

#define CLAWT_TYPE_MATRIX_FLOW (clawt_matrix_flow_get_type())
GType clawt_matrix_flow_get_type(void) G_GNUC_CONST;
ClawtMatrixFlow *clawt_matrix_flow_copy(ClawtMatrixFlow *self);
void clawt_matrix_flow_free(ClawtMatrixFlow *self);

/**
 * ClawtMatrixDiscovery:
 * @flows: (element-type ClawtMatrixFlow): the ways in
 * @issuer: (nullable): the OIDC issuer, when one was published
 * @authorization_endpoint: (nullable): where to send the browser
 * @token_endpoint: (nullable): where a code is exchanged
 * @registration_endpoint: (nullable): where a public client registers
 *
 * What GET /_matrix/client/v3/login and the MSC3861 metadata said.
 *
 * Since: 0.93.0
 */
typedef struct _ClawtMatrixDiscovery ClawtMatrixDiscovery;
struct _ClawtMatrixDiscovery {
    GPtrArray *flows;
    gchar *issuer;
    gchar *authorization_endpoint;
    gchar *token_endpoint;
    gchar *registration_endpoint;
};

#define CLAWT_TYPE_MATRIX_DISCOVERY (clawt_matrix_discovery_get_type())
GType clawt_matrix_discovery_get_type(void) G_GNUC_CONST;
ClawtMatrixDiscovery *clawt_matrix_discovery_copy(ClawtMatrixDiscovery *self);
void clawt_matrix_discovery_free(ClawtMatrixDiscovery *self);

/**
 * clawt_matrix_parse_login_flows:
 * @json: a `/_matrix/client/v3/login` GET body
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the flows, with no OIDC metadata
 *
 * Since: 0.93.0
 */
ClawtMatrixDiscovery *clawt_matrix_parse_login_flows(const gchar *json,
                                                     GError **error);

/**
 * clawt_matrix_parse_auth_metadata:
 * @json: an MSC2965 auth-metadata or OpenID configuration body
 * @homeserver: the homeserver this document was fetched for
 * @error: (out) (optional): return location for a #GError
 *
 * Requires PKCE S256 and an issuer. The token endpoint and the
 * registration endpoint must share that issuer's origin. A public
 * endpoint must be https. http is accepted only when @homeserver
 * itself is loopback (127.0.0.0/8, localhost or ::1), which is what a
 * test homeserver is.
 *
 * Returns: (transfer full) (nullable): the endpoints, or %NULL when this
 *   document is not usable OIDC
 *
 * Since: 0.93.0
 */
ClawtMatrixDiscovery *clawt_matrix_parse_auth_metadata(const gchar *json,
                                                       const gchar *homeserver,
                                                       GError **error);

/**
 * clawt_matrix_parse_well_known_issuer:
 * @json: a `/.well-known/matrix/client` body
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the MSC2965 issuer
 *
 * Since: 0.93.0
 */
gchar *clawt_matrix_parse_well_known_issuer(const gchar *json,
                                            GError **error);

/**
 * clawt_matrix_sso_redirect_url:
 * @base: the homeserver base URL
 * @idp: (nullable): one identity provider id
 * @redirect_url: where the homeserver should send the browser back
 *
 * Returns: (transfer full): the `m.login.sso` redirect URL
 *
 * Since: 0.93.0
 */
gchar *clawt_matrix_sso_redirect_url(const gchar *base,
                                     const gchar *idp,
                                     const gchar *redirect_url);

/**
 * clawt_matrix_registration_redirect:
 * @redirect_uri: the loopback URI the browser will actually hit,
 *   including its ephemeral port
 *
 * RFC 8252 section 7.3: a native client registers the loopback redirect
 * without the port, so one registration serves whatever port this
 * sign-in bound.
 *
 * Returns: (transfer full) (nullable): the URI to register
 *
 * Since: 0.93.0
 */
gchar *clawt_matrix_registration_redirect(const gchar *redirect_uri);

/**
 * clawt_matrix_parse_client_id:
 * @json: a dynamic-registration response
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the client id
 *
 * Since: 0.93.0
 */
gchar *clawt_matrix_parse_client_id(const gchar *json, GError **error);

/**
 * clawt_matrix_parse_whoami:
 * @json: a `/account/whoami` body
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): user id and device id only
 *
 * Since: 0.93.0
 */
ClawtMatrixLogin *clawt_matrix_parse_whoami(const gchar *json,
                                            GError **error);

/**
 * clawt_matrix_device_id:
 *
 * Ten characters from A-Z and 0-9, for the `urn:matrix:client:device:`
 * scope.  A display id, not a secret.
 *
 * Returns: (transfer full) (nullable): the id
 *
 * Since: 0.93.0
 */
gchar *clawt_matrix_device_id(void);

/**
 * clawt_matrix_discover_async:
 * @homeserver: the homeserver, in any of the forms people type
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with a #ClawtMatrixDiscovery
 * @user_data: data for @callback
 *
 * Reads `/_matrix/client/v3/login`, then `/_matrix/client/v1/auth_metadata`,
 * then the unstable MSC2965 metadata, then `/.well-known/matrix/client`
 * and the issuer's OpenID configuration.
 *
 * A classic homeserver that has flows and no metadata still succeeds.
 * A Matrix Authentication Service that disables `/login` still succeeds
 * when metadata does.  Both failing is an error.
 *
 * Since: 0.93.0
 */
void clawt_matrix_discover_async(const gchar *homeserver,
                                 GCancellable *cancellable,
                                 GAsyncReadyCallback callback,
                                 gpointer user_data);

/**
 * clawt_matrix_discover_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): what the server published
 *
 * Since: 0.93.0
 */
ClawtMatrixDiscovery *clawt_matrix_discover_finish(GAsyncResult *result,
                                                   GError **error);

/**
 * clawt_matrix_login_token_async:
 * @homeserver: the homeserver
 * @login_token: the `loginToken` from an SSO redirect
 * @device_name: (nullable): the device list label
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with a #ClawtMatrixLogin
 * @user_data: data for @callback
 *
 * Posts `m.login.token`.  Finish it with clawt_matrix_login_finish().
 *
 * Since: 0.93.0
 */
void clawt_matrix_login_token_async(const gchar *homeserver,
                                    const gchar *login_token,
                                    const gchar *device_name,
                                    GCancellable *cancellable,
                                    GAsyncReadyCallback callback,
                                    gpointer user_data);

/**
 * clawt_matrix_register_async:
 * @registration_endpoint: the server's registration URL
 * @redirect_uri: the loopback URI, port already stripped
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the client id
 * @user_data: data for @callback
 *
 * Registers a public native client (RFC 7591), `token_endpoint_auth_method`
 * `none`.
 *
 * Since: 0.93.0
 */
void clawt_matrix_register_async(const gchar *registration_endpoint,
                                 const gchar *redirect_uri,
                                 GCancellable *cancellable,
                                 GAsyncReadyCallback callback,
                                 gpointer user_data);

/**
 * clawt_matrix_register_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the client id
 *
 * Since: 0.93.0
 */
gchar *clawt_matrix_register_finish(GAsyncResult *result, GError **error);

/**
 * clawt_matrix_whoami_async:
 * @homeserver: the homeserver
 * @access_token: a bearer token that must not be logged
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with a #ClawtMatrixLogin
 * @user_data: data for @callback
 *
 * GET `/_matrix/client/v3/account/whoami`.  The result has no access token.
 *
 * Since: 0.93.0
 */
void clawt_matrix_whoami_async(const gchar *homeserver,
                               const gchar *access_token,
                               GCancellable *cancellable,
                               GAsyncReadyCallback callback,
                               gpointer user_data);

/**
 * clawt_matrix_whoami_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the account
 *
 * Since: 0.93.0
 */
ClawtMatrixLogin *clawt_matrix_whoami_finish(GAsyncResult *result,
                                             GError **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtMatrixLogin, clawt_matrix_login_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtMatrixRoom, clawt_matrix_room_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtMatrixFlow, clawt_matrix_flow_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtMatrixDiscovery, clawt_matrix_discovery_free)

G_END_DECLS
