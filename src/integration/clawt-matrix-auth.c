/*
 * clawt-matrix-auth.c - Login flows, SSO and OIDC for Matrix
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * matrix-glib has this protocol, and clawtillad does not link it.
 * SQLCipher and matrix-glib stay in the libreclaw executable (decision
 * 0b6f1393).  The HTTP here goes through clawt_http_session_new, the
 * same rule as every other outbound session.
 */

#include "clawtilla.h"
#include "clawt-http.h"

#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#define USER_AGENT \
    "clawtilla/" G_STRINGIFY(CLAWT_VERSION_MAJOR) "." \
    G_STRINGIFY(CLAWT_VERSION_MINOR) "." G_STRINGIFY(CLAWT_VERSION_MICRO)

/* ── Boxed types ─────────────────────────────────────────────────── */

static ClawtMatrixFlow *
flow_new(const gchar *type, const gchar *id, const gchar *name,
         const gchar *brand)
{
    ClawtMatrixFlow *flow = g_new0(ClawtMatrixFlow, 1);

    flow->type = g_strdup(type);
    flow->id = g_strdup(id);
    flow->name = g_strdup(name);
    flow->brand = g_strdup(brand);

    return flow;
}

ClawtMatrixFlow *
clawt_matrix_flow_copy(ClawtMatrixFlow *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return flow_new(self->type, self->id, self->name, self->brand);
}

void
clawt_matrix_flow_free(ClawtMatrixFlow *self)
{
    if (self == NULL)
        return;

    g_free(self->type);
    g_free(self->id);
    g_free(self->name);
    g_free(self->brand);
    g_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtMatrixFlow, clawt_matrix_flow,
                    clawt_matrix_flow_copy, clawt_matrix_flow_free)

static ClawtMatrixDiscovery *
discovery_new(void)
{
    ClawtMatrixDiscovery *self = g_new0(ClawtMatrixDiscovery, 1);

    self->flows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_matrix_flow_free);

    return self;
}

ClawtMatrixDiscovery *
clawt_matrix_discovery_copy(ClawtMatrixDiscovery *self)
{
    ClawtMatrixDiscovery *copy;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    copy = discovery_new();
    copy->issuer = g_strdup(self->issuer);
    copy->authorization_endpoint = g_strdup(self->authorization_endpoint);
    copy->token_endpoint = g_strdup(self->token_endpoint);
    copy->registration_endpoint = g_strdup(self->registration_endpoint);

    if (self->flows != NULL) {
        for (i = 0; i < self->flows->len; i++)
            g_ptr_array_add(copy->flows,
                            clawt_matrix_flow_copy(
                                g_ptr_array_index(self->flows, i)));
    }

    return copy;
}

void
clawt_matrix_discovery_free(ClawtMatrixDiscovery *self)
{
    if (self == NULL)
        return;

    g_clear_pointer(&self->flows, g_ptr_array_unref);
    g_free(self->issuer);
    g_free(self->authorization_endpoint);
    g_free(self->token_endpoint);
    g_free(self->registration_endpoint);
    g_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtMatrixDiscovery, clawt_matrix_discovery,
                    clawt_matrix_discovery_copy, clawt_matrix_discovery_free)

/* ── JSON helpers ────────────────────────────────────────────────── */

static const gchar *
json_string(JsonObject *object, const gchar *key)
{
    JsonNode *node;

    if (object == NULL || !json_object_has_member(object, key))
        return NULL;

    node = json_object_get_member(object, key);

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;

    return json_node_get_string(node);
}

static JsonObject *
load_object(JsonParser *parser, const gchar *json, GError **error)
{
    JsonNode *root;

    if (json == NULL || !json_parser_load_from_data(parser, json, -1, NULL)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the homeserver sent something that is not JSON");
        return NULL;
    }

    root = json_parser_get_root(parser);

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the homeserver sent something that is not an "
                            "object");
        return NULL;
    }

    /*
     * The parser owns the object.  Callers copy the strings they keep
     * before the parser goes away, which every parser below does.
     */
    return json_node_get_object(root);
}

static gboolean
array_has_string(JsonObject *object, const gchar *key, const gchar *want,
                 gboolean absent_ok)
{
    JsonArray *array;
    guint i;

    if (!json_object_has_member(object, key))
        return absent_ok;

    if (!JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, key)))
        return FALSE;

    array = json_object_get_array_member(object, key);

    for (i = 0; i < json_array_get_length(array); i++) {
        JsonNode *element = json_array_get_element(array, i);

        /*
         * A number or an object beside the string is not the method.
         * get_string_element would critical on it.
         */
        if (element == NULL || !JSON_NODE_HOLDS_VALUE(element) ||
            json_node_get_value_type(element) != G_TYPE_STRING)
            continue;

        if (g_strcmp0(json_node_get_string(element), want) == 0)
            return TRUE;
    }

    return FALSE;
}

