/*
 * test-matrix.c - Homeserver addresses, and what a homeserver sends back
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * These are the pure halves of the Matrix code, which is most of what
 * can go wrong with it.  The error shape matters as much as the success
 * one: a wrong password is an ordinary outcome, and it has to reach the
 * person as the server's own words rather than as "login failed (403)".
 */

#include <clawtilla.h>
#include <libsoup/soup.h>

#include "clawt-test-stall.h"
#include "clawt-http.h"

#include <string.h>

/* ── Addresses ───────────────────────────────────────────────────── */

static void
check_url(const gchar *typed, const gchar *want)
{
    g_autofree gchar *got = clawt_matrix_base_url(typed);

    if (want == NULL) {
        g_assert_null(got);
        return;
    }

    g_assert_cmpstr(got, ==, want);
}

/*
 * People type all of these and mean the same server, so all of them have
 * to work -- the alternative is an error message about a URL that looks
 * perfectly correct to whoever typed it.
 */
static void
test_the_forms_people_type(void)
{
    check_url("matrix.example.org", "https://matrix.example.org");
    check_url("https://matrix.example.org", "https://matrix.example.org");
    check_url("https://matrix.example.org/", "https://matrix.example.org");
    check_url("https://matrix.example.org///", "https://matrix.example.org");
    check_url("http://127.0.0.1:8008", "http://127.0.0.1:8008");
    check_url("matrix.example.org:8448", "https://matrix.example.org:8448");
}

/*
 * A path is refused rather than kept or stripped.  Keeping it gives
 * `/_matrix/_matrix/...` to whoever pasted the API root; stripping it
 * silently ignores a server genuinely hosted under a prefix.
 */
static void
test_a_path_is_refused(void)
{
    check_url("https://matrix.example.org/_matrix", NULL);
    check_url("https://example.org/matrix/", NULL);
}

static void
test_nonsense_is_refused(void)
{
    check_url(NULL, NULL);
    check_url("", NULL);
    check_url("ftp://matrix.example.org", NULL);
    check_url("https://", NULL);
}

/*
 * A loginToken or a bearer over cleartext is only acceptable on
 * loopback.  127.0.0.0/8, ::1 and localhost are the whole of that.
 * A remote host is refused, not normalised into a URL we would then
 * post the password to.
 */
static void
test_cleartext_to_a_remote_host_is_refused(void)
{
    check_url("http://matrix.example.org", NULL);
    check_url("http://8.8.8.8", NULL);
    check_url("http://127.0.0.2:8008", "http://127.0.0.2:8008");
    check_url("http://127.1.2.3", "http://127.1.2.3");
    check_url("http://localhost:8008", "http://localhost:8008");
    check_url("http://[::1]:8008", "http://[::1]:8008");
    check_url("https://matrix.example.org", "https://matrix.example.org");
}

static void
count_critical(const gchar *domain, GLogLevelFlags flags, const gchar *message,
               gpointer data)
{
    (void)domain;
    (void)flags;
    (void)message;
    (*(guint *)data)++;
}

/* Wrong types are an ordinary miss, not a g_return critical. */
static void
test_wrong_typed_login_fields_are_not_criticals(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtMatrixLogin) login = NULL;
    GLogLevelFlags fatal;
    guint handler;
    guint crits = 0;

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    handler = g_log_set_handler("Json",
                                G_LOG_LEVEL_CRITICAL | G_LOG_FLAG_FATAL,
                                count_critical, &crits);

    login = clawt_matrix_parse_login(
        "{\"access_token\":\"syt_ok\","
        "\"refresh_token\":12,"
        "\"expires_in_ms\":\"soon\","
        "\"user_id\":false}", &error);

    g_log_remove_handler("Json", handler);
    g_log_set_always_fatal(fatal);

    g_assert_cmpuint(crits, ==, 0);
    g_assert_no_error(error);
    g_assert_nonnull(login);
    g_assert_cmpstr(login->access_token, ==, "syt_ok");
    g_assert_null(login->refresh_token);
    g_assert_null(login->user_id);
    g_assert_cmpint(login->expires_at, ==, 0);
    g_clear_error(&error);

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    crits = 0;
    handler = g_log_set_handler("Json",
                                G_LOG_LEVEL_CRITICAL | G_LOG_FLAG_FATAL,
                                count_critical, &crits);
    g_assert_null(clawt_matrix_parse_login(
        "{\"access_token\":99,\"user_id\":\"@a:b\"}", &error));
    g_log_remove_handler("Json", handler);
    g_log_set_always_fatal(fatal);
    g_assert_cmpuint(crits, ==, 0);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
}

