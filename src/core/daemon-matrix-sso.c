/*
 * daemon-matrix-sso.c - Matrix SSO and OIDC sign-in, and token refresh
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * matrix-glib is not linked. Decision 0b6f1393 keeps SQLCipher and
 * matrix-glib in the libreclaw executable only, never in clawtillad.
 * The HTTP here is clawtilla's own (clawt_http_session_new), and the
 * PKCE primitives are the ones connectors already use.
 *
 * Discovery, registration, the code exchange and whoami run as soup
 * async callbacks on the daemon context. auth_session() in
 * clawt-matrix-auth.c is a process-lifetime session created on the
 * first thread-default it sees; calling it from a worker would bind
 * that session to the worker. The refresh pass does not use it. It
 * copies secrets.dir and the margin, then a worker with a private
 * context and its own session renews each sidecar.
 *
 * The access-token file write is the same one a password login already
 * does on its completion callback. This file does not add a new
 * main-loop file write; it calls that store from the same sort of
 * callback. The loopback bind is synchronous in the handler, the way
 * connector.begin binds its redirect port.
 */

#include "clawtilla.h"
#include "clawt-http.h"

#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/* A finished sign-in nobody collected, dropped after this many seconds. */
#define MATRIX_FLOW_KEEP_SECONDS (600)

/* How long the loopback listener waits for the browser. */
#define MATRIX_REDIRECT_TIMEOUT_SECONDS (600)

/*
 * One browser sign-in. The access token and the refresh token live here
 * only until they are on disk; both are wiped before the config save
 * returns to the client.
 */
typedef struct {
    gchar           *id;
    ClawtDaemon     *daemon;                 /* unowned; the table owns us */
    gchar           *name;
    gchar           *agent_id;
    gchar           *homeserver;
    gchar           *method;                 /* "sso" or "oidc" */
    gchar           *idp;
    gchar           *state;
    gchar           *verifier;
    gchar           *redirect_uri;
    gchar           *authorization_endpoint;
    gchar           *token_endpoint;
    gchar           *registration_endpoint;
    gchar           *client_id;
    gchar           *device_id;              /* ours, for the scope */
    gchar           *device_id_out;          /* the server's, for the reply */
    gchar           *access_token;
    gchar           *refresh_token;
    gint64           expires_at;
    gchar           *user_id;
    gchar           *token_file;
    gchar           *error;
    GCancellable    *redirect_cancel;
    ClawtIpcPending *begin_pending;
    ClawtIpcPending *waiter;
    gboolean         published;
    gboolean         settled;
    gboolean         ok;
    gint64           settled_at;
} MatrixFlow;

/* A weak daemon plus the flow id. Never a raw MatrixFlow*: shutdown would use it after free. */
typedef struct {
    GWeakRef  daemon;
    gchar    *id;
} MatrixRef;

typedef struct {
    GWeakRef         daemon;
    ClawtIpcPending *pending;
} FlowsJob;

typedef struct {
    gchar  *secrets_dir;
    gint64  margin;
} MatrixRefreshJob;

typedef struct {
    GMainLoop *loop;
    GBytes    *body;
    GError    *error;
    gboolean   done;
} RefreshHttp;

static void on_redirected(GObject *source, GAsyncResult *result,
                          gpointer user_data);
static void on_oidc_discovered(GObject *source, GAsyncResult *result,
                               gpointer user_data);
static void on_registered(GObject *source, GAsyncResult *result,
                          gpointer user_data);
static void on_sso_logged_in(GObject *source, GAsyncResult *result,
                             gpointer user_data);
static void on_exchanged(GObject *source, GAsyncResult *result,
                         gpointer user_data);
static void on_whoami(GObject *source, GAsyncResult *result,
                      gpointer user_data);
static void on_matrix_saved(ClawtDaemon *self, const GError *refused,
                            gpointer data);
static gboolean matrix_bind_listener(MatrixFlow *flow,
                                     const gchar *code_query,
                                     GError **error);

static void matrix_flow_fail(MatrixFlow *flow, const gchar *message);
static void matrix_schedule_save(MatrixFlow *flow);

/* ── Wiping ──────────────────────────────────────────────────────── */

static void
wipe_clear(gchar **text)
{
    if (text == NULL || *text == NULL)
        return;

    memset((void *volatile)*text, 0, strlen(*text));
    g_free(*text);
    *text = NULL;
}

static void
wipe_text(gchar *text)
{
    if (text == NULL)
        return;

    memset((void *volatile)text, 0, strlen(text));
}

/* ── Flow table ──────────────────────────────────────────────────── */

static MatrixRef *
matrix_ref_new(ClawtDaemon *self, const gchar *id)
{
    MatrixRef *ref = g_new0(MatrixRef, 1);

    g_weak_ref_init(&ref->daemon, self);
    ref->id = g_strdup(id);

    return ref;
}

static void
matrix_ref_free(MatrixRef *ref)
{
    if (ref == NULL)
        return;

    g_weak_ref_clear(&ref->daemon);
    g_free(ref->id);
    g_free(ref);
}

/*
 * Does not answer a pending. Dispose has already cleared the IPC server
 * by the time finalize drops this table, and a respond there would touch
 * a client whose server pointer is gone. An in-flight sign-in that
 * nobody is waiting on is dropped the way a connector flow is.
 */