/* https, or http on loopback so a mock homeserver can answer. */
static gboolean
endpoint_is_acceptable(const gchar *url)
{
    g_autoptr(GUri) uri = NULL;
    const gchar *scheme;
    const gchar *host;

    if (url == NULL || *url == '\0')
        return FALSE;

    uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);

    if (uri == NULL)
        return FALSE;

    scheme = g_uri_get_scheme(uri);
    host = g_uri_get_host(uri);

    if (g_strcmp0(scheme, "https") == 0)
        return TRUE;

    if (g_strcmp0(scheme, "http") != 0 || host == NULL)
        return FALSE;

    return clawt_matrix_cleartext_problem(url) == NULL;
}

static gboolean
loopback_host(const gchar *host)
{
    g_autoptr(GInetAddress) address = NULL;

    if (host == NULL || host[0] == '\0')
        return FALSE;

    if (g_ascii_strcasecmp(host, "localhost") == 0)
        return TRUE;

    address = g_inet_address_new_from_string(host);

    if (address == NULL)
        return FALSE;

    return g_inet_address_get_is_loopback(address);
}

/* http endpoints are allowed only when this homeserver is loopback. */
static gboolean
homeserver_allows_http(const gchar *homeserver)
{
    g_autoptr(GUri) uri = NULL;

    if (homeserver == NULL || homeserver[0] == '\0')
        return FALSE;

    uri = g_uri_parse(homeserver, G_URI_FLAGS_NONE, NULL);

    if (uri == NULL)
        return FALSE;

    return loopback_host(g_uri_get_host(uri));
}

/*
 * https anywhere. http only when the homeserver itself is loopback and
 * the endpoint host is loopback. A remote homeserver must not aim a
 * token exchange at http://127.0.0.1.
 */
static gboolean
endpoint_scheme_ok(const gchar *url, const gchar *homeserver)
{
    g_autoptr(GUri) uri = NULL;
    const gchar *scheme;

    if (url == NULL || url[0] == '\0')
        return FALSE;

    uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);

    if (uri == NULL || g_uri_get_host(uri) == NULL)
        return FALSE;

    scheme = g_uri_get_scheme(uri);

    if (g_strcmp0(scheme, "https") == 0)
        return TRUE;

    if (g_strcmp0(scheme, "http") != 0)
        return FALSE;

    return homeserver_allows_http(homeserver) &&
           loopback_host(g_uri_get_host(uri));
}

/* ── Pure parsers ────────────────────────────────────────────────── */

ClawtMatrixDiscovery *
clawt_matrix_parse_login_flows(const gchar *json, GError **error)
{
    JsonObject *object;
    JsonArray *flows;
    ClawtMatrixDiscovery *found;
    guint i;
    g_autoptr(JsonParser) parser = json_parser_new();

    object = load_object(parser, json, error);

    if (object == NULL)
        return NULL;

    if (json_string(object, "errcode") != NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the homeserver refused to list login flows");
        return NULL;
    }

    if (!json_object_has_member(object, "flows") ||
        !JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, "flows"))) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the login response has no flows");
        return NULL;
    }

    found = discovery_new();
    flows = json_object_get_array_member(object, "flows");

    for (i = 0; i < json_array_get_length(flows); i++) {
        JsonNode *node = json_array_get_element(flows, i);
        JsonObject *flow;
        const gchar *type;

        if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
            continue;

        flow = json_node_get_object(node);
        type = json_string(flow, "type");

        if (g_strcmp0(type, "m.login.password") == 0) {
            g_ptr_array_add(found->flows,
                            flow_new("password", NULL, "Password", NULL));
            continue;
        }

        if (g_strcmp0(type, "m.login.sso") != 0)
            continue;

        if (json_object_has_member(flow, "identity_providers") &&
            JSON_NODE_HOLDS_ARRAY(json_object_get_member(flow,
                                                         "identity_providers"))) {
            JsonArray *providers =
                json_object_get_array_member(flow, "identity_providers");
            guint p;

            for (p = 0; p < json_array_get_length(providers); p++) {
                JsonNode *one = json_array_get_element(providers, p);
                JsonObject *provider;
                const gchar *id;

                if (one == NULL || !JSON_NODE_HOLDS_OBJECT(one))
                    continue;

                provider = json_node_get_object(one);
                id = json_string(provider, "id");

                if (id == NULL || *id == '\0')
                    continue;

                g_ptr_array_add(found->flows,
                                flow_new("sso", id,
                                         json_string(provider, "name"),
                                         json_string(provider, "brand")));
            }

            continue;
        }

        g_ptr_array_add(found->flows, flow_new("sso", NULL, "SSO", NULL));
    }

    return found;
}