/*
 * A non-string in code_challenge_methods_supported used to hit
 * json_array_get_string_element's g_return.  The string beside it is
 * still the method we asked about.  http on 127.0.0.2 is loopback.
 */
static void
test_wrong_typed_metadata_is_not_a_critical(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtMatrixDiscovery) found = NULL;
    GLogLevelFlags fatal;
    guint handler;
    guint crits = 0;

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    handler = g_log_set_handler("Json",
                                G_LOG_LEVEL_CRITICAL | G_LOG_FLAG_FATAL,
                                count_critical, &crits);
    found = clawt_matrix_parse_auth_metadata(
        "{\"issuer\":\"https://idp.example\","
        "\"authorization_endpoint\":\"https://idp.example/auth\","
        "\"token_endpoint\":\"https://idp.example/token\","
        "\"code_challenge_methods_supported\":[1,\"S256\"],"
        "\"response_types_supported\":[true,\"code\"],"
        "\"grant_types_supported\":[{\"a\":1},\"authorization_code\"]}",
        "https://idp.example",
        &error);
    g_log_remove_handler("Json", handler);
    g_log_set_always_fatal(fatal);

    g_assert_cmpuint(crits, ==, 0);
    g_assert_no_error(error);
    g_assert_nonnull(found);
    g_assert_cmpstr(found->token_endpoint, ==, "https://idp.example/token");
}

static void
test_cleartext_metadata_names_the_refusal(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtMatrixDiscovery) found = NULL;

    found = clawt_matrix_parse_auth_metadata(
        "{\"issuer\":\"https://idp.example\","
        "\"authorization_endpoint\":\"https://idp.example/auth\","
        "\"token_endpoint\":\"http://idp.example/token\","
        "\"code_challenge_methods_supported\":[\"S256\"],"
        "\"response_types_supported\":[\"code\"],"
        "\"grant_types_supported\":[\"authorization_code\"]}",
        "https://matrix.example",
        &error);
    g_assert_null(found);
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "cleartext"));
    g_clear_error(&error);

    found = clawt_matrix_parse_auth_metadata(
        "{\"issuer\":\"http://127.0.0.2\","
        "\"authorization_endpoint\":\"http://127.0.0.2/auth\","
        "\"token_endpoint\":\"http://127.0.0.2/token\","
        "\"code_challenge_methods_supported\":[\"S256\"],"
        "\"response_types_supported\":[\"code\"],"
        "\"grant_types_supported\":[\"authorization_code\"]}",
        "http://127.0.0.2",
        &error);
    g_assert_no_error(error);
    g_assert_nonnull(found);
    g_assert_cmpstr(found->token_endpoint, ==, "http://127.0.0.2/token");
}

/* ── Login ───────────────────────────────────────────────────────── */

static void
test_a_successful_login_is_read(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtMatrixLogin) login = NULL;

    login = clawt_matrix_parse_login(
        "{\"user_id\":\"@agent:example.org\","
        "\"access_token\":\"syt_abc\","
        "\"device_id\":\"ABCDEF\","
        "\"home_server\":\"example.org\"}", &error);

    g_assert_no_error(error);
    g_assert_nonnull(login);
    g_assert_cmpstr(login->user_id, ==, "@agent:example.org");
    g_assert_cmpstr(login->access_token, ==, "syt_abc");
    g_assert_cmpstr(login->device_id, ==, "ABCDEF");
}

/*
 * The server's own message is what a person can act on.  "Invalid
 * password" tells them what to do; a status code does not.
 */
static void
test_the_servers_own_words_survive(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtMatrixLogin) login = NULL;

    login = clawt_matrix_parse_login(
        "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"Invalid password\"}",
        &error);

    g_assert_null(login);
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "Invalid password"));
    g_assert_nonnull(strstr(error->message, "M_FORBIDDEN"));
}

/*
 * Some deployments answer 200 with an errcode, which would otherwise
 * become a login with no token that fails much later and elsewhere.
 */
static void
test_an_errcode_is_an_error_whatever_the_status(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_null(clawt_matrix_parse_login(
        "{\"errcode\":\"M_LIMIT_EXCEEDED\",\"error\":\"Too many requests\","
        "\"retry_after_ms\":4000}", &error));
    g_assert_nonnull(error);
}