static void
matrix_flow_free(MatrixFlow *flow)
{
    if (flow == NULL)
        return;

    wipe_clear(&flow->state);
    wipe_clear(&flow->verifier);
    wipe_clear(&flow->access_token);
    wipe_clear(&flow->refresh_token);

    if (flow->redirect_cancel != NULL) {
        g_cancellable_cancel(flow->redirect_cancel);
        g_clear_object(&flow->redirect_cancel);
    }

    g_free(flow->id);
    g_free(flow->name);
    g_free(flow->agent_id);
    g_free(flow->homeserver);
    g_free(flow->method);
    g_free(flow->idp);
    g_free(flow->redirect_uri);
    g_free(flow->authorization_endpoint);
    g_free(flow->token_endpoint);
    g_free(flow->registration_endpoint);
    g_free(flow->client_id);
    g_free(flow->device_id);
    g_free(flow->device_id_out);
    g_free(flow->user_id);
    g_free(flow->token_file);
    g_free(flow->error);
    g_free(flow);
}

static void
matrix_flows_ensure(ClawtDaemon *self)
{
    if (self->matrix_flows != NULL)
        return;

    self->matrix_flows = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)matrix_flow_free);
}

static void
matrix_sweep(ClawtDaemon *self)
{
    GHashTableIter iter;
    gpointer value;
    gint64 now;

    if (self->matrix_flows == NULL)
        return;

    now = g_get_real_time() / G_USEC_PER_SEC;
    g_hash_table_iter_init(&iter, self->matrix_flows);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        MatrixFlow *flow = value;

        if (flow->settled && now - flow->settled_at > MATRIX_FLOW_KEEP_SECONDS)
            g_hash_table_iter_remove(&iter);
    }
}

static MatrixFlow *
matrix_flow_lookup(ClawtDaemon *self, const gchar *id)
{
    if (self == NULL || self->matrix_flows == NULL || id == NULL)
        return NULL;

    return g_hash_table_lookup(self->matrix_flows, id);
}

/*
 * Answers whoever is waiting and drops the flow, unless the URL was
 * already handed out and nobody has asked for the result yet. That case
 * stays, failed, so a later await can still report it.
 *
 * Unpublished and with no pending: the handler itself returns the error
 * (SSO bind failed before the reply). Removing here is what frees the
 * listener.
 */
static void
matrix_flow_fail(MatrixFlow *flow, const gchar *message)
{
    ClawtDaemon *daemon;
    ClawtIpcPending *begin;
    ClawtIpcPending *waiter;
    g_autofree gchar *id = NULL;
    g_autofree gchar *text = NULL;
    gboolean published;

    if (flow == NULL)
        return;

    daemon = flow->daemon;
    id = g_strdup(flow->id);
    text = g_strdup(message != NULL ? message : "the sign-in failed");
    g_free(flow->error);
    flow->error = g_strdup(text);
    begin = g_steal_pointer(&flow->begin_pending);
    waiter = g_steal_pointer(&flow->waiter);
    published = flow->published;

    if (begin != NULL)
        clawt_ipc_pending_respond(
            begin,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(begin),
                                CLAWT_ERROR_AUTH, text));

    if (waiter != NULL)
        clawt_ipc_pending_respond(
            waiter,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(waiter),
                                CLAWT_ERROR_AUTH, text));

    if (begin != NULL || waiter != NULL || !published) {
        if (daemon->matrix_flows != NULL)
            g_hash_table_remove(daemon->matrix_flows, id);
        return;
    }

    flow->settled = TRUE;
    flow->ok = FALSE;
    flow->settled_at = g_get_real_time() / G_USEC_PER_SEC;
}

static JsonNode *
matrix_result_node(MatrixFlow *flow, JsonNode *request)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);

    /*
     * Only the fields a client needs to show. The access token and the
     * refresh token are files on the daemon; a reply that carried either
     * would put a live credential in every client and in its log.
     */
    if (flow->user_id != NULL)
        clawt_daemon_add_string_member(builder, "user_id", flow->user_id);

    if (flow->device_id_out != NULL)
        clawt_daemon_add_string_member(builder, "device_id",
                                       flow->device_id_out);

    if (flow->token_file != NULL)
        clawt_daemon_add_string_member(builder, "token_file",
                                       flow->token_file);

    if (flow->method != NULL)
        clawt_daemon_add_string_member(builder, "method", flow->method);

    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

static void
matrix_flow_succeed(MatrixFlow *flow)
{
    ClawtIpcPending *waiter = g_steal_pointer(&flow->waiter);
    g_autofree gchar *id = g_strdup(flow->id);

    if (waiter != NULL) {
        JsonNode *reply = matrix_result_node(
            flow, clawt_ipc_pending_get_request(waiter));

        clawt_ipc_pending_respond(waiter, reply);
        g_hash_table_remove(flow->daemon->matrix_flows, id);
        return;
    }

    flow->settled = TRUE;
    flow->ok = TRUE;
    flow->settled_at = g_get_real_time() / G_USEC_PER_SEC;
}

static JsonNode *
matrix_begin_node(MatrixFlow *flow, JsonNode *request, const gchar *url)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    clawt_daemon_add_string_member(builder, "flow", flow->id);
    clawt_daemon_add_string_member(builder, "method", flow->method);
    clawt_daemon_add_string_member(builder, "authorize_url", url);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* ── Storing the credential ──────────────────────────────────────── */

static gchar *
sidecar_json(const gchar *refresh, gint64 expires_at,
             const gchar *endpoint, const gchar *client_id)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "refresh_token");
    json_builder_add_string_value(builder, refresh);
    json_builder_set_member_name(builder, "expires_at");
    json_builder_add_int_value(builder, expires_at);
    json_builder_set_member_name(builder, "token_endpoint");
    json_builder_add_string_value(builder,
                                  endpoint != NULL ? endpoint : "");
    json_builder_set_member_name(builder, "client_id");
    json_builder_add_string_value(builder,
                                  client_id != NULL ? client_id : "");
    json_builder_end_object(builder);

    root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);

    return json_generator_to_data(generator, NULL);
}