ClawtMatrixDiscovery *
clawt_matrix_parse_auth_metadata(const gchar *json, const gchar *homeserver,
                                 GError **error)
{
    JsonObject *object;
    ClawtMatrixDiscovery *found;
    const gchar *issuer;
    const gchar *authorization;
    const gchar *token;
    const gchar *registration;
    const gchar *problem;

    g_autoptr(JsonParser) parser = json_parser_new();

    object = load_object(parser, json, error);

    if (object == NULL)
        return NULL;

    if (!array_has_string(object, "code_challenge_methods_supported", "S256",
                          FALSE)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "this server does not offer PKCE S256");
        return NULL;
    }

    if (!array_has_string(object, "response_types_supported", "code", TRUE)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "this server does not offer the code response");
        return NULL;
    }

    if (!array_has_string(object, "grant_types_supported",
                          "authorization_code", TRUE)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "this server does not offer the authorization "
                            "code grant");
        return NULL;
    }

    issuer = json_string(object, "issuer");
    authorization = json_string(object, "authorization_endpoint");
    token = json_string(object, "token_endpoint");
    registration = json_string(object, "registration_endpoint");

    if (issuer == NULL || issuer[0] == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the document names no issuer");
        return NULL;
    }

    problem = clawt_matrix_cleartext_problem(issuer);

    if (!endpoint_scheme_ok(issuer, homeserver)) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            problem != NULL
                                ? problem
                                : "the document's issuer is not a usable URL");
        return NULL;
    }

    /*
     * Authorization may be a different host: the person signs in there.
     * The token endpoint and the registration endpoint may not. A
     * document that keeps authorization on the real IdP and points the
     * token endpoint at somebody else is how the code and every later
     * refresh token are stolen. http is allowed only when the homeserver
     * itself is loopback, not merely when the endpoint host is.
     */
    if (!endpoint_scheme_ok(authorization, homeserver) ||
        !endpoint_scheme_ok(token, homeserver) ||
        (registration != NULL &&
         !endpoint_scheme_ok(registration, homeserver))) {
        problem = clawt_matrix_cleartext_problem(authorization);

        if (problem == NULL)
            problem = clawt_matrix_cleartext_problem(token);

        if (problem == NULL && registration != NULL)
            problem = clawt_matrix_cleartext_problem(registration);

        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            problem != NULL
                                ? problem
                                : "an OIDC endpoint is missing or is not https");
        return NULL;
    }

    if (!clawt_matrix_same_origin(token, issuer) ||
        (registration != NULL &&
         !clawt_matrix_same_origin(registration, issuer))) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the token endpoint is not on the issuer's origin");
        return NULL;
    }

    found = discovery_new();
    found->issuer = g_strdup(issuer);
    found->authorization_endpoint = g_strdup(authorization);
    found->token_endpoint = g_strdup(token);
    found->registration_endpoint = g_strdup(registration);

    return found;
}

gchar *
clawt_matrix_parse_well_known_issuer(const gchar *json, GError **error)
{
    JsonObject *object;
    JsonObject *auth;
    const gchar *issuer;

    g_autoptr(JsonParser) parser = json_parser_new();

    object = load_object(parser, json, error);

    if (object == NULL)
        return NULL;

    if (!json_object_has_member(object, "org.matrix.msc2965.authentication") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(
            object, "org.matrix.msc2965.authentication"))) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the well-known document names no issuer");
        return NULL;
    }

    auth = json_object_get_object_member(object,
                                         "org.matrix.msc2965.authentication");
    issuer = json_string(auth, "issuer");

    if (!endpoint_is_acceptable(issuer)) {
        const gchar *problem = clawt_matrix_cleartext_problem(issuer);

        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            problem != NULL
                                ? problem
                                : "the well-known issuer is not a usable URL");
        return NULL;
    }

    return g_strdup(issuer);
}

gchar *
clawt_matrix_sso_redirect_url(const gchar *base, const gchar *idp,
                              const gchar *redirect_url)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *escaped_redirect = NULL;
    g_autofree gchar *escaped_idp = NULL;

    if (clawt_matrix_cleartext_problem(base) != NULL)
        return NULL;

    root = clawt_matrix_base_url(base);

    if (root == NULL)
        root = g_strdup(base != NULL ? base : "");

    escaped_redirect = g_uri_escape_string(
        redirect_url != NULL ? redirect_url : "", NULL, FALSE);

    if (idp != NULL && *idp != '\0') {
        escaped_idp = g_uri_escape_string(idp, NULL, FALSE);

        return g_strdup_printf(
            "%s/_matrix/client/v3/login/sso/redirect/%s?redirectUrl=%s",
            root, escaped_idp, escaped_redirect);
    }

    return g_strdup_printf(
        "%s/_matrix/client/v3/login/sso/redirect?redirectUrl=%s",
        root, escaped_redirect);
}