static void
test_a_login_with_no_token_is_refused(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_null(clawt_matrix_parse_login(
        "{\"user_id\":\"@agent:example.org\"}", &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
}

static void
test_rubbish_is_refused(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_null(clawt_matrix_parse_login(NULL, &error));
    g_assert_nonnull(error);
    g_clear_error(&error);

    g_assert_null(clawt_matrix_parse_login("<html>403 Forbidden</html>",
                                           &error));
    g_assert_nonnull(error);
    g_clear_error(&error);

    g_assert_null(clawt_matrix_parse_login("[1, 2, 3]", &error));
    g_assert_nonnull(error);
}

/* ── Rooms ───────────────────────────────────────────────────────── */

static void
test_joined_rooms_are_read(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) rooms = NULL;

    rooms = clawt_matrix_parse_joined_rooms(
        "{\"joined_rooms\":[\"!a:example.org\",\"!b:example.org\"]}", &error);

    g_assert_no_error(error);
    g_assert_nonnull(rooms);
    g_assert_cmpuint(rooms->len, ==, 2);
    g_assert_cmpstr(((ClawtMatrixRoom *)g_ptr_array_index(rooms, 0))->id, ==,
                    "!a:example.org");
}

static void
test_an_account_in_no_rooms_is_not_an_error(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) rooms = NULL;

    rooms = clawt_matrix_parse_joined_rooms("{\"joined_rooms\":[]}", &error);

    g_assert_no_error(error);
    g_assert_nonnull(rooms);
    g_assert_cmpuint(rooms->len, ==, 0);
}

static void
test_a_rejected_room_list_is_an_error(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_null(clawt_matrix_parse_joined_rooms(
        "{\"errcode\":\"M_UNKNOWN_TOKEN\",\"error\":\"Invalid access token\"}",
        &error));
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "Invalid access token"));
    g_clear_error(&error);

    g_assert_null(clawt_matrix_parse_joined_rooms("{}", &error));
    g_assert_nonnull(error);
}

/*
 * The label is what a person picks from, so it falls back the way a
 * person would read it: the name, then the alias, then the id.
 */
static void
test_a_room_describes_itself(void)
{
    ClawtMatrixRoom room = { NULL, NULL, NULL };
    g_autofree gchar *by_id = NULL;
    g_autofree gchar *by_alias = NULL;
    g_autofree gchar *by_name = NULL;

    room.id = (gchar *)"!abc:example.org";
    by_id = clawt_matrix_room_describe(&room);
    g_assert_cmpstr(by_id, ==, "!abc:example.org");

    room.alias = (gchar *)"#ops:example.org";
    by_alias = clawt_matrix_room_describe(&room);
    g_assert_cmpstr(by_alias, ==, "#ops:example.org");

    room.name = (gchar *)"Fleet ops";
    by_name = clawt_matrix_room_describe(&room);
    g_assert_cmpstr(by_name, ==, "Fleet ops");
}

/*
 * The token endpoint has to share the issuer's origin. A document that
 * keeps authorization on the real IdP and points the token endpoint at
 * somebody else is how a code and a refresh token are stolen.
 */
static void
test_a_cross_origin_token_endpoint_is_refused(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtMatrixDiscovery) found = NULL;

    found = clawt_matrix_parse_auth_metadata(
        "{\"issuer\":\"https://idp.example\","
        "\"authorization_endpoint\":\"https://idp.example/auth\","
        "\"token_endpoint\":\"https://attacker.example/token\","
        "\"registration_endpoint\":\"https://idp.example/register\","
        "\"code_challenge_methods_supported\":[\"S256\"],"
        "\"response_types_supported\":[\"code\"],"
        "\"grant_types_supported\":[\"authorization_code\"]}",
        "https://matrix.example",
        &error);
    g_assert_null(found);
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "origin"));
}

/* ── Discovery fetches ───────────────────────────────────────────── */

typedef struct {
    const gchar *kind;
    gchar       *base;
} DiscServer;

typedef struct {
    gboolean              done;
    gboolean              timed_out;
    ClawtMatrixDiscovery *found;
    GError               *error;
} DiscWait;