gboolean
clawt_daemon_matrix_store(ClawtDaemon *self, const gchar *name,
                          const gchar *agent_id, const gchar *homeserver,
                          ClawtMatrixLogin *session,
                          const gchar *token_endpoint,
                          const gchar *client_id, gchar **token_path_out,
                          GError **error)
{
    g_autofree gchar *secrets_dir = NULL;
    g_autofree gchar *file_name = NULL;
    g_autofree gchar *token_path = NULL;
    ClawtIntegrationConfig *instance;

    if (token_path_out != NULL)
        *token_path_out = NULL;

    if (session == NULL || session->access_token == NULL ||
        session->access_token[0] == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                            "the homeserver returned no access token");
        return FALSE;
    }

    instance = clawt_config_get_integration(self->config, name);

    if (instance == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "that integration was removed while signing in");
        return FALSE;
    }

    secrets_dir = clawt_config_get_path_value(self->config, "secrets.dir");

    if (!clawt_ensure_dir(secrets_dir, 0700, error))
        return FALSE;

    /*
     * Folded the way a password login folds the name: an integration
     * name comes from a file somebody edits, and a separator in it would
     * put the token outside the 0700 directory.
     */
    file_name = (agent_id != NULL)
        ? g_strdup_printf("%s-%s-matrix-token", name, agent_id)
        : g_strdup_printf("%s-matrix-token", name);
    g_strdelimit(file_name, "/\\ \t", '_');
    token_path = g_build_filename(secrets_dir, file_name, NULL);

    if (!clawt_write_file_atomic(token_path, session->access_token, -1,
                                 0600, FALSE, error))
        return FALSE;

    /*
     * The sidecar is written before the config names the access file.
     * A failure here leaves the config pointing at the previous login,
     * not at a token whose refresh half never landed. A password
     * response can carry a refresh token; without a token endpoint
     * there is nothing to refresh it with, so it is not stored.
     */
    if (session->refresh_token != NULL && session->refresh_token[0] != '\0' &&
        token_endpoint != NULL && token_endpoint[0] != '\0') {
        g_autofree gchar *side_path = g_strdup_printf("%s.refresh",
                                                      token_path);
        g_autofree gchar *json = sidecar_json(session->refresh_token,
                                              session->expires_at,
                                              token_endpoint, client_id);
        gboolean wrote;

        wrote = clawt_write_file_atomic(side_path, json, -1, 0600, FALSE,
                                        error);
        wipe_text(json);

        if (!wrote)
            return FALSE;
    }

    clawt_integration_config_set_string(instance, agent_id, "homeserver",
                                        homeserver);

    if (session->user_id != NULL)
        clawt_integration_config_set_string(instance, agent_id, "user_id",
                                            session->user_id);

    clawt_integration_config_set_secret(instance, agent_id, "access_token",
                                        CLAWT_SECRET_BACKEND_FILE, file_name);

    if (token_path_out != NULL)
        *token_path_out = g_steal_pointer(&token_path);

    return TRUE;
}

/* ── After the browser comes back ────────────────────────────────── */

static void
matrix_schedule_save(MatrixFlow *flow)
{
    ClawtDaemon *daemon = flow->daemon;
    ClawtDaemonSaving *saving;
    GError *error = NULL;
    MatrixRef *ref;

    saving = clawt_daemon_saving_begin(daemon);

    if (!clawt_config_save(daemon->config, &error)) {
        clawt_daemon_saving_end(daemon, saving, NULL, NULL, NULL);
        matrix_flow_fail(flow, error->message);
        g_clear_error(&error);
        return;
    }

    clawt_daemon_reload_after_save_emit(daemon, "integration.changed",
                                        flow->name, NULL);
    ref = matrix_ref_new(daemon, flow->id);
    clawt_daemon_saving_end(daemon, saving, on_matrix_saved, ref,
                            (GDestroyNotify)matrix_ref_free);
}

static void
on_matrix_saved(ClawtDaemon *self, const GError *refused, gpointer data)
{
    MatrixRef *ref = data;
    MatrixFlow *flow = matrix_flow_lookup(self, ref->id);

    if (flow == NULL)
        return;

    if (refused != NULL) {
        matrix_flow_fail(flow, refused->message);
        return;
    }

    matrix_flow_succeed(flow);
}

static void
matrix_stored(MatrixFlow *flow, ClawtMatrixLogin *session,
              const gchar *token_endpoint, const gchar *client_id)
{
    g_autofree gchar *token_path = NULL;
    g_autoptr(GError) error = NULL;

    if (!clawt_daemon_matrix_store(flow->daemon, flow->name, flow->agent_id,
                                   flow->homeserver, session, token_endpoint,
                                   client_id, &token_path, &error)) {
        clawt_matrix_login_free(session);
        matrix_flow_fail(flow, error->message);
        return;
    }

    g_free(flow->user_id);
    flow->user_id = g_strdup(session->user_id);
    g_free(flow->device_id_out);
    flow->device_id_out = g_strdup(session->device_id);
    g_free(flow->token_file);
    flow->token_file = g_steal_pointer(&token_path);
    clawt_matrix_login_free(session);

    /*
     * The save callback only needs the reply fields. The secrets are
     * already on disk.
     */
    wipe_clear(&flow->access_token);
    wipe_clear(&flow->refresh_token);
    wipe_clear(&flow->verifier);
    wipe_clear(&flow->state);
    matrix_schedule_save(flow);
}