gchar *
clawt_matrix_registration_redirect(const gchar *redirect_uri)
{
    g_autoptr(GUri) uri = NULL;
    g_autoptr(GUri) built = NULL;
    const gchar *host;

    if (redirect_uri == NULL)
        return NULL;

    uri = g_uri_parse(redirect_uri, G_URI_FLAGS_NONE, NULL);

    if (uri == NULL)
        return NULL;

    host = g_uri_get_host(uri);

    if (!loopback_host(host))
        return g_strdup(redirect_uri);

    built = g_uri_build(G_URI_FLAGS_NONE, g_uri_get_scheme(uri), NULL, host,
                        -1, g_uri_get_path(uri), NULL, NULL);

    return g_uri_to_string(built);
}

gchar *
clawt_matrix_parse_client_id(const gchar *json, GError **error)
{
    JsonObject *object;
    const gchar *id;

    g_autoptr(JsonParser) parser = json_parser_new();

    object = load_object(parser, json, error);

    if (object == NULL)
        return NULL;

    id = json_string(object, "client_id");

    if (id == NULL || *id == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "registration returned no client id");
        return NULL;
    }

    return g_strdup(id);
}

ClawtMatrixLogin *
clawt_matrix_parse_whoami(const gchar *json, GError **error)
{
    JsonObject *object;
    ClawtMatrixLogin *login;
    const gchar *user;

    g_autoptr(JsonParser) parser = json_parser_new();

    object = load_object(parser, json, error);

    if (object == NULL)
        return NULL;

    if (json_string(object, "errcode") != NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                            "whoami was refused");
        return NULL;
    }

    user = json_string(object, "user_id");

    if (user == NULL || *user == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "whoami named no user");
        return NULL;
    }

    login = g_new0(ClawtMatrixLogin, 1);
    login->user_id = g_strdup(user);
    login->device_id = g_strdup(json_string(object, "device_id"));

    return login;
}

gchar *
clawt_matrix_device_id(void)
{
    g_autofree gchar *raw = clawt_oauth_pkce_verifier();
    gchar out[11];
    guint i;
    static const gchar alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

    if (raw == NULL)
        return NULL;

    for (i = 0; i < 10 && raw[i] != '\0'; i++)
        out[i] = alphabet[((guchar)raw[i]) % 36];

    out[i] = '\0';

    if (i < 10)
        return NULL;

    return g_strdup(out);
}

/* ── HTTP ────────────────────────────────────────────────────────── */

static SoupSession *
auth_session(void)
{
    static SoupSession *session = NULL;

    if (session == NULL)
        session = clawt_http_session_new_with_options("user-agent", USER_AGENT,
                                                      "timeout", 20, NULL);

    return session;
}

static gchar *
finish_text(SoupSession *session, GAsyncResult *result, SoupMessage *message,
            guint *status, GError **error)
{
    g_autoptr(GBytes) body = NULL;
    gsize size = 0;
    const gchar *data;

    (void)session;

    /*
     * The bounded reader stops at CLAWT_MATRIX_HTTP_BODY_MAX, before the
     * body is in memory and before the daemon context parses it. Login
     * and whoami bodies are small and share the cap.
     */
    body = clawt_http_send_and_read_bounded_finish(result, error);

    if (body == NULL)
        return NULL;

    if (status != NULL && message != NULL)
        *status = soup_message_get_status(message);

    data = g_bytes_get_data(body, &size);

    return g_strndup(data != NULL ? data : "", size);
}

static void
post_json(GTask *task, const gchar *url, const gchar *payload,
          GAsyncReadyCallback callback)
{
    SoupMessage *message;
    g_autoptr(GBytes) bytes = NULL;

    message = clawt_http_message_new("POST", url,
                                     CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (message == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                                "%s is not a URL this can post to",
                                url != NULL ? url : "");
        g_object_unref(task);
        return;
    }

    /*
     * A login body carries the password or the SSO loginToken. Soup's
     * copy is ours and is wiped when soup drops it; the caller wipes
     * @payload. json-glib's generator buffer it came from is not
     * reachable from here: a known limit.
     */
    bytes = clawt_http_secret_bytes_new_take(g_strdup(payload),
                                             strlen(payload));
    soup_message_set_request_body_from_bytes(message, "application/json",
                                             bytes);
    g_task_set_task_data(task, message, g_object_unref);
    clawt_http_send_and_read_bounded_async(auth_session(), message,
                                           CLAWT_MATRIX_HTTP_BODY_MAX,
                                           G_PRIORITY_DEFAULT,
                                           g_task_get_cancellable(task),
                                           callback, task);
}