static void
disc_reply(SoupServerMessage *message, guint status, const gchar *body,
           const gchar *location)
{
    soup_server_message_set_status(message, status, NULL);

    if (location != NULL)
        soup_message_headers_replace(
            soup_server_message_get_response_headers(message),
            "Location", location);

    if (body != NULL)
        soup_server_message_set_response(message, "application/json",
                                         SOUP_MEMORY_COPY, body, strlen(body));
}

static gchar *
disc_metadata(const gchar *issuer, const gchar *token)
{
    return g_strdup_printf(
        "{\"issuer\":\"%s\","
        "\"authorization_endpoint\":\"%s/authorize\","
        "\"token_endpoint\":\"%s\","
        "\"registration_endpoint\":\"%s/register\","
        "\"code_challenge_methods_supported\":[\"S256\"],"
        "\"response_types_supported\":[\"code\"],"
        "\"grant_types_supported\":[\"authorization_code\","
        "\"refresh_token\"]}",
        issuer, issuer, token, issuer);
}

static void
disc_serve(SoupServer *server, SoupServerMessage *message,
           const char *path, GHashTable *query, gpointer user_data)
{
    DiscServer *disc = user_data;
    g_autofree gchar *landed = NULL;
    g_autofree gchar *doc = NULL;
    g_autofree gchar *pad = NULL;
    g_autofree gchar *huge = NULL;

    (void)server;
    (void)query;

    if (g_strcmp0(disc->kind, "redirect") == 0 &&
        g_strcmp0(path, "/_matrix/client/v3/login") == 0) {
        landed = g_strdup_printf("%s/landed", disc->base);
        disc_reply(message, 302, NULL, landed);
        return;
    }

    if (g_strcmp0(path, "/landed") == 0) {
        disc_reply(message, 200,
                   "{\"flows\":[{\"type\":\"m.login.password\"}]}", NULL);
        return;
    }

    if (g_strcmp0(disc->kind, "mismatch") == 0 &&
        g_strcmp0(path, "/.well-known/matrix/client") == 0) {
        doc = g_strdup_printf(
            "{\"org.matrix.msc2965.authentication\":{\"issuer\":\"%s/issuer\"}}",
            disc->base);
        disc_reply(message, 200, doc, NULL);
        return;
    }

    /*
     * The old builder asks for this path and drops the issuer path.
     * A matching document here is what a broken fetch accepts.
     */
    if (g_strcmp0(disc->kind, "mismatch") == 0 &&
        (g_strcmp0(path, "/.well-known/openid-configuration") == 0 ||
         g_strcmp0(path, "/issuer/.well-known/openid-configuration") == 0)) {
        g_autofree gchar *token = g_strdup_printf("%s/token", disc->base);

        doc = disc_metadata(disc->base, token);
        disc_reply(message, 200, doc, NULL);
        return;
    }

    /*
     * The issuer has a path. Its document lives under that path, names
     * that issuer exactly, and keeps the token endpoint on its origin.
     * Nothing is served at the root, so a builder that drops the path
     * finds a 404 and no OIDC.
     */
    if (g_strcmp0(disc->kind, "issuer-path") == 0 &&
        g_strcmp0(path, "/.well-known/matrix/client") == 0) {
        doc = g_strdup_printf(
            "{\"org.matrix.msc2965.authentication\":{\"issuer\":\"%s/issuer\"}}",
            disc->base);
        disc_reply(message, 200, doc, NULL);
        return;
    }

    if (g_strcmp0(disc->kind, "issuer-path") == 0 &&
        g_strcmp0(path, "/issuer/.well-known/openid-configuration") == 0) {
        g_autofree gchar *issuer = g_strdup_printf("%s/issuer", disc->base);
        g_autofree gchar *token = g_strdup_printf("%s/issuer/token",
                                                  disc->base);

        doc = disc_metadata(issuer, token);
        disc_reply(message, 200, doc, NULL);
        return;
    }

    if (g_strcmp0(disc->kind, "oversize") == 0 &&
        g_strcmp0(path, "/_matrix/client/v1/auth_metadata") == 0) {
        g_autofree gchar *token = g_strdup_printf("%s/token", disc->base);
        g_autofree gchar *small = disc_metadata(disc->base, token);

        pad = g_malloc(300 * 1024 + 1);
        memset(pad, ' ', 300 * 1024);
        pad[300 * 1024] = '\0';
        huge = g_strdup_printf("%s%s", pad, small);
        disc_reply(message, 200, huge, NULL);
        return;
    }

    disc_reply(message, 404, "{}", NULL);
}