static void
on_whoami(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autoptr(ClawtMatrixLogin) who = NULL;
    g_autoptr(GError) error = NULL;
    ClawtMatrixLogin *session;

    (void)source;
    matrix_ref_free(ref);

    who = clawt_matrix_whoami_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return;

    if (who == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "whoami failed");
        return;
    }

    /*
     * The token response has no Matrix user id. whoami does. The device
     * id in the reply is the server's when it sent one, otherwise the
     * one we put in the scope.
     */
    session = g_new0(ClawtMatrixLogin, 1);
    session->access_token = g_strdup(flow->access_token);
    session->refresh_token = g_strdup(flow->refresh_token);
    session->expires_at = flow->expires_at;
    session->user_id = g_strdup(who->user_id);
    session->device_id = g_strdup(
        (who->device_id != NULL && who->device_id[0] != '\0')
            ? who->device_id : flow->device_id);
    matrix_stored(flow, session, flow->token_endpoint, flow->client_id);
}

static void
on_exchanged(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(GError) error = NULL;

    (void)source;
    matrix_ref_free(ref);

    token = clawt_oauth_exchange_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return;

    if (token == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "the token endpoint refused");
        return;
    }

    wipe_clear(&flow->access_token);
    wipe_clear(&flow->refresh_token);
    flow->access_token = g_strdup(token->access_token);
    flow->refresh_token = g_strdup(token->refresh_token);
    flow->expires_at = token->expires_at;

    clawt_matrix_whoami_async(flow->homeserver, flow->access_token, NULL,
                              on_whoami, matrix_ref_new(self, flow->id));
}

static void
on_sso_logged_in(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    ClawtMatrixLogin *session;
    g_autoptr(GError) error = NULL;

    (void)source;
    matrix_ref_free(ref);

    session = clawt_matrix_login_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL) {
        clawt_matrix_login_free(session);
        return;
    }

    if (session == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "the homeserver refused the "
                                              "login token");
        return;
    }

    /* No token endpoint: a Matrix refresh token from SSO is not renewed. */
    matrix_stored(flow, session, NULL, NULL);
}

static void
on_registered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autofree gchar *client_id = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *challenge = NULL;
    g_autofree gchar *scope = NULL;
    g_autofree gchar *nonce = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *full = NULL;
    ClawtIpcPending *begin;
    JsonNode *request;

    (void)source;
    matrix_ref_free(ref);

    client_id = clawt_matrix_register_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return;

    if (client_id == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "registration failed");
        return;
    }

    flow->client_id = g_steal_pointer(&client_id);
    nonce = clawt_oauth_pkce_verifier();
    challenge = clawt_oauth_pkce_challenge(flow->verifier);

    if (nonce == NULL || challenge == NULL) {
        matrix_flow_fail(flow, "this machine has no usable randomness, and "
                               "a guessable verifier is no protection at all");
        return;
    }

    scope = g_strdup_printf("urn:matrix:client:api:* "
                            "urn:matrix:client:device:%s",
                            flow->device_id);
    url = clawt_oauth_authorize_url(flow->authorization_endpoint,
                                    flow->client_id, flow->redirect_uri,
                                    scope, flow->state, challenge, NULL);

    if (url == NULL) {
        matrix_flow_fail(flow, "the authorization endpoint is not a URL");
        return;
    }

    /*
     * The verifier alphabet is unreserved, so the nonce needs no
     * escaping. authorize_url already opened the query.
     */
    full = g_strdup_printf("%s&nonce=%s&response_mode=query", url, nonce);
    wipe_text(nonce);

    begin = g_steal_pointer(&flow->begin_pending);
    request = clawt_ipc_pending_get_request(begin);
    flow->published = TRUE;
    clawt_ipc_pending_respond(begin, matrix_begin_node(flow, request, full));
}

static void
on_oidc_discovered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autoptr(ClawtMatrixDiscovery) found = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *registered = NULL;

    (void)source;
    matrix_ref_free(ref);

    found = clawt_matrix_discover_finish(result, &error);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return;

    if (found == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "the homeserver published no "
                                              "sign-in flows");
        return;
    }

    flow->authorization_endpoint = g_strdup(found->authorization_endpoint);
    flow->token_endpoint = g_strdup(found->token_endpoint);
    flow->registration_endpoint = g_strdup(found->registration_endpoint);

    if (flow->authorization_endpoint == NULL ||
        flow->token_endpoint == NULL) {
        matrix_flow_fail(flow, "this server published no OIDC authorization "
                               "and token endpoints");
        return;
    }

    /*
     * Bind before registration so the URI we register is the one the
     * listener actually has, with the port stripped for loopback.
     * Port 0 means the callback already failed the flow.
     */
    if (!matrix_bind_listener(flow, NULL, NULL))
        return;

    registered = clawt_matrix_registration_redirect(flow->redirect_uri);

    if (flow->registration_endpoint == NULL ||
        flow->registration_endpoint[0] == '\0') {
        matrix_flow_fail(flow, "this server publishes no registration "
                               "endpoint, and clawtilla has no client id "
                               "to reuse");
        return;
    }

    clawt_matrix_register_async(flow->registration_endpoint, registered,
                                NULL, on_registered,
                                matrix_ref_new(self, flow->id));
}