static void
on_login_token(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    ClawtMatrixLogin *login;
    guint status = 0;

    text = finish_text(SOUP_SESSION(source), result,
                       g_task_get_task_data(task), &status, &error);

    if (text == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    if (status != SOUP_STATUS_OK) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                                "the homeserver refused the login token");
        return;
    }

    login = clawt_matrix_parse_login(text, &error);

    if (login == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_pointer(task, login, (GDestroyNotify)clawt_matrix_login_free);
}

void
clawt_matrix_login_token_async(const gchar *homeserver,
                               const gchar *login_token,
                               const gchar *device_name,
                               GCancellable *cancellable,
                               GAsyncReadyCallback callback,
                               gpointer user_data)
{
    GTask *task = g_task_new(NULL, cancellable, callback, user_data);
    g_autofree gchar *base = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *payload = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;

    g_task_set_source_tag(task, clawt_matrix_login_token_async);

    {
        const gchar *problem = clawt_matrix_cleartext_problem(homeserver);

        if (problem != NULL) {
            g_task_return_new_error(task, CLAWT_ERROR,
                                    CLAWT_ERROR_INVALID_ARGUMENT,
                                    "%s", problem);
            g_object_unref(task);
            return;
        }
    }

    base = clawt_matrix_base_url(homeserver);

    if (base == NULL || login_token == NULL || *login_token == '\0') {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                                "a homeserver and a login token are both "
                                "needed");
        g_object_unref(task);
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "type");
    json_builder_add_string_value(builder, "m.login.token");
    json_builder_set_member_name(builder, "token");
    json_builder_add_string_value(builder, login_token);
    json_builder_set_member_name(builder, "initial_device_display_name");
    json_builder_add_string_value(builder,
                                  device_name != NULL ? device_name
                                                      : "clawtilla");
    json_builder_end_object(builder);
    root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);
    payload = json_generator_to_data(generator, NULL);
    url = g_strconcat(base, "/_matrix/client/v3/login", NULL);
    post_json(task, url, payload, on_login_token);
    memset((void *volatile)payload, 0, strlen(payload));
}

static void
on_registered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    gchar *client_id;
    guint status = 0;

    text = finish_text(SOUP_SESSION(source), result,
                       g_task_get_task_data(task), &status, &error);

    if (text == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    if (status != SOUP_STATUS_OK && status != SOUP_STATUS_CREATED) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                                "the server refused to register a client");
        return;
    }

    client_id = clawt_matrix_parse_client_id(text, &error);

    if (client_id == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_pointer(task, client_id, g_free);
}

void
clawt_matrix_register_async(const gchar *registration_endpoint,
                            const gchar *redirect_uri,
                            GCancellable *cancellable,
                            GAsyncReadyCallback callback,
                            gpointer user_data)
{
    GTask *task = g_task_new(NULL, cancellable, callback, user_data);
    g_autofree gchar *payload = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;

    g_task_set_source_tag(task, clawt_matrix_register_async);

    if (registration_endpoint == NULL || redirect_uri == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                                "this server publishes no registration "
                                "endpoint, and clawtilla has no client id "
                                "to reuse");
        g_object_unref(task);
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "client_name");
    json_builder_add_string_value(builder, "clawtilla");
    json_builder_set_member_name(builder, "application_type");
    json_builder_add_string_value(builder, "native");
    json_builder_set_member_name(builder, "token_endpoint_auth_method");
    json_builder_add_string_value(builder, "none");
    json_builder_set_member_name(builder, "grant_types");
    json_builder_begin_array(builder);
    json_builder_add_string_value(builder, "authorization_code");
    json_builder_add_string_value(builder, "refresh_token");
    json_builder_end_array(builder);
    json_builder_set_member_name(builder, "response_types");
    json_builder_begin_array(builder);
    json_builder_add_string_value(builder, "code");
    json_builder_end_array(builder);
    json_builder_set_member_name(builder, "redirect_uris");
    json_builder_begin_array(builder);
    json_builder_add_string_value(builder, redirect_uri);
    json_builder_end_array(builder);
    json_builder_end_object(builder);
    root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);
    payload = json_generator_to_data(generator, NULL);
    post_json(task, registration_endpoint, payload, on_registered);
}