static void
on_discovered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    DiscWait *wait = user_data;

    (void)source;

    if (wait->done)
        return;

    wait->found = clawt_matrix_discover_finish(result, &wait->error);
    wait->done = TRUE;
}

static gboolean
disc_timeout(gpointer data)
{
    DiscWait *wait = data;

    wait->timed_out = TRUE;
    wait->done = TRUE;

    return G_SOURCE_REMOVE;
}

static void
discover_against(const gchar *kind, DiscWait *wait)
{
    DiscServer disc = { kind, NULL };
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(GError) error = NULL;
    GSList *uris;
    guint timer;

    soup_server_add_handler(server, NULL, disc_serve, &disc, NULL);
    g_assert_true(soup_server_listen_local(server, 0,
                                           SOUP_SERVER_LISTEN_IPV4_ONLY,
                                           &error));
    g_assert_no_error(error);
    uris = soup_server_get_uris(server);
    disc.base = g_strdup_printf("http://127.0.0.1:%d",
                                g_uri_get_port(uris->data));
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

    memset(wait, 0, sizeof(*wait));
    clawt_matrix_discover_async(disc.base, NULL, on_discovered, wait);
    timer = g_timeout_add_seconds(8, disc_timeout, wait);

    while (!wait->done)
        g_main_context_iteration(NULL, TRUE);

    if (!wait->timed_out)
        g_source_remove(timer);

    g_free(disc.base);
}

static void
test_a_redirect_during_discovery_is_refused(void)
{
    DiscWait wait;

    discover_against("redirect", &wait);
    g_assert_false(wait.timed_out);
    g_assert_null(wait.found);
    g_assert_nonnull(wait.error);
    g_assert_nonnull(strstr(wait.error->message, "redirect"));
    g_clear_error(&wait.error);
}

/*
 * Well-known announces issuer <base>/issuer. The document served at
 * that issuer's openid-configuration path names a different issuer.
 * The document at the path the old builder fetches matches, so a pass
 * here is the new check and not a 404.
 */
static void
test_an_issuer_mismatch_is_refused(void)
{
    DiscWait wait;

    discover_against("mismatch", &wait);
    g_assert_false(wait.timed_out);
    g_assert_null(wait.found);
    g_assert_nonnull(wait.error);
    g_assert_nonnull(strstr(wait.error->message, "issuer"));
    g_clear_error(&wait.error);
}

/*
 * OIDC discovery appends to the issuer: https://host/issuer becomes
 * https://host/issuer/.well-known/openid-configuration. The issuer that
 * comes back is the announced one, path and all.
 */
static void
test_an_issuer_path_is_kept(void)
{
    DiscWait wait;
    g_autofree gchar *suffix = NULL;

    discover_against("issuer-path", &wait);
    g_assert_false(wait.timed_out);
    g_assert_no_error(wait.error);
    g_assert_nonnull(wait.found);
    g_assert_true(g_str_has_suffix(wait.found->issuer, "/issuer"));
    g_assert_true(g_str_has_suffix(wait.found->token_endpoint,
                                   "/issuer/token"));
    clawt_matrix_discovery_free(wait.found);
}

/*
 * A remote homeserver may not send the code or the refresh token to
 * cleartext, not even to a loopback address: http://127.0.0.1 on a
 * remote server's say-so is somebody else's listener on this machine.
 * Only a homeserver that is itself loopback (a test server, a local
 * Synapse) may use http endpoints. The authorization endpoint must be
 * https as well, though it may be another origin.
 */