static void
on_redirected(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    g_autofree gchar *id = g_strdup(ref->id);
    MatrixFlow *flow;
    g_autofree gchar *code = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *device = NULL;

    (void)source;
    code = clawt_oauth_await_redirect_finish(result, &error);
    flow = matrix_flow_lookup(self, id);
    matrix_ref_free(ref);

    if (flow == NULL)
        return;

    /*
     * Unref, do not cancel. The wait already finished; cancelling it
     * from its own callback would re-enter the failure path.
     */
    g_clear_object(&flow->redirect_cancel);

    if (code == NULL) {
        matrix_flow_fail(flow, error != NULL ? error->message
                                            : "the browser did not come back");
        return;
    }

    if (g_strcmp0(flow->method, "sso") == 0) {
        device = g_strdup_printf("clawtilla (%s)",
                                 flow->agent_id != NULL ? flow->agent_id
                                                        : flow->name);
        clawt_matrix_login_token_async(flow->homeserver, code, device, NULL,
                                       on_sso_logged_in,
                                       matrix_ref_new(self, flow->id));
        wipe_text(code);
        return;
    }

    clawt_oauth_exchange_async(flow->token_endpoint, flow->client_id, NULL,
                               code, flow->redirect_uri, flow->verifier,
                               NULL, FALSE, NULL, on_exchanged,
                               matrix_ref_new(self, flow->id));
    wipe_text(code);
}

/*
 * Listens on 127.0.0.1:<kernel port>. On failure the flow has already
 * been failed and removed; the caller must not touch it.
 *
 * @code_query NULL reads `code` (OIDC). "loginToken" is the SSO redirect.
 */
static gboolean
matrix_bind_listener(MatrixFlow *flow, const gchar *code_query,
                     GError **error)
{
    guint port = 0;

    flow->state = clawt_oauth_pkce_verifier();

    if (g_strcmp0(flow->method, "oidc") == 0)
        flow->verifier = clawt_oauth_pkce_verifier();

    if (flow->state == NULL ||
        (g_strcmp0(flow->method, "oidc") == 0 && flow->verifier == NULL)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "this machine has no usable randomness, and a "
                            "guessable verifier is no protection at all");
        matrix_flow_fail(flow, "this machine has no usable randomness, and "
                               "a guessable verifier is no protection at all");
        return FALSE;
    }

    flow->redirect_cancel = g_cancellable_new();
    clawt_oauth_await_redirect_ex_async(
        &port, flow->state, code_query, MATRIX_REDIRECT_TIMEOUT_SECONDS,
        flow->redirect_cancel, on_redirected,
        matrix_ref_new(flow->daemon, flow->id));

    /* The callback ran inside the bind and already removed the flow. */
    if (port == 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "cannot listen on 127.0.0.1 for the browser "
                            "redirect");
        return FALSE;
    }

    flow->redirect_uri = g_strdup_printf("http://127.0.0.1:%u/callback",
                                         port);

    return TRUE;
}

/* ── IPC ─────────────────────────────────────────────────────────── */

static void
flows_job_free(FlowsJob *job)
{
    if (job == NULL)
        return;

    g_weak_ref_clear(&job->daemon);
    g_free(job);
}

static void
add_flow_json(JsonBuilder *builder, const gchar *type, const gchar *id,
              const gchar *name, const gchar *brand)
{
    json_builder_begin_object(builder);

    if (type != NULL)
        clawt_daemon_add_string_member(builder, "type", type);

    if (id != NULL)
        clawt_daemon_add_string_member(builder, "id", id);

    if (name != NULL)
        clawt_daemon_add_string_member(builder, "name", name);

    if (brand != NULL)
        clawt_daemon_add_string_member(builder, "brand", brand);

    json_builder_end_object(builder);
}

static void
add_password_flow(JsonBuilder *builder)
{
    add_flow_json(builder, "password", NULL, "Password", NULL);
}

static void
on_flows(GObject *source, GAsyncResult *result, gpointer user_data)
{
    FlowsJob *job = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&job->daemon);
    g_autoptr(ClawtMatrixDiscovery) found = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    ClawtIpcPending *pending;
    JsonNode *request;
    guint i;

    (void)source;
    found = clawt_matrix_discover_finish(result, &error);

    /*
     * Dispose clears the IPC server before finalize. A discovery that
     * lands after that has nobody to answer.
     */
    if (self == NULL || self->ipc_server == NULL) {
        flows_job_free(job);
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "flows");
    json_builder_begin_array(builder);

    if (found != NULL) {
        for (i = 0; i < found->flows->len; i++) {
            ClawtMatrixFlow *item = g_ptr_array_index(found->flows, i);

            add_flow_json(builder, item->type, item->id, item->name,
                          item->brand);
        }
    } else {
        /*
         * Discovery failed. The form still offers password; the password
         * login itself does not repeat these GETs.
         */
        add_password_flow(builder);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    pending = g_steal_pointer(&job->pending);
    request = clawt_ipc_pending_get_request(pending);
    clawt_ipc_pending_respond(
        pending,
        clawt_ipc_response_new(request, json_builder_get_root(builder)));
    flows_job_free(job);
}

/*
 * The integration, the homeserver and the agent, or an error node.
 * The string outs point at the payload or the config; the caller copies
 * them before returning to the loop.
 */