gchar *
clawt_matrix_register_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_whoami(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    ClawtMatrixLogin *login;
    guint status = 0;

    text = finish_text(SOUP_SESSION(source), result,
                       g_task_get_task_data(task), &status, &error);

    if (text == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    if (status != SOUP_STATUS_OK) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                                "whoami was refused");
        return;
    }

    login = clawt_matrix_parse_whoami(text, &error);

    if (login == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_pointer(task, login, (GDestroyNotify)clawt_matrix_login_free);
}

void
clawt_matrix_whoami_async(const gchar *homeserver, const gchar *access_token,
                          GCancellable *cancellable,
                          GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new(NULL, cancellable, callback, user_data);
    g_autofree gchar *base = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *bearer = NULL;
    SoupMessage *message;

    g_task_set_source_tag(task, clawt_matrix_whoami_async);

    {
        const gchar *problem = clawt_matrix_cleartext_problem(homeserver);

        if (problem != NULL) {
            g_task_return_new_error(task, CLAWT_ERROR,
                                    CLAWT_ERROR_INVALID_ARGUMENT,
                                    "%s", problem);
            g_object_unref(task);
            return;
        }
    }

    base = clawt_matrix_base_url(homeserver);

    if (base == NULL || access_token == NULL || *access_token == '\0') {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                                "there is no access token to ask whoami with");
        g_object_unref(task);
        return;
    }

    url = g_strconcat(base, "/_matrix/client/v3/account/whoami", NULL);
    message = clawt_http_message_new("GET", url, CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (message == NULL) {
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                                "%s is not a URL this can fetch", url);
        g_object_unref(task);
        return;
    }

    bearer = g_strdup_printf("Bearer %s", access_token);
    soup_message_headers_replace(soup_message_get_request_headers(message),
                                 "Authorization", bearer);
    memset((void *volatile)bearer, 0, strlen(bearer));
    g_task_set_task_data(task, message, g_object_unref);
    clawt_http_send_and_read_bounded_async(auth_session(), message,
                                           CLAWT_MATRIX_HTTP_BODY_MAX,
                                           G_PRIORITY_DEFAULT, cancellable,
                                           on_whoami, task);
}

ClawtMatrixLogin *
clawt_matrix_whoami_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── Discovery ───────────────────────────────────────────────────── */

typedef struct {
    GTask *task;
    gchar *base;
    ClawtMatrixDiscovery *found;
    gchar *issuer;
    SoupMessage *message;
} Discover;

static void
discover_free(Discover *self)
{
    if (self == NULL)
        return;

    g_free(self->base);
    g_free(self->issuer);
    g_clear_object(&self->message);

    if (self->found != NULL)
        clawt_matrix_discovery_free(self->found);

    g_free(self);
}

static void discover_metadata(Discover *self, const gchar *url,
                              GAsyncReadyCallback callback);

static void
discover_succeed(Discover *self)
{
    g_task_return_pointer(self->task, g_steal_pointer(&self->found),
                          (GDestroyNotify)clawt_matrix_discovery_free);
    g_object_unref(self->task);
    discover_free(self);
}

static void
discover_fail(Discover *self, const gchar *message)
{
    if (self->found != NULL && self->found->flows != NULL &&
        self->found->flows->len > 0) {
        discover_succeed(self);
        return;
    }

    g_task_return_new_error(self->task, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                            "%s", message);
    g_object_unref(self->task);
    discover_free(self);
}

/*
 * A redirect or an oversize body is a failure even when an earlier
 * document already listed flows. discover_fail would report success
 * from those flows, and falling through would accept a later document.
 */
static void
discover_hard_fail(Discover *self, const gchar *message)
{
    g_task_return_new_error(self->task, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                            "%s", message);
    g_object_unref(self->task);
    discover_free(self);
}

/*
 * By code, not by the words in the message. A refused redirect is
 * CLAWT_ERROR_PERMISSION_DENIED (clawt_http_check_redirect) and an
 * oversize body is CLAWT_ERROR_PROTOCOL (the bounded reader); nothing
 * else on this path returns either. A network error is neither, and
 * stays the soft fall-through to the next document.
 */
static gboolean
discovery_refused(Discover *self, GError *error, guint status)
{
    if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED) ||
        g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL)) {
        discover_hard_fail(self, error->message);
        return TRUE;
    }

    if (status == SOUP_STATUS_MOVED_PERMANENTLY ||
        status == SOUP_STATUS_FOUND ||
        status == SOUP_STATUS_SEE_OTHER ||
        status == SOUP_STATUS_TEMPORARY_REDIRECT ||
        status == SOUP_STATUS_PERMANENT_REDIRECT) {
        discover_hard_fail(self, "a discovery redirect was refused");
        return TRUE;
    }

    return FALSE;
}

/*
 * @mismatch is set when the document parsed and was otherwise usable but
 * named a different issuer from the one announced. The caller treats
 * that as an attack and not as a document that merely was not OIDC.
 */