static void
test_http_endpoints_need_a_loopback_homeserver(void)
{
    static const gchar *const loopback_doc =
        "{\"issuer\":\"http://127.0.0.1:9\","
        "\"authorization_endpoint\":\"http://127.0.0.1:9/auth\","
        "\"token_endpoint\":\"http://127.0.0.1:9/token\","
        "\"code_challenge_methods_supported\":[\"S256\"],"
        "\"response_types_supported\":[\"code\"],"
        "\"grant_types_supported\":[\"authorization_code\"]}";
    g_autoptr(GError) error = NULL;
    ClawtMatrixDiscovery *found;

    found = clawt_matrix_parse_auth_metadata(loopback_doc,
                                             "https://matrix.example",
                                             &error);
    g_assert_null(found);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_clear_error(&error);

    found = clawt_matrix_parse_auth_metadata(loopback_doc,
                                             "http://127.0.0.1:8008", &error);
    g_assert_no_error(error);
    g_assert_nonnull(found);
    clawt_matrix_discovery_free(found);

    /* https issuer and token, cleartext authorization: refused. */
    found = clawt_matrix_parse_auth_metadata(
        "{\"issuer\":\"https://idp.example\","
        "\"authorization_endpoint\":\"http://login.example/auth\","
        "\"token_endpoint\":\"https://idp.example/token\","
        "\"code_challenge_methods_supported\":[\"S256\"],"
        "\"response_types_supported\":[\"code\"],"
        "\"grant_types_supported\":[\"authorization_code\"]}",
        "https://matrix.example", &error);
    g_assert_null(found);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_clear_error(&error);

    /* A registration endpoint off the issuer's origin: refused. */
    found = clawt_matrix_parse_auth_metadata(
        "{\"issuer\":\"https://idp.example\","
        "\"authorization_endpoint\":\"https://login.example/auth\","
        "\"token_endpoint\":\"https://idp.example/token\","
        "\"registration_endpoint\":\"https://other.example/register\","
        "\"code_challenge_methods_supported\":[\"S256\"],"
        "\"response_types_supported\":[\"code\"],"
        "\"grant_types_supported\":[\"authorization_code\"]}",
        "https://matrix.example", &error);
    g_assert_null(found);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
}

/*
 * The cap is a cap only if the body is not read first. The server sends
 * 300 KiB and then stalls without finishing: a client that reads the
 * whole body before measuring it waits for the rest until the session
 * timeout, and the 8 s watchdog here sees that as a hang. @chunked
 * sends no length at all, so the refusal has to come from counting.
 */
static void
discover_stalled(gboolean chunked)
{
    ClawtTestStall *stall;
    g_autofree gchar *base = NULL;
    DiscWait wait;
    gint64 started;
    guint timer;

    stall = clawt_test_stall_start("/_matrix/client/v1/auth_metadata",
                                   chunked, 300 * 1024);
    base = clawt_test_stall_base(stall);
    memset(&wait, 0, sizeof(wait));
    started = g_get_monotonic_time();
    clawt_matrix_discover_async(base, NULL, on_discovered, &wait);
    timer = g_timeout_add_seconds(8, disc_timeout, &wait);

    while (!wait.done)
        g_main_context_iteration(NULL, TRUE);

    if (!wait.timed_out)
        g_source_remove(timer);

    clawt_test_stall_stop(stall);
    g_assert_false(wait.timed_out);
    g_assert_cmpint(g_get_monotonic_time() - started, <, 5 * G_USEC_PER_SEC);
    g_assert_null(wait.found);
    g_assert_nonnull(wait.error);
    g_assert_nonnull(strstr(wait.error->message, "larger than"));
    g_clear_error(&wait.error);
}

static void
test_a_declared_oversize_body_is_not_read(void)
{
    discover_stalled(FALSE);
}

static void
test_an_undeclared_oversize_body_is_cut_off(void)
{
    discover_stalled(TRUE);
}

static void
test_an_oversize_discovery_body_is_refused(void)
{
    DiscWait wait;

    discover_against("oversize", &wait);
    g_assert_false(wait.timed_out);
    g_assert_null(wait.found);
    g_assert_nonnull(wait.error);
    g_assert_nonnull(strstr(wait.error->message, "larger than"));
    g_clear_error(&wait.error);
}

/* ── A login body is a secret ───────────────────────────────────── */

static void
serve_login(SoupServer *server, SoupServerMessage *message, const char *path,
            GHashTable *query, gpointer user_data)
{
    static const gchar answer[] =
        "{\"access_token\":\"syt_TOKEN_477\",\"user_id\":\"@a:b\","
        "\"device_id\":\"D\"}";

    (void)server;
    (void)path;
    (void)query;
    (void)user_data;
    soup_server_message_set_status(message, 200, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_STATIC, answer,
                                     sizeof(answer) - 1);
}

typedef struct {
    gboolean          done;
    ClawtMatrixLogin *login;
    GError           *error;
} LoginWait;

static void
on_token_login(GObject *source, GAsyncResult *result, gpointer user_data)
{
    LoginWait *wait = user_data;

    (void)source;
    wait->login = clawt_matrix_login_finish(result, &wait->error);
    wait->done = TRUE;
}