static JsonNode *
matrix_target(ClawtDaemon *self, JsonNode *request, JsonObject *payload,
              const gchar **name_out, const gchar **homeserver_out,
              const gchar **agent_out)
{
    const gchar *name = clawt_ipc_payload_string(payload, "integration");
    const gchar *homeserver = clawt_ipc_payload_string(payload, "homeserver");
    const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
    ClawtIntegrationConfig *instance = (name != NULL)
        ? clawt_config_get_integration(self->config, name) : NULL;

    if (instance == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "there is no integration called that");

    if (homeserver == NULL)
        homeserver = clawt_integration_config_get_string(instance, agent_id,
                                                         "homeserver");

    if (agent_id != NULL) {
        if (!clawt_is_valid_id(agent_id))
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "that is not an agent id");

        if (clawt_agent_manager_get(self->agents, agent_id) == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no agent called that");
    }

    if (homeserver == NULL || homeserver[0] == '\0')
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "a homeserver is needed");

    *name_out = name;
    *homeserver_out = homeserver;
    *agent_out = agent_id;

    return NULL;
}

static MatrixFlow *
matrix_flow_start(ClawtDaemon *self, const gchar *name,
                  const gchar *agent_id, const gchar *homeserver,
                  const gchar *method, const gchar *idp)
{
    MatrixFlow *flow = g_new0(MatrixFlow, 1);

    flow->id = g_uuid_string_random();
    flow->daemon = self;
    flow->name = g_strdup(name);
    flow->agent_id = g_strdup(agent_id);
    flow->homeserver = g_strdup(homeserver);
    flow->method = g_strdup(method);
    flow->idp = g_strdup(idp);
    flow->device_id = clawt_matrix_device_id();

    if (flow->id == NULL || flow->device_id == NULL) {
        matrix_flow_free(flow);
        return NULL;
    }

    matrix_flows_ensure(self);
    g_hash_table_insert(self->matrix_flows, g_strdup(flow->id), flow);

    return flow;
}

JsonNode *
clawt_daemon_matrix_flows(ClawtDaemon *self, JsonNode *request,
                          JsonObject *payload)
{
    const gchar *name = NULL;
    const gchar *homeserver = NULL;
    const gchar *agent_id = NULL;
    JsonNode *refused;
    ClawtIpcPending *pending;
    FlowsJob *job;

    matrix_sweep(self);
    refused = matrix_target(self, request, payload, &name, &homeserver,
                            &agent_id);

    if (refused != NULL)
        return refused;

    pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (pending == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "this request cannot be answered later");

    job = g_new0(FlowsJob, 1);
    g_weak_ref_init(&job->daemon, self);
    job->pending = pending;
    clawt_matrix_discover_async(homeserver, NULL, on_flows, job);

    return NULL;
}

JsonNode *
clawt_daemon_matrix_browser_login(ClawtDaemon *self, JsonNode *request,
                                  JsonObject *payload)
{
    const gchar *name = NULL;
    const gchar *homeserver = NULL;
    const gchar *agent_id = NULL;
    const gchar *method = clawt_ipc_payload_string(payload, "flow");
    const gchar *idp = clawt_ipc_payload_string(payload, "idp");
    JsonNode *refused;
    MatrixFlow *flow;
    g_autoptr(GError) error = NULL;

    matrix_sweep(self);

    if (g_strcmp0(method, "sso") != 0 && g_strcmp0(method, "oidc") != 0)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "flow is sso or oidc");

    refused = matrix_target(self, request, payload, &name, &homeserver,
                            &agent_id);

    if (refused != NULL)
        return refused;

    flow = matrix_flow_start(self, name, agent_id, homeserver, method, idp);

    if (flow == NULL)
        return clawt_ipc_error_new(
            request, CLAWT_ERROR_FAILED,
            "this machine has no usable randomness, and a guessable "
            "verifier is no protection at all");

    if (g_strcmp0(method, "sso") == 0) {
        g_autofree gchar *base = NULL;
        g_autofree gchar *callback = NULL;
        g_autofree gchar *url = NULL;

        /*
         * Not deferred. The listener is up before the URL is returned,
         * so a fast browser is not redirected at a closed port.
         */
        if (!matrix_bind_listener(flow, "loginToken", &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        base = clawt_matrix_base_url(flow->homeserver);
        callback = g_strdup_printf("%s?state=%s", flow->redirect_uri,
                                   flow->state);
        url = (base != NULL)
            ? clawt_matrix_sso_redirect_url(base, flow->idp, callback)
            : NULL;

        if (url == NULL) {
            matrix_flow_fail(flow, "that homeserver is not an address");
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "that homeserver is not an address");
        }

        flow->published = TRUE;

        return matrix_begin_node(flow, request, url);
    }

    flow->begin_pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (flow->begin_pending == NULL) {
        g_hash_table_remove(self->matrix_flows, flow->id);
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "this request cannot be answered later");
    }

    clawt_matrix_discover_async(flow->homeserver, NULL, on_oidc_discovered,
                                matrix_ref_new(self, flow->id));

    return NULL;
}