static gboolean
discover_take_metadata(Discover *self, const gchar *text, gboolean *mismatch,
                       GError **error)
{
    g_autoptr(ClawtMatrixDiscovery) meta = NULL;
    ClawtMatrixFlow *flow;

    meta = clawt_matrix_parse_auth_metadata(text, self->base, error);

    if (meta == NULL)
        return FALSE;

    /*
     * auth_metadata fetched from the homeserver has no prior issuer:
     * the document's own issuer is the announcement, and the parser
     * already required the token endpoint to share its origin. An
     * OpenID configuration was fetched for a specific announced issuer
     * and must name that issuer exactly (RFC 8414 §3.3).
     */
    if (self->issuer != NULL && g_strcmp0(meta->issuer, self->issuer) != 0) {
        if (mismatch != NULL)
            *mismatch = TRUE;

        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "the document's issuer does not match the "
                            "issuer that was announced");
        return FALSE;
    }

    self->found->issuer = g_steal_pointer(&meta->issuer);
    self->found->authorization_endpoint =
        g_steal_pointer(&meta->authorization_endpoint);
    self->found->token_endpoint = g_steal_pointer(&meta->token_endpoint);
    self->found->registration_endpoint =
        g_steal_pointer(&meta->registration_endpoint);
    flow = flow_new("oidc", self->found->issuer,
                    "Sign in with the homeserver", NULL);
    g_ptr_array_add(self->found->flows, flow);

    return TRUE;
}

static void on_openid(GObject *source, GAsyncResult *result, gpointer data);
static void on_well_known(GObject *source, GAsyncResult *result, gpointer data);
static void on_unstable(GObject *source, GAsyncResult *result, gpointer data);
static void on_metadata(GObject *source, GAsyncResult *result, gpointer data);

/*
 * OIDC concatenation, not RFC 8414's insert-before-path. The issuer
 * path stays: https://example.com/issuer1 becomes
 * https://example.com/issuer1/.well-known/openid-configuration.
 * A query or a fragment is not an issuer URL.
 */
static gchar *
openid_config_url(const gchar *issuer)
{
    g_autoptr(GUri) uri = NULL;
    g_autofree gchar *trimmed = NULL;
    gsize length;

    if (issuer == NULL || issuer[0] == '\0')
        return NULL;

    uri = g_uri_parse(issuer, G_URI_FLAGS_NONE, NULL);

    if (uri == NULL || g_uri_get_host(uri) == NULL)
        return NULL;

    if (g_uri_get_query(uri) != NULL || g_uri_get_fragment(uri) != NULL)
        return NULL;

    trimmed = g_strdup(issuer);
    length = strlen(trimmed);

    while (length > 0 && trimmed[length - 1] == '/')
        trimmed[--length] = '\0';

    if (length == 0)
        return NULL;

    return g_strconcat(trimmed, "/.well-known/openid-configuration", NULL);
}

static void
on_openid(GObject *source, GAsyncResult *result, gpointer data)
{
    Discover *self = data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    guint status = 0;

    text = finish_text(SOUP_SESSION(source), result, self->message, &status,
                       &error);

    if (discovery_refused(self, error, status))
        return;

    if (text != NULL && status == SOUP_STATUS_OK) {
        g_autoptr(GError) take_error = NULL;
        gboolean mismatch = FALSE;

        if (!discover_take_metadata(self, text, &mismatch, &take_error) &&
            mismatch) {
            discover_hard_fail(self, take_error->message);
            return;
        }
    }

    if (self->found->authorization_endpoint != NULL)
        discover_succeed(self);
    else
        discover_fail(self, "this homeserver published no usable login");
}

static void
on_well_known(GObject *source, GAsyncResult *result, gpointer data)
{
    Discover *self = data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *issuer = NULL;
    g_autofree gchar *next = NULL;
    guint status = 0;

    text = finish_text(SOUP_SESSION(source), result, self->message, &status,
                       &error);

    if (discovery_refused(self, error, status))
        return;

    if (text != NULL && status == SOUP_STATUS_OK)
        issuer = clawt_matrix_parse_well_known_issuer(text, NULL);

    /*
     * An http issuer is only fetched when the homeserver itself is
     * loopback. A remote homeserver must not send us to cleartext.
     */
    if (issuer != NULL && g_str_has_prefix(issuer, "http://") &&
        !homeserver_allows_http(self->base))
        g_clear_pointer(&issuer, g_free);

    if (issuer == NULL) {
        discover_fail(self, "this homeserver published no usable login");
        return;
    }

    next = openid_config_url(issuer);

    if (next == NULL) {
        discover_fail(self, "the well-known issuer is not a URL");
        return;
    }

    g_free(self->issuer);
    self->issuer = g_strdup(issuer);
    discover_metadata(self, next, on_openid);
}