/*
 * The SSO loginToken goes out in a JSON body. The copy libsoup holds is
 * wiped when libsoup lets go of it, the same as an OAuth form.
 */
static void
test_the_login_token_body_is_wiped(void)
{
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *base = NULL;
    LoginWait wait = { 0 };
    GSList *uris;
    guint before;
    gint64 until;

    soup_server_add_handler(server, NULL, serve_login, NULL, NULL);
    g_assert_true(soup_server_listen_local(server, 0,
                                           SOUP_SERVER_LISTEN_IPV4_ONLY,
                                           &error));
    g_assert_no_error(error);
    uris = soup_server_get_uris(server);
    base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

    before = clawt_http_wipe_count(CLAWT_HTTP_WIPE_REQUEST);
    clawt_matrix_login_token_async(base, "ltok_SECRET_477", NULL, NULL,
                                   on_token_login, &wait);
    while (!wait.done)
        g_main_context_iteration(NULL, TRUE);
    g_assert_no_error(wait.error);
    g_assert_nonnull(wait.login);
    clawt_matrix_login_free(wait.login);

    /* libsoup drops the request body once the message is done with. */
    until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    while (clawt_http_wipe_count(CLAWT_HTTP_WIPE_REQUEST) == before &&
           g_get_monotonic_time() < until)
        g_main_context_iteration(NULL, FALSE);
    g_assert_cmpuint(clawt_http_wipe_count(CLAWT_HTTP_WIPE_REQUEST), >,
                     before);
    soup_server_disconnect(server);
}

/* ── Sending ─────────────────────────────────────────────────────── */

/* A homeserver that keeps what it was sent, and answers @status. */
typedef struct {
    guint      status;
    GPtrArray *paths;   /* each request's method and path */
    gchar     *auth;
    gchar     *body;
} Homeserver;

static void
homeserver_serve(SoupServer *server, SoupServerMessage *message,
                 const char *path, GHashTable *query, gpointer user_data)
{
    Homeserver *hs = user_data;
    SoupMessageBody *body = soup_server_message_get_request_body(message);
    g_autoptr(GBytes) bytes = soup_message_body_flatten(body);
    const gchar *reply = hs->status == 200
        ? "{\"event_id\":\"$ev1\"}"
        : "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"You are not in this room.\"}";

    (void)server;
    (void)query;
    g_ptr_array_add(hs->paths, g_strdup_printf("%s %s",
        soup_server_message_get_method(message), path));
    g_free(hs->auth);
    hs->auth = g_strdup(soup_message_headers_get_one(
        soup_server_message_get_request_headers(message), "Authorization"));
    g_free(hs->body);
    hs->body = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
    soup_server_message_set_status(message, hs->status, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_COPY, reply, strlen(reply));
}

typedef struct {
    gboolean  done;
    gboolean  ok;
    GError   *error;
} Sent;

static void
on_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Sent *sent = user_data;

    (void)source;
    sent->ok = clawt_matrix_send_text_finish(result, &sent->error);
    sent->done = TRUE;
}

static void
send_and_wait(const gchar *base, const gchar *room, const gchar *seed,
              Sent *sent)
{
    clawt_matrix_send_text_async(base, "tok-123", room,
                                 "Summary: answered", seed, NULL, on_sent, sent);
    while (!sent->done)
        g_main_context_iteration(NULL, TRUE);
}

/*
 * A post is a PUT of an m.notice to the room, with the token as a
 * bearer header; the same seed is the same transaction, so a retry is
 * one message; and a refusal arrives in the server's own words.
 */