JsonNode *
clawt_daemon_matrix_await(ClawtDaemon *self, JsonNode *request,
                          JsonObject *payload)
{
    const gchar *id = clawt_ipc_payload_string(payload, "flow");
    MatrixFlow *flow;
    g_autofree gchar *user_id = NULL;
    g_autofree gchar *device_id = NULL;
    g_autofree gchar *token_file = NULL;
    g_autofree gchar *method = NULL;
    g_autofree gchar *message = NULL;
    gboolean ok;

    matrix_sweep(self);
    flow = matrix_flow_lookup(self, id);

    if (flow == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "there is no sign-in with that id");

    if (flow->settled) {
        ok = flow->ok;
        user_id = g_strdup(flow->user_id);
        device_id = g_strdup(flow->device_id_out);
        token_file = g_strdup(flow->token_file);
        method = g_strdup(flow->method);
        message = g_strdup(flow->error);
        g_hash_table_remove(self->matrix_flows, id);

        if (!ok)
            return clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
                                       message != NULL
                                           ? message
                                           : "the sign-in failed");

        flow = NULL;
        {
            g_autoptr(JsonBuilder) builder = json_builder_new();

            json_builder_begin_object(builder);

            if (user_id != NULL)
                clawt_daemon_add_string_member(builder, "user_id", user_id);

            if (device_id != NULL)
                clawt_daemon_add_string_member(builder, "device_id",
                                               device_id);

            if (token_file != NULL)
                clawt_daemon_add_string_member(builder, "token_file",
                                               token_file);

            if (method != NULL)
                clawt_daemon_add_string_member(builder, "method", method);

            json_builder_end_object(builder);

            return clawt_ipc_response_new(request,
                                          json_builder_get_root(builder));
        }
    }

    if (flow->waiter != NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "a client is already waiting on this "
                                   "sign-in");

    flow->waiter = clawt_ipc_server_defer(self->ipc_server, request);

    if (flow->waiter == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "this request cannot be answered later");

    return NULL;
}

void
clawt_daemon_matrix_shutdown(ClawtDaemon *self)
{
    g_clear_pointer(&self->matrix_flows, g_hash_table_unref);
}

/* ── Refresh, off the daemon thread ──────────────────────────────── */

static gboolean
sidecar_read(const gchar *path, gchar **refresh, gint64 *expires,
             gchar **endpoint, gchar **client_id, GError **error)
{
    g_autofree gchar *text = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonNode *root;
    JsonObject *object;

    *refresh = NULL;
    *expires = 0;
    *endpoint = NULL;
    *client_id = NULL;

    if (!g_file_get_contents(path, &text, NULL, error))
        return FALSE;

    if (!json_parser_load_from_data(parser, text, -1, error)) {
        wipe_text(text);
        return FALSE;
    }

    wipe_text(text);
    root = json_parser_get_root(parser);

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the refresh file is not an object");
        return FALSE;
    }

    object = json_node_get_object(root);

    if (json_object_has_member(object, "refresh_token") &&
        json_object_get_member(object, "refresh_token") != NULL &&
        json_node_get_value_type(
            json_object_get_member(object, "refresh_token")) == G_TYPE_STRING)
        *refresh = g_strdup(json_object_get_string_member(object,
                                                          "refresh_token"));

    if (json_object_has_member(object, "expires_at"))
        *expires = json_object_get_int_member(object, "expires_at");

    if (json_object_has_member(object, "token_endpoint") &&
        json_object_get_member(object, "token_endpoint") != NULL &&
        json_node_get_value_type(
            json_object_get_member(object, "token_endpoint")) == G_TYPE_STRING)
        *endpoint = g_strdup(json_object_get_string_member(object,
                                                           "token_endpoint"));

    if (json_object_has_member(object, "client_id") &&
        json_object_get_member(object, "client_id") != NULL &&
        json_node_get_value_type(
            json_object_get_member(object, "client_id")) == G_TYPE_STRING)
        *client_id = g_strdup(json_object_get_string_member(object,
                                                            "client_id"));

    return TRUE;
}

static void
on_refresh_body(GObject *source, GAsyncResult *result, gpointer user_data)
{
    RefreshHttp *http = user_data;

    http->body = clawt_http_send_and_read_finish(SOUP_SESSION(source), result,
                                                 &http->error);
    http->done = TRUE;

    if (g_main_loop_is_running(http->loop))
        g_main_loop_quit(http->loop);
}

/*
 * One POST on the worker's own session. The body is the caller's; this
 * does not log it. A non-200 is a status, not a body: a token endpoint
 * can echo the refresh token in an error document.
 */
static gboolean
refresh_post(SoupSession *session, GMainLoop *loop, const gchar *url,
             const gchar *form, guint *status, gchar **text, GError **error)
{
    SoupMessage *message;
    g_autoptr(GBytes) bytes = NULL;
    RefreshHttp http;
    gsize length = 0;
    const gchar *data;

    *status = 0;
    *text = NULL;
    message = clawt_http_message_new("POST", url,
                                     CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (message == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "the token endpoint is not a URL");
        return FALSE;
    }

    bytes = g_bytes_new(form, strlen(form));
    soup_message_set_request_body_from_bytes(
        message, "application/x-www-form-urlencoded", bytes);

    memset(&http, 0, sizeof(http));
    http.loop = loop;
    soup_session_send_and_read_async(session, message, G_PRIORITY_DEFAULT,
                                     NULL, on_refresh_body, &http);

    if (!http.done)
        g_main_loop_run(loop);

    *status = soup_message_get_status(message);
    g_object_unref(message);

    if (http.error != NULL) {
        g_propagate_error(error, http.error);
        g_bytes_unref(http.body);
        return FALSE;
    }

    data = g_bytes_get_data(http.body, &length);
    *text = g_strndup(data != NULL ? data : "", length);
    g_bytes_unref(http.body);

    return TRUE;
}