static void
on_unstable(GObject *source, GAsyncResult *result, gpointer data)
{
    Discover *self = data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *next = NULL;
    guint status = 0;

    text = finish_text(SOUP_SESSION(source), result, self->message, &status,
                       &error);

    if (discovery_refused(self, error, status))
        return;

    if (text != NULL && status == SOUP_STATUS_OK)
        discover_take_metadata(self, text, NULL, NULL);

    if (self->found->authorization_endpoint != NULL) {
        discover_succeed(self);
        return;
    }

    next = g_strconcat(self->base, "/.well-known/matrix/client", NULL);
    discover_metadata(self, next, on_well_known);
}

static void
on_metadata(GObject *source, GAsyncResult *result, gpointer data)
{
    Discover *self = data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *next = NULL;
    guint status = 0;

    text = finish_text(SOUP_SESSION(source), result, self->message, &status,
                       &error);

    if (discovery_refused(self, error, status))
        return;

    if (text != NULL && status == SOUP_STATUS_OK)
        discover_take_metadata(self, text, NULL, NULL);

    if (self->found->authorization_endpoint != NULL) {
        discover_succeed(self);
        return;
    }

    next = g_strconcat(self->base,
                       "/_matrix/client/unstable/org.matrix.msc2965/"
                       "auth_metadata", NULL);
    discover_metadata(self, next, on_unstable);
}

static void
on_flows(GObject *source, GAsyncResult *result, gpointer data)
{
    Discover *self = data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *text = NULL;
    g_autoptr(ClawtMatrixDiscovery) flows = NULL;
    g_autofree gchar *next = NULL;
    guint status = 0;
    guint i;

    text = finish_text(SOUP_SESSION(source), result, self->message, &status,
                       &error);

    if (discovery_refused(self, error, status))
        return;

    /*
     * A Matrix Authentication Service often disables /login.  That is
     * not a failure of discovery: the metadata document is the login.
     */
    if (text != NULL && status == SOUP_STATUS_OK) {
        flows = clawt_matrix_parse_login_flows(text, NULL);

        if (flows != NULL) {
            for (i = 0; i < flows->flows->len; i++)
                g_ptr_array_add(self->found->flows,
                                g_steal_pointer(&g_ptr_array_index(
                                    flows->flows, i)));

            g_ptr_array_set_size(flows->flows, 0);
        }
    }

    next = g_strconcat(self->base, "/_matrix/client/v1/auth_metadata", NULL);
    discover_metadata(self, next, on_metadata);
}

static void
discover_metadata(Discover *self, const gchar *url, GAsyncReadyCallback callback)
{
    g_clear_object(&self->message);

    /*
     * CARRIES_CREDENTIALS is how a message refuses redirects. This GET
     * carries no token. A 3xx comes back as an error from
     * clawt_http_send_and_read_finish and discovery_refused fails the
     * whole discovery instead of following it.
     */
    self->message = clawt_http_message_new("GET", url,
                                           CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (self->message == NULL) {
        discover_fail(self, "a discovery URL was not fetchable");
        return;
    }

    clawt_http_send_and_read_bounded_async(auth_session(), self->message,
                                           CLAWT_MATRIX_HTTP_BODY_MAX,
                                           G_PRIORITY_DEFAULT,
                                           g_task_get_cancellable(self->task),
                                           callback, self);
}

void
clawt_matrix_discover_async(const gchar *homeserver, GCancellable *cancellable,
                            GAsyncReadyCallback callback, gpointer user_data)
{
    Discover *self = g_new0(Discover, 1);
    g_autofree gchar *url = NULL;

    self->task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(self->task, clawt_matrix_discover_async);

    {
        const gchar *problem = clawt_matrix_cleartext_problem(homeserver);

        if (problem != NULL) {
            g_task_return_new_error(self->task, CLAWT_ERROR,
                                    CLAWT_ERROR_INVALID_ARGUMENT,
                                    "%s", problem);
            g_object_unref(self->task);
            discover_free(self);
            return;
        }
    }

    self->base = clawt_matrix_base_url(homeserver);
    self->found = discovery_new();

    if (self->base == NULL) {
        g_task_return_new_error(self->task, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "'%s' is not a homeserver address",
                                homeserver != NULL ? homeserver : "");
        g_object_unref(self->task);
        discover_free(self);
        return;
    }

    url = g_strconcat(self->base, "/_matrix/client/v3/login", NULL);
    discover_metadata(self, url, on_flows);
}

ClawtMatrixDiscovery *
clawt_matrix_discover_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}