static void
test_a_notice_is_posted(void)
{
    Homeserver hs = { 200, g_ptr_array_new_with_free_func(g_free), NULL, NULL };
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *base = NULL;
    GSList *uris;
    Sent first = { FALSE, FALSE, NULL };
    Sent again = { FALSE, FALSE, NULL };
    Sent refused = { FALSE, FALSE, NULL };
    Sent bad_room = { FALSE, FALSE, NULL };

    soup_server_add_handler(server, NULL, homeserver_serve, &hs, NULL);
    g_assert_true(soup_server_listen_local(server, 0,
                                           SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
    g_assert_no_error(error);
    uris = soup_server_get_uris(server);
    base = g_strdup_printf("http://127.0.0.1:%d", g_uri_get_port(uris->data));
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

    send_and_wait(base, "!ops:example.org", "seed-1", &first);
    g_assert_no_error(first.error);
    g_assert_true(first.ok);
    g_assert_cmpuint(hs.paths->len, ==, 1);
    g_assert_true(g_str_has_prefix(g_ptr_array_index(hs.paths, 0),
        "PUT /_matrix/client/v3/rooms/!ops:example.org/send/m.room.message/clawt"));
    g_assert_cmpstr(hs.auth, ==, "Bearer tok-123");
    g_assert_nonnull(strstr(hs.body, "\"msgtype\":\"m.notice\""));
    g_assert_nonnull(strstr(hs.body, "\"body\":\"Summary: answered\""));

    send_and_wait(base, "!ops:example.org", "seed-1", &again);
    g_assert_true(again.ok);
    g_assert_cmpstr(g_ptr_array_index(hs.paths, 1), ==,
                    g_ptr_array_index(hs.paths, 0));

    hs.status = 403;
    send_and_wait(base, "!ops:example.org", "seed-2", &refused);
    g_assert_false(refused.ok);
    g_assert_nonnull(refused.error);
    g_assert_nonnull(strstr(refused.error->message, "not in this room"));

    /* Not a Matrix room id: nothing is sent. */
    send_and_wait(base, "dm:chief:w1", "seed-3", &bad_room);
    g_assert_false(bad_room.ok);
    g_assert_error(bad_room.error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_cmpuint(hs.paths->len, ==, 3);

    g_clear_error(&refused.error);
    g_clear_error(&bad_room.error);
    g_ptr_array_unref(hs.paths);
    g_free(hs.auth);
    g_free(hs.body);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/matrix/base-url", test_the_forms_people_type);
    g_test_add_func("/matrix/base-url-path", test_a_path_is_refused);
    g_test_add_func("/matrix/base-url-nonsense", test_nonsense_is_refused);
    g_test_add_func("/matrix/cleartext-remote",
                    test_cleartext_to_a_remote_host_is_refused);
    g_test_add_func("/matrix/cleartext-metadata",
                    test_cleartext_metadata_names_the_refusal);
    g_test_add_func("/matrix/cross-origin-token",
                    test_a_cross_origin_token_endpoint_is_refused);
    g_test_add_func("/matrix/discovery-redirect",
                    test_a_redirect_during_discovery_is_refused);
    g_test_add_func("/matrix/discovery-issuer-mismatch",
                    test_an_issuer_mismatch_is_refused);
    g_test_add_func("/matrix/discovery-oversize",
                    test_an_oversize_discovery_body_is_refused);
    g_test_add_func("/matrix/discovery-oversize-declared",
                    test_a_declared_oversize_body_is_not_read);
    g_test_add_func("/matrix/discovery-oversize-undeclared",
                    test_an_undeclared_oversize_body_is_cut_off);
    g_test_add_func("/matrix/discovery-issuer-path",
                    test_an_issuer_path_is_kept);
    g_test_add_func("/matrix/http-needs-loopback-homeserver",
                    test_http_endpoints_need_a_loopback_homeserver);
    g_test_add_func("/matrix/login", test_a_successful_login_is_read);
    g_test_add_func("/matrix/login-token-body-wiped",
                    test_the_login_token_body_is_wiped);
    g_test_add_func("/matrix/login-wrong-types",
                    test_wrong_typed_login_fields_are_not_criticals);
    g_test_add_func("/matrix/metadata-wrong-types",
                    test_wrong_typed_metadata_is_not_a_critical);
    g_test_add_func("/matrix/login-error",
                    test_the_servers_own_words_survive);
    g_test_add_func("/matrix/login-errcode-with-200",
                    test_an_errcode_is_an_error_whatever_the_status);
    g_test_add_func("/matrix/login-no-token",
                    test_a_login_with_no_token_is_refused);
    g_test_add_func("/matrix/login-rubbish", test_rubbish_is_refused);
    g_test_add_func("/matrix/rooms", test_joined_rooms_are_read);
    g_test_add_func("/matrix/rooms-empty",
                    test_an_account_in_no_rooms_is_not_an_error);
    g_test_add_func("/matrix/rooms-rejected",
                    test_a_rejected_room_list_is_an_error);
    g_test_add_func("/matrix/room-label", test_a_room_describes_itself);
    g_test_add_func("/matrix/send", test_a_notice_is_posted);

    return g_test_run();
}