static void
refresh_one(SoupSession *session, GMainLoop *loop, const gchar *side_path,
            gint64 margin, gint64 now)
{
    g_autofree gchar *refresh = NULL;
    g_autofree gchar *endpoint = NULL;
    g_autofree gchar *client_id = NULL;
    g_autofree gchar *access_path = NULL;
    g_autofree gchar *form = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *json = NULL;
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *base = NULL;
    const gchar *next_refresh;
    gint64 expires = 0;
    guint status = 0;
    gsize side_len;

    base = g_path_get_basename(side_path);

    if (!sidecar_read(side_path, &refresh, &expires, &endpoint, &client_id,
                      &error)) {
        g_warning("matrix refresh: %s could not be read", base);
        return;
    }

    /* 0 means the access token does not expire. Leave it. */
    if (expires == 0 || refresh == NULL || refresh[0] == '\0')
        return;

    if (now + margin < expires)
        return;

    if (endpoint == NULL || endpoint[0] == '\0' || client_id == NULL ||
        client_id[0] == '\0') {
        g_warning("matrix refresh: %s has no client id or token endpoint",
                  base);
        return;
    }

    form = clawt_oauth_refresh_body(client_id, NULL, refresh, NULL);

    if (!refresh_post(session, loop, endpoint, form, &status, &text, &error) ||
        status != SOUP_STATUS_OK) {
        /*
         * The previous files stay. Logging the body would log the
         * refresh token when a server echoes it.
         */
        if (error != NULL)
            g_warning("matrix refresh: %s failed (%s)", base,
                      error->message);
        else
            g_warning("matrix refresh: %s answered %u", base, status);

        wipe_text(form);
        wipe_text(text);
        return;
    }

    wipe_text(form);
    token = clawt_oauth_token_parse(text, -1, now, &error);
    wipe_text(text);

    if (token == NULL || token->access_token == NULL) {
        g_warning("matrix refresh: %s answer had no access token", base);
        return;
    }

    side_len = strlen(side_path);

    if (side_len <= strlen(".refresh"))
        return;

    access_path = g_strndup(side_path, side_len - strlen(".refresh"));
    next_refresh = (token->refresh_token != NULL &&
                    token->refresh_token[0] != '\0')
        ? token->refresh_token : refresh;
    json = sidecar_json(next_refresh, token->expires_at, endpoint, client_id);

    /*
     * Sidecar first. If this write fails, the old refresh token and the
     * old access token are still the pair the server issued.
     */
    if (!clawt_write_file_atomic(side_path, json, -1, 0600, FALSE, &error)) {
        g_warning("matrix refresh: %s sidecar was not replaced", base);
        wipe_text(json);
        return;
    }

    wipe_text(json);

    if (!clawt_write_file_atomic(access_path, token->access_token, -1, 0600,
                                 FALSE, &error))
        g_warning("matrix refresh: %s access token was not replaced", base);
}

gboolean
clawt_daemon_matrix_refresh_dir(const gchar *secrets_dir, gint64 margin,
                                GError **error)
{
    GMainContext *context;
    GMainLoop *loop;
    SoupSession *session;
    GDir *dir;
    const gchar *name;
    gint64 now;

    if (secrets_dir == NULL || secrets_dir[0] == '\0')
        return TRUE;

    if (!g_file_test(secrets_dir, G_FILE_TEST_IS_DIR))
        return TRUE;

    dir = g_dir_open(secrets_dir, 0, error);

    if (dir == NULL)
        return FALSE;

    /*
     * A context this thread owns, pushed before the session exists, so
     * the static Matrix session on the daemon stays on the daemon.
     */
    context = g_main_context_new();
    loop = g_main_loop_new(context, FALSE);
    g_main_context_push_thread_default(context);
    session = clawt_http_session_new_with_options(
        "user-agent", "clawtilla-matrix-refresh", "timeout", 20, NULL);
    now = g_get_real_time() / G_USEC_PER_SEC;

    if (margin <= 0)
        margin = 120;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = NULL;

        if (!g_str_has_suffix(name, "-matrix-token.refresh"))
            continue;

        path = g_build_filename(secrets_dir, name, NULL);
        refresh_one(session, loop, path, margin, now);
    }

    g_dir_close(dir);
    g_object_unref(session);
    g_main_context_pop_thread_default(context);
    g_main_loop_unref(loop);
    g_main_context_unref(context);

    return TRUE;
}

static void
refresh_job_free(gpointer data)
{
    MatrixRefreshJob *job = data;

    g_free(job->secrets_dir);
    g_free(job);
}

static void
refresh_thread(GTask *task, gpointer source, gpointer data,
               GCancellable *cancellable)
{
    MatrixRefreshJob *job = data;
    GError *error = NULL;

    (void)source;
    (void)cancellable;

    if (!clawt_daemon_matrix_refresh_dir(job->secrets_dir, job->margin,
                                         &error))
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
}

static void
on_refresh_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    (void)source;
    (void)g_task_propagate_boolean(G_TASK(result), NULL);
    self->matrix_refreshing = FALSE;
    g_object_unref(self);
}

void
clawt_daemon_matrix_on_tick(ClawtDaemon *self)
{
    MatrixRefreshJob *job;
    GTask *task;
    gint64 margin;

    matrix_sweep(self);

    if (self->matrix_refreshing)
        return;

    job = g_new0(MatrixRefreshJob, 1);
    job->secrets_dir = clawt_config_get_path_value(self->config,
                                                   "secrets.dir");
    margin = clawt_config_get_int(self->config,
                                  "connectors.refresh_margin_seconds");
    job->margin = (margin > 0) ? margin : 120;

    self->matrix_refreshing = TRUE;
    g_object_ref(self);
    task = g_task_new(NULL, NULL, on_refresh_done, self);
    g_task_set_task_data(task, job, refresh_job_free);
    g_task_run_in_thread(task, refresh_thread);
    g_object_unref(task);
}
