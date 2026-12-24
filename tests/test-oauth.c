/*
 * test-oauth.c - The flows that obtain a credential
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Everything that reads a wire format is tested here without a socket,
 * which is most of what can go wrong: a token response arrives once,
 * from a server nobody controls, and a mistake in reading it is
 * otherwise only reproducible by starting a whole flow again.
 *
 * The two tests that do speak HTTP stand up a provider of their own on
 * loopback and sit behind CLAWT_TEST_INTEGRATION, because `make test`
 * opens no sockets.  They are the ones that prove the poll loop
 * terminates -- the classification is pure and covered above, but a
 * device flow can classify every response perfectly and still never
 * finish if the timer is wrong.
 */

#include "clawtilla.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <libsoup/soup.h>
#include <gio/gunixsocketaddress.h>
#include <sys/stat.h>
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "clawt-test-stall.h"
#include "clawt-http.h"

static gboolean
integration_enabled(void)
{
    return g_getenv("CLAWT_TEST_INTEGRATION") != NULL;
}

/* ── Reading a token ─────────────────────────────────────────────── */

static void
test_a_token_is_read(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtOauthToken) token = NULL;
    const gchar *json =
        "{\"access_token\":\"gho_abc\",\"token_type\":\"bearer\","
        "\"scope\":\"repo read:org\",\"refresh_token\":\"ghr_xyz\","
        "\"expires_in\":3600}";

    token = clawt_oauth_token_parse(json, -1, 1000, &error);

    g_assert_no_error(error);
    g_assert_nonnull(token);
    g_assert_cmpstr(token->access_token, ==, "gho_abc");
    g_assert_cmpstr(token->refresh_token, ==, "ghr_xyz");
    g_assert_cmpstr(token->scopes, ==, "repo read:org");
    g_assert_cmpint(token->expires_at, ==, 4600);
}

/*
 * The field on the wire is a duration and the field we keep is an
 * instant.  Storing the duration as it came makes every restart look
 * like a fresh hour, so a token that expired overnight reads as valid
 * each morning and fails on the first call made with it.
 */
static void
test_expiry_is_absolute_not_a_duration(void)
{
    g_autoptr(ClawtOauthToken) token = NULL;

    token = clawt_oauth_token_parse("{\"access_token\":\"a\","
                                    "\"expires_in\":60}", -1, 5000, NULL);

    g_assert_nonnull(token);
    g_assert_cmpint(token->expires_at, ==, 5060);

    g_assert_false(clawt_oauth_token_is_expired(token, 5000, 0));
    g_assert_true(clawt_oauth_token_is_expired(token, 5061, 0));

    /* And the headroom is what keeps a call from expiring in flight. */
    g_assert_false(clawt_oauth_token_is_expired(token, 5000, 30));
    g_assert_true(clawt_oauth_token_is_expired(token, 5040, 30));
}

/*
 * A token with no expires_in does not expire.  Treating a missing field
 * as zero would make every such token permanently stale and send the
 * refresher into a loop against a provider that has nothing to refresh.
 */
static void
test_a_token_without_an_expiry_never_expires(void)
{
    g_autoptr(ClawtOauthToken) token = NULL;

    token = clawt_oauth_token_parse("{\"access_token\":\"a\"}", -1, 5000,
                                    NULL);

    g_assert_nonnull(token);
    g_assert_cmpint(token->expires_at, ==, 0);
    g_assert_false(clawt_oauth_token_is_expired(token, G_MAXINT64 - 1, 0));
}

/* Providers send this both ways, and reading only one loses the value. */
static void
test_a_numeric_field_may_arrive_as_a_string(void)
{
    g_autoptr(ClawtOauthToken) token = NULL;

    token = clawt_oauth_token_parse("{\"access_token\":\"a\","
                                    "\"expires_in\":\"3600\"}", -1, 0, NULL);

    g_assert_nonnull(token);
    g_assert_cmpint(token->expires_at, ==, 3600);
}

static void
test_a_response_with_no_token_is_an_error(void)
{
    g_autoptr(GError) error = NULL;
    ClawtOauthToken *token;

    token = clawt_oauth_token_parse("{\"token_type\":\"bearer\"}", -1, 0,
                                    &error);

    g_assert_null(token);
    g_assert_nonnull(error);
}

static void
test_a_token_survives_a_round_trip_through_a_file(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-oauth-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "token.json", NULL);
    g_autoptr(ClawtOauthToken) written = NULL;
    g_autoptr(ClawtOauthToken) read_back = NULL;
    g_autoptr(GError) error = NULL;
    struct stat info;

    written = clawt_oauth_token_parse("{\"access_token\":\"a\","
                                      "\"refresh_token\":\"r\","
                                      "\"scope\":\"x y\","
                                      "\"expires_in\":100}", -1, 900, NULL);

    g_assert_true(clawt_oauth_token_save(written, path, &error));
    g_assert_no_error(error);

    /* A credential file that anyone can read is not a credential file. */
    g_assert_cmpint(stat(path, &info), ==, 0);
    g_assert_cmpint(info.st_mode & 0777, ==, 0600);

    read_back = clawt_oauth_token_load(path, &error);

    g_assert_no_error(error);
    g_assert_nonnull(read_back);
    g_assert_cmpstr(read_back->access_token, ==, "a");
    g_assert_cmpstr(read_back->refresh_token, ==, "r");
    g_assert_cmpstr(read_back->scopes, ==, "x y");

    /*
     * The instant, not the duration.  A file that stored `expires_in`
     * would read back as valid for another 100 seconds however long ago
     * it was written.
     */
    g_assert_cmpint(read_back->expires_at, ==, 1000);

    g_unlink(path);
    g_rmdir(dir);
}

/* ── Device codes ────────────────────────────────────────────────── */

static void
test_a_device_code_is_read(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtDeviceCode) code = NULL;
    const gchar *json =
        "{\"device_code\":\"dc-secret\",\"user_code\":\"WDJB-MJHT\","
        "\"verification_uri\":\"https://github.com/login/device\","
        "\"expires_in\":900,\"interval\":5}";

    code = clawt_oauth_parse_device_code(json, -1, 100, &error);

    g_assert_no_error(error);
    g_assert_nonnull(code);
    g_assert_cmpstr(code->user_code, ==, "WDJB-MJHT");
    g_assert_cmpstr(code->device_code, ==, "dc-secret");
    g_assert_cmpint(code->interval, ==, 5);
    g_assert_cmpint(code->expires_at, ==, 1000);
}

/*
 * Some providers still send the draft's spelling.  Accepting only one
 * leaves the person holding a code and no page to type it into.
 */
static void
test_either_spelling_of_the_verification_page_is_accepted(void)
{
    g_autoptr(ClawtDeviceCode) code = NULL;

    code = clawt_oauth_parse_device_code(
        "{\"device_code\":\"d\",\"user_code\":\"U\","
        "\"verification_url\":\"https://example.test/activate\"}", -1, 0,
        NULL);

    g_assert_nonnull(code);
    g_assert_cmpstr(code->verification_uri, ==, "https://example.test/activate");
}

/* A zero or missing interval must not become a busy loop. */
static void
test_a_missing_interval_gets_a_sane_one(void)
{
    g_autoptr(ClawtDeviceCode) code = NULL;

    code = clawt_oauth_parse_device_code(
        "{\"device_code\":\"d\",\"user_code\":\"U\","
        "\"verification_uri\":\"https://example.test/\",\"interval\":0}",
        -1, 0, NULL);

    g_assert_nonnull(code);
    g_assert_cmpint(code->interval, >=, 1);
}

static void
test_a_refusal_to_start_a_flow_is_reported(void)
{
    g_autoptr(GError) error = NULL;
    ClawtDeviceCode *code;

    code = clawt_oauth_parse_device_code(
        "{\"error\":\"unauthorized_client\","
        "\"error_description\":\"device flow is not enabled\"}", -1, 0,
        &error);

    g_assert_null(code);
    g_assert_nonnull(error);
    g_assert_nonnull(g_strstr_len(error->message, -1,
                                  "device flow is not enabled"));
}

/* ── Classifying a poll ──────────────────────────────────────────── */

/*
 * The one that decides whether a device flow can ever succeed.
 *
 * A provider answers a poll for a code nobody has entered yet with 400
 * Bad Request and `authorization_pending` in the body.  Read as an HTTP
 * failure that is a terminal error on the very first poll, and the flow
 * never once completes while looking entirely reasonable.
 */
static void
test_pending_is_not_a_failure(void)
{
    g_autofree gchar *message = NULL;
    ClawtOauthToken *token = NULL;

    g_assert_cmpint(clawt_oauth_read_poll(
                        "{\"error\":\"authorization_pending\"}", -1, 0,
                        &token, &message),
                    ==, CLAWT_OAUTH_POLL_PENDING);

    g_assert_null(token);
}

static void
test_each_poll_outcome_is_told_apart(void)
{
    struct {
        const gchar         *body;
        ClawtOauthPollResult expected;
    } cases[] = {
        { "{\"access_token\":\"a\"}",            CLAWT_OAUTH_POLL_GRANTED },
        { "{\"error\":\"authorization_pending\"}", CLAWT_OAUTH_POLL_PENDING },
        { "{\"error\":\"slow_down\"}",           CLAWT_OAUTH_POLL_SLOW_DOWN },
        { "{\"error\":\"access_denied\"}",       CLAWT_OAUTH_POLL_DENIED },
        { "{\"error\":\"expired_token\"}",       CLAWT_OAUTH_POLL_EXPIRED },
        { "{\"error\":\"invalid_grant\"}",       CLAWT_OAUTH_POLL_FAILED },
        { "not json at all",                     CLAWT_OAUTH_POLL_FAILED }
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree gchar *message = NULL;
        ClawtOauthToken *token = NULL;

        g_assert_cmpint(clawt_oauth_read_poll(cases[i].body, -1, 0, &token,
                                              &message),
                        ==, cases[i].expected);

        clawt_oauth_token_free(token);
    }
}

/* ── PKCE ────────────────────────────────────────────────────────── */

/*
 * The published vector from RFC 7636 appendix B.  Asserting against our
 * own output would pass just as happily with the padding left on, or
 * with base64 rather than base64url -- both of which every provider
 * rejects, and neither of which is visible by looking at the string.
 */
static void
test_the_challenge_matches_the_published_vector(void)
{
    g_autofree gchar *challenge = NULL;

    challenge = clawt_oauth_pkce_challenge(
        "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk");

    g_assert_cmpstr(challenge, ==,
                    "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
}

static void
test_a_verifier_is_unreserved_and_long_enough(void)
{
    g_autofree gchar *first = clawt_oauth_pkce_verifier();
    g_autofree gchar *second = clawt_oauth_pkce_verifier();
    const gchar *p;

    g_assert_nonnull(first);
    g_assert_nonnull(second);

    /* RFC 7636 asks for 43 to 128 characters. */
    g_assert_cmpint((gint)strlen(first), >=, 43);
    g_assert_cmpint((gint)strlen(first), <=, 128);

    /* Two in a row being equal would mean it is not random at all. */
    g_assert_cmpstr(first, !=, second);

    for (p = first; *p != '\0'; p++)
        g_assert_true(g_ascii_isalnum(*p) || *p == '-' || *p == '.' ||
                      *p == '_' || *p == '~');
}

static void
test_an_authorize_url_keeps_a_query_the_endpoint_already_had(void)
{
    g_autofree gchar *plain = NULL;
    g_autofree gchar *tenanted = NULL;

    plain = clawt_oauth_authorize_url("https://example.test/authorize", "cid",
                                      "http://127.0.0.1:8765/callback",
                                      "read", "st4te", "ch4llenge", NULL);

    g_assert_nonnull(g_strstr_len(plain, -1, "/authorize?response_type=code"));
    g_assert_nonnull(g_strstr_len(plain, -1, "code_challenge_method=S256"));
    g_assert_nonnull(g_strstr_len(plain, -1, "state=st4te"));

    /* The redirect must survive escaping intact. */
    g_assert_nonnull(g_strstr_len(plain, -1,
                                  "redirect_uri=http%3A%2F%2F127.0.0.1"
                                  "%3A8765%2Fcallback"));

    tenanted = clawt_oauth_authorize_url("https://example.test/authorize?t=1",
                                         "cid", "http://127.0.0.1/cb", NULL,
                                         "s", NULL, NULL);

    /* Appended, not replaced -- and no PKCE method without a challenge. */
    g_assert_nonnull(g_strstr_len(tenanted, -1, "?t=1&response_type=code"));
    g_assert_null(g_strstr_len(tenanted, -1, "code_challenge"));
}

/* ── The redirect ────────────────────────────────────────────────── */

static void
test_a_redirect_is_read(void)
{
    g_autofree gchar *code = NULL;
    g_autofree gchar *state = NULL;
    g_autofree gchar *failure = NULL;

    g_assert_true(clawt_oauth_parse_redirect("/callback?code=abc&state=xyz",
                                             &code, &state, &failure));

    g_assert_cmpstr(code, ==, "abc");
    g_assert_cmpstr(state, ==, "xyz");
    g_assert_null(failure);
}

static void
test_a_refusal_comes_back_through_the_redirect(void)
{
    g_autofree gchar *code = NULL;
    g_autofree gchar *state = NULL;
    g_autofree gchar *failure = NULL;

    g_assert_true(clawt_oauth_parse_redirect("/callback?error=access_denied",
                                             &code, &state, &failure));

    g_assert_null(code);
    g_assert_cmpstr(failure, ==, "access_denied");
}

/*
 * A browser fetches /favicon.ico of its own accord.  Treating any
 * request as the redirect would finish the flow with no code at all,
 * and the failure would look like the provider's fault.
 */
static void
test_a_request_that_is_not_the_redirect_is_not_one(void)
{
    g_assert_false(clawt_oauth_parse_redirect("/favicon.ico", NULL, NULL,
                                              NULL));
    g_assert_false(clawt_oauth_parse_redirect("/callback", NULL, NULL, NULL));
    g_assert_false(clawt_oauth_parse_redirect(NULL, NULL, NULL, NULL));
}

/*
 * Percent escapes and the query form's `+` are different spellings of
 * the same thing and both appear.  A state that fails to match by one
 * character is rejected as somebody else's reply.
 */
static void
test_escaping_in_a_redirect_is_undone(void)
{
    g_autofree gchar *code = NULL;
    g_autofree gchar *state = NULL;

    g_assert_true(clawt_oauth_parse_redirect(
        "/callback?code=a%2Fb%2Bc&state=one+two", &code, &state, NULL));

    g_assert_cmpstr(code, ==, "a/b+c");
    g_assert_cmpstr(state, ==, "one two");
}

/* ── A whole device flow, against a provider of our own ──────────── */

typedef struct {
    SoupServer *server;
    gchar      *base;
    guint       polls;
    GMainLoop  *loop;
} FakeProvider;

static void
handle_device(SoupServer *server, SoupServerMessage *message,
              const gchar *path, GHashTable *query, gpointer user_data)
{
    const gchar *body =
        "{\"device_code\":\"dc-secret\",\"user_code\":\"WDJB-MJHT\","
        "\"verification_uri\":\"https://example.test/device\","
        "\"expires_in\":300,\"interval\":1}";

    soup_server_message_set_status(message, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_COPY, body, strlen(body));
}

/*
 * Answers the way a real provider does: pending while nobody has typed
 * the code, one slow_down along the way, and the grant at the end --
 * each of them a 400 except the last.
 */
static void
handle_token(SoupServer *server, SoupServerMessage *message,
             const gchar *path, GHashTable *query, gpointer user_data)
{
    FakeProvider *fake = user_data;
    const gchar *body;
    guint status;

    fake->polls++;

    if (fake->polls == 1) {
        body = "{\"error\":\"authorization_pending\"}";
        status = SOUP_STATUS_BAD_REQUEST;
    } else if (fake->polls == 2) {
        body = "{\"error\":\"slow_down\"}";
        status = SOUP_STATUS_BAD_REQUEST;
    } else {
        body = "{\"access_token\":\"granted-at-last\","
               "\"refresh_token\":\"r\",\"token_type\":\"bearer\","
               "\"expires_in\":3600}";
        status = SOUP_STATUS_OK;
    }

    soup_server_message_set_status(message, status, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_COPY, body, strlen(body));
}

static FakeProvider *
fake_provider_new(void)
{
    FakeProvider *fake = g_new0(FakeProvider, 1);
    g_autoptr(GError) error = NULL;
    GSList *uris;

    fake->server = soup_server_new(NULL, NULL);

    soup_server_add_handler(fake->server, "/device", handle_device, fake,
                            NULL);
    soup_server_add_handler(fake->server, "/token", handle_token, fake, NULL);

    if (!soup_server_listen_local(fake->server, 0, 0, &error))
        g_error("cannot listen for the fake provider: %s", error->message);

    uris = soup_server_get_uris(fake->server);
    fake->base = g_uri_to_string(uris->data);
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

    /* g_uri_to_string() gives a trailing slash we would double up on. */
    if (g_str_has_suffix(fake->base, "/"))
        fake->base[strlen(fake->base) - 1] = '\0';

    fake->loop = g_main_loop_new(NULL, FALSE);

    return fake;
}

static void
fake_provider_free(FakeProvider *fake)
{
    soup_server_disconnect(fake->server);
    g_object_unref(fake->server);
    g_main_loop_unref(fake->loop);
    g_free(fake->base);
    g_free(fake);
}

static ClawtOauthToken *device_result = NULL;
static GError          *device_error = NULL;

static void
on_polled(GObject *source, GAsyncResult *result, gpointer user_data)
{
    FakeProvider *fake = user_data;

    device_result = clawt_oauth_device_poll_finish(result, &device_error);
    g_main_loop_quit(fake->loop);
}

static void
on_begun(GObject *source, GAsyncResult *result, gpointer user_data)
{
    FakeProvider *fake = user_data;
    g_autoptr(ClawtDeviceCode) code = NULL;
    g_autofree gchar *token_url = NULL;

    code = clawt_oauth_device_begin_finish(result, &device_error);

    if (code == NULL) {
        g_main_loop_quit(fake->loop);
        return;
    }

    g_assert_cmpstr(code->user_code, ==, "WDJB-MJHT");

    token_url = g_strconcat(fake->base, "/token", NULL);

    clawt_oauth_device_poll_async(token_url, "cid", NULL, code, NULL,
                                  on_polled, fake);
}

/*
 * The test that proves the loop terminates.
 *
 * Everything it exercises is invisible to the pure tests above: that a
 * 400 does not stop the flow, that the timer re-arms, that a slow_down
 * lengthens the interval without abandoning the attempt, and that the
 * grant is recognised when it finally comes.
 */
static void
test_a_device_flow_runs_to_a_grant(void)
{
    FakeProvider *fake;
    g_autofree gchar *device_url = NULL;

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    fake = fake_provider_new();
    device_url = g_strconcat(fake->base, "/device", NULL);

    clawt_oauth_device_begin_async(device_url, "cid", "repo", NULL, on_begun,
                                   fake);

    g_main_loop_run(fake->loop);

    g_assert_no_error(device_error);
    g_assert_nonnull(device_result);
    g_assert_cmpstr(device_result->access_token, ==, "granted-at-last");

    /* Three polls: pending, slow_down, granted. */
    g_assert_cmpint(fake->polls, ==, 3);

    g_clear_pointer(&device_result, clawt_oauth_token_free);
    g_clear_error(&device_error);
    fake_provider_free(fake);
}

static void
on_refreshed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    FakeProvider *fake = user_data;

    device_result = clawt_oauth_refresh_finish(result, &device_error);
    g_main_loop_quit(fake->loop);
}

static void
test_a_token_is_renewed(void)
{
    FakeProvider *fake;
    g_autofree gchar *token_url = NULL;

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    fake = fake_provider_new();

    /* Skip past the pending answers; a refresh is granted at once. */
    fake->polls = 2;

    token_url = g_strconcat(fake->base, "/token", NULL);

    clawt_oauth_refresh_async(token_url, "cid", NULL, "old-refresh", NULL,
                              FALSE, NULL, on_refreshed, fake);

    g_main_loop_run(fake->loop);

    g_assert_no_error(device_error);
    g_assert_nonnull(device_result);
    g_assert_cmpstr(device_result->access_token, ==, "granted-at-last");

    g_clear_pointer(&device_result, clawt_oauth_token_free);
    g_clear_error(&device_error);
    fake_provider_free(fake);
}

/*
 * An empty member is an absent one, all the way through.
 *
 * The guard that protects a working refresh token tests
 * `refresh_token == NULL`, and a provider answering a renewal with
 * `"refresh_token": ""` produced a non-NULL empty string -- so the
 * blank was stored over the good one and the guard written to prevent
 * exactly that could not see it.  The access token was the only field
 * that checked for empty, and it checked at its own read rather than at
 * the boundary; now the boundary does it, so no downstream `!= NULL`
 * test can be fooled again.
 *
 * The symptom is a slow one: the current access token keeps working for
 * its hour, and every renewal after that fails with the person asked to
 * re-authorise for a reason nothing on screen can explain.
 */
static void
test_an_empty_string_is_not_a_value(void)
{
    g_autoptr(ClawtOauthToken) token = NULL;

    token = clawt_oauth_token_parse(
        "{\"access_token\":\"a\",\"refresh_token\":\"\","
        "\"scope\":\"\",\"token_type\":\"\"}", -1, 1000, NULL);

    g_assert_nonnull(token);
    g_assert_null(token->refresh_token);
    g_assert_null(token->scopes);
    g_assert_null(token->token_type);
}

/* And an empty access token is still refused outright, as it always was. */
static void
test_an_empty_access_token_is_refused(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtOauthToken) token = NULL;

    token = clawt_oauth_token_parse("{\"access_token\":\"\"}", -1, 1000,
                                    &error);

    g_assert_null(token);
    g_assert_nonnull(error);
}

typedef struct {
    gboolean done;
    GError  *error;
    gchar   *code;
} RedirectDone;

static void
on_redirect_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    RedirectDone *done = user_data;

    done->code = clawt_oauth_await_redirect_finish(result, &done->error);
    done->done = TRUE;
}

static gboolean
redirect_watchdog(gpointer user_data)
{
    g_error("the redirect wait never reported");
    return G_SOURCE_REMOVE;
}

typedef struct {
    guint16   port;
    gchar    *target;
    gchar    *status;     /* the response's status line */
    gboolean  done;
} RedirectHit;

/* A browser landing on the callback, on its own thread: the listener runs on the test's loop. */
static gpointer
redirect_hit_thread(gpointer user_data)
{
    RedirectHit *hit = user_data;
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketConnection) connection = NULL;
    g_autofree gchar *request = NULL;
    gchar buffer[256] = { 0 };
    gssize got;

    /*
     * No proxy lookup for a loopback address. The libproxy resolver's
     * first lookup in a process can stall for longer than the watchdog,
     * which read as the redirect wait never answering.
     */
    g_socket_client_set_enable_proxy(client, FALSE);
    connection = g_socket_client_connect_to_host(client, "127.0.0.1", hit->port, NULL, NULL);
    if (connection != NULL) {
        request = g_strdup_printf("GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", hit->target);
        g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(connection)),
                                  request, strlen(request), NULL, NULL, NULL);
        got = g_input_stream_read(g_io_stream_get_input_stream(G_IO_STREAM(connection)),
                                  buffer, sizeof buffer - 1, NULL, NULL);
        if (got > 0)
            hit->status = g_strndup(buffer, strcspn(buffer, "\r\n"));
    }
    g_atomic_int_set(&hit->done, TRUE);
    return NULL;
}

static gchar *
hit_redirect(GMainContext *context, guint16 port, const gchar *target)
{
    RedirectHit hit = { 0 };
    GThread *thread;

    hit.port = port;
    hit.target = (gchar *)target;
    thread = g_thread_new("redirect-hit", redirect_hit_thread, &hit);
    while (!g_atomic_int_get(&hit.done))
        g_main_context_iteration(context, FALSE);
    g_thread_join(thread);
    return hit.status;
}

/*
 * Every sign-in listens on one loopback port, and a wait used to hold it
 * for its whole ten minutes with no way to stop it: a person who
 * abandoned one sign-in and asked again was told the port was in use --
 * by the daemon itself.  Cancelling a wait frees the port before
 * g_cancellable_cancel() returns, so the next wait binds it on the very
 * next line, and the cancelled one reports G_IO_ERROR_CANCELLED.  A
 * reply carrying another sign-in's state is refused and the wait goes
 * on.  Behind CLAWT_TEST_INTEGRATION: it binds 127.0.0.1.
 */
static void
test_a_cancelled_redirect_frees_the_port(void)
{
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GSocketListener) probe = NULL;
    g_autoptr(GCancellable) first_cancel = NULL;
    g_autoptr(GCancellable) second_cancel = NULL;
    RedirectDone first = { 0 };
    RedirectDone second = { 0 };
    RedirectDone clash = { 0 };
    guint16 port;
    GSource *watchdog;
    gint i;

    if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
        g_test_skip("set CLAWT_TEST_INTEGRATION=1 to bind a loopback port");
        return;
    }

    /* a free port, found by binding 0 and letting it go */
    probe = g_socket_listener_new();
    port = g_socket_listener_add_any_inet_port(probe, NULL, NULL);
    g_assert_cmpuint(port, !=, 0);
    g_socket_listener_close(probe);

    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    watchdog = g_timeout_source_new_seconds(20);
    g_source_set_callback(watchdog, redirect_watchdog, NULL, NULL);
    g_source_attach(watchdog, context);

    first_cancel = g_cancellable_new();
    clawt_oauth_await_redirect_async(port, "first", 600, first_cancel, on_redirect_done,
                                     &first);

    /* while it waits, the port is taken */
    clawt_oauth_await_redirect_async(port, "clash", 600, NULL, on_redirect_done, &clash);
    while (!clash.done)
        g_main_context_iteration(context, TRUE);
    g_assert_error(clash.error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
    g_clear_error(&clash.error);

    /* cancelled, and bound again at once */
    g_cancellable_cancel(first_cancel);
    second_cancel = g_cancellable_new();
    clawt_oauth_await_redirect_async(port, "second", 600, second_cancel, on_redirect_done,
                                     &second);
    while (!first.done)
        g_main_context_iteration(context, TRUE);
    g_assert_error(first.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&first.error);
    for (i = 0; i < 10; i++)
        g_main_context_iteration(context, FALSE);
    g_assert_false(second.done);

    /*
     * The old tab reloading the old callback -- someone else's state --
     * is refused, and the wait goes on: it used to end it, with
     * "Connected" on the page.
     */
    {
        g_autofree gchar *status = hit_redirect(context, port,
                                                "/callback?code=old&state=first");

        g_assert_nonnull(status);
        g_assert_nonnull(strstr(status, " 409 "));
        for (i = 0; i < 10; i++)
            g_main_context_iteration(context, FALSE);
        g_assert_false(second.done);
    }
    /* and the right one still lands */
    {
        g_autofree gchar *status = hit_redirect(context, port,
                                                "/callback?code=good&state=second");

        g_assert_nonnull(strstr(status, " 200 "));
        while (!second.done)
            g_main_context_iteration(context, TRUE);
        g_assert_no_error(second.error);
        g_assert_cmpstr(second.code, ==, "good");
        g_clear_pointer(&second.code, g_free);
    }

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
}

/*
 * @context is woken when the peer is done. Without that, a test that
 * waits for "the peer finished" in a blocking iteration can sleep
 * through it: the peer's last act wakes nothing, and the watchdog is
 * the next event.
 */
typedef struct {
    guint16       port;
    guint8       *bytes;
    gsize         length;
    gint          closed;
    gint          done;
    GMainContext *context;
} RedirectPeer;

static void
redirect_peer_done(RedirectPeer *peer)
{
    g_atomic_int_set(&peer->done, 1);

    if (peer->context != NULL)
        g_main_context_wakeup(peer->context);
}

/* The listener runs on the test loop, so the bytes go out on another thread. */
static gpointer
redirect_peer_thread(gpointer user_data)
{
    RedirectPeer *peer = user_data;
    struct sockaddr_in addr;
    struct timeval tv;
    gsize sent = 0;
    gssize n;
    guint8 sink[64];
    int fd;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        redirect_peer_done(peer);
        return NULL;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(peer->port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        redirect_peer_done(peer);
        return NULL;
    }

    while (sent < peer->length) {
        n = send(fd, peer->bytes + sent, peer->length - sent, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        sent += (gsize)n;
    }

    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    n = recv(fd, sink, sizeof(sink), 0);

    /*
     * Closed either way: a FIN, or a reset because the server closed
     * with bytes of ours still unread (the overlong line). A timeout
     * (EAGAIN) is the one answer that means it is still open.
     */
    g_atomic_int_set(&peer->closed,
                     n == 0 || (n < 0 && errno == ECONNRESET));
    close(fd);
    redirect_peer_done(peer);
    return NULL;
}

/*
 * A line with no newline, longer than the cap, is closed. The wait stays
 * up, and a real redirect on the next connection still completes.
 */
static void
test_an_overlong_line_is_closed(void)
{
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GSocketListener) probe = NULL;
    g_autoptr(GCancellable) cancel = NULL;
    RedirectDone done = { 0 };
    RedirectPeer peer = { 0 };
    GThread *thread;
    GSource *watchdog;
    guint16 port;
    g_autofree guint8 *bytes = NULL;
    g_autofree gchar *status = NULL;

    /*
     * Not behind CLAWT_TEST_INTEGRATION: the listener is 127.0.0.1 on a
     * kernel-chosen port, the same as test-matrix-sso binds in make test.
     */
    probe = g_socket_listener_new();
    port = g_socket_listener_add_any_inet_port(probe, NULL, NULL);
    g_assert_cmpuint(port, !=, 0);
    g_socket_listener_close(probe);

    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    watchdog = g_timeout_source_new_seconds(20);
    g_source_set_callback(watchdog, redirect_watchdog, NULL, NULL);
    g_source_attach(watchdog, context);

    cancel = g_cancellable_new();
    clawt_oauth_await_redirect_async(port, "kept", 60, cancel, on_redirect_done,
                                     &done);

    bytes = g_malloc(9000);
    memset(bytes, 'A', 9000);
    peer.port = port;
    peer.context = context;
    peer.bytes = bytes;
    peer.length = 9000;
    thread = g_thread_new("overlong", redirect_peer_thread, &peer);
    while (!g_atomic_int_get(&peer.done))
        g_main_context_iteration(context, TRUE);
    g_thread_join(thread);
    g_assert_true(g_atomic_int_get(&peer.closed));
    g_assert_false(done.done);

    status = hit_redirect(context, port, "/callback?code=still&state=kept");
    g_assert_nonnull(status);
    g_assert_nonnull(strstr(status, " 200 "));
    while (!done.done)
        g_main_context_iteration(context, TRUE);
    g_assert_no_error(done.error);
    g_assert_cmpstr(done.code, ==, "still");
    g_free(done.code);

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
}

/*
 * A connection that has not finished its line when the wait ends is
 * closed with the wait. Leaving it open kept a RedirectWait ref and an fd.
 */
static void
test_a_connection_open_at_settle_is_closed(void)
{
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GSocketListener) probe = NULL;
    g_autoptr(GCancellable) cancel = NULL;
    RedirectDone done = { 0 };
    RedirectPeer peer = { 0 };
    GThread *thread;
    GSource *watchdog;
    guint16 port;
    guint8 partial[] = "GET /callback?code=x&state=kept";

    probe = g_socket_listener_new();
    port = g_socket_listener_add_any_inet_port(probe, NULL, NULL);
    g_assert_cmpuint(port, !=, 0);
    g_socket_listener_close(probe);

    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    watchdog = g_timeout_source_new_seconds(20);
    g_source_set_callback(watchdog, redirect_watchdog, NULL, NULL);
    g_source_attach(watchdog, context);

    cancel = g_cancellable_new();
    clawt_oauth_await_redirect_async(port, "kept", 60, cancel, on_redirect_done,
                                     &done);

    peer.port = port;
    peer.context = context;
    peer.bytes = partial;
    peer.length = sizeof(partial) - 1;
    thread = g_thread_new("partial", redirect_peer_thread, &peer);
    /* The accept has to land before the cancel, or there is no fd to close. */
    while (g_main_context_iteration(context, FALSE))
        ;
    g_usleep(50 * 1000);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_cancellable_cancel(cancel);
    while (!done.done || !g_atomic_int_get(&peer.done))
        g_main_context_iteration(context, TRUE);
    g_thread_join(thread);
    g_assert_error(done.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_true(g_atomic_int_get(&peer.closed));
    g_clear_error(&done.error);

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
}

/* A browser that connects, starts a line, and goes quiet. */
typedef struct {
    guint16       port;
    gint64        closed_after; /* microseconds until the server closed, or -1 */
    gint          done;
    GMainContext *context;      /* woken when done, as RedirectPeer */
} SilentPeer;

static void
silent_peer_done(SilentPeer *peer)
{
    g_atomic_int_set(&peer->done, 1);
    g_main_context_wakeup(peer->context);
}

static gpointer
silent_peer_thread(gpointer user_data)
{
    SilentPeer *peer = user_data;
    struct sockaddr_in addr;
    struct timeval tv;
    gint64 started;
    guint8 sink[64];
    gssize n;
    int fd;

    peer->closed_after = -1;
    fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0) {
        silent_peer_done(peer);
        return NULL;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(peer->port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        silent_peer_done(peer);
        return NULL;
    }

    started = g_get_monotonic_time();
    send(fd, "GET /callback?co", 16, MSG_NOSIGNAL);

    /* Longer than the connection timeout, shorter than the whole wait. */
    tv.tv_sec = 25;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    n = recv(fd, sink, sizeof(sink), 0);

    if (n == 0)
        peer->closed_after = g_get_monotonic_time() - started;

    close(fd);
    silent_peer_done(peer);
    return NULL;
}

/*
 * A connection that never finishes its request line is closed after
 * about ten seconds, while the wait itself (60 s here) stays up. Without
 * the per-connection timer the connection lives as long as the wait.
 */
static void
test_a_silent_connection_times_out(void)
{
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GSocketListener) probe = NULL;
    g_autoptr(GCancellable) cancel = NULL;
    RedirectDone done = { 0 };
    SilentPeer peer = { 0 };
    GThread *thread;
    GSource *watchdog;
    guint16 port;

    probe = g_socket_listener_new();
    port = g_socket_listener_add_any_inet_port(probe, NULL, NULL);
    g_assert_cmpuint(port, !=, 0);
    g_socket_listener_close(probe);

    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    watchdog = g_timeout_source_new_seconds(40);
    g_source_set_callback(watchdog, redirect_watchdog, NULL, NULL);
    g_source_attach(watchdog, context);

    cancel = g_cancellable_new();
    clawt_oauth_await_redirect_async(port, "kept", 60, cancel, on_redirect_done,
                                     &done);

    peer.port = port;
    peer.context = context;
    thread = g_thread_new("silent", silent_peer_thread, &peer);
    while (!g_atomic_int_get(&peer.done))
        g_main_context_iteration(context, TRUE);
    g_thread_join(thread);

    g_assert_cmpint(peer.closed_after, >=, 9 * G_USEC_PER_SEC);
    g_assert_cmpint(peer.closed_after, <, 15 * G_USEC_PER_SEC);
    g_assert_false(done.done);

    g_cancellable_cancel(cancel);
    while (!done.done)
        g_main_context_iteration(context, TRUE);
    g_assert_error(done.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&done.error);

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
}

typedef struct {
    gboolean         done;
    ClawtOauthToken *token;
    GError          *error;
} ExchangeWait;

static void
on_exchanged(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ExchangeWait *wait = user_data;

    (void)source;
    wait->token = clawt_oauth_exchange_finish(result, &wait->error);
    wait->done = TRUE;
}

/*
 * A token endpoint that answers with 300 KiB and then stalls. A cap
 * applied after reading waits for the rest of the body; the bounded
 * reader refuses within the first 256 KiB.
 */
/*
 * On the default context: the oauth session is process-wide and binds
 * to the context it is first used on, so a context per call would leave
 * the second call talking to a dead one.
 */
static void
exchange_against_stall(gboolean chunked)
{
    ClawtTestStall *stall;
    g_autofree gchar *url = NULL;
    g_autofree gchar *base = NULL;
    ExchangeWait wait = { 0 };
    GSource *watchdog;
    gint64 started;

    watchdog = g_timeout_source_new_seconds(10);
    g_source_set_callback(watchdog, redirect_watchdog, NULL, NULL);
    g_source_attach(watchdog, NULL);

    stall = clawt_test_stall_start("/token", chunked, 300 * 1024);
    base = clawt_test_stall_base(stall);
    url = g_strdup_printf("%s/token", base);
    started = g_get_monotonic_time();
    clawt_oauth_exchange_async(url, "cid", NULL, "a-code",
                               "http://127.0.0.1/callback", "verifier", NULL,
                               FALSE, NULL, on_exchanged, &wait);

    while (!wait.done)
        g_main_context_iteration(NULL, TRUE);

    clawt_test_stall_stop(stall);
    g_assert_cmpint(g_get_monotonic_time() - started, <, 5 * G_USEC_PER_SEC);
    g_assert_null(wait.token);
    g_assert_error(wait.error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_clear_error(&wait.error);

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
}

static void
test_an_oversize_token_response_is_refused(void)
{
    exchange_against_stall(FALSE);
    exchange_against_stall(TRUE);
}

/* A plain client socket to 127.0.0.1:@port that has sent @bytes and waits. */
static gint
open_partial(guint16 port, const gchar *bytes)
{
    struct sockaddr_in addr;
    gint fd;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    g_assert_cmpint(fd, >=, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    g_assert_cmpint(connect(fd, (struct sockaddr *)&addr, sizeof(addr)), ==, 0);
    g_assert_cmpint(send(fd, bytes, strlen(bytes), MSG_NOSIGNAL), ==,
                    (gssize)strlen(bytes));

    return fd;
}

/* Runs @context for about @ms milliseconds, whatever happens. */
static void
run_for(GMainContext *context, guint ms)
{
    gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

    while (g_get_monotonic_time() < until) {
        while (g_main_context_iteration(context, FALSE))
            ;
        g_usleep(5000);
    }
}

/*
 * Sixteen half-sent requests hold every slot. The seventeenth is closed
 * at once, unread, instead of being kept for its ten seconds. Once the
 * sixteen go away, a real redirect still completes the wait.
 */
static void
test_connections_past_the_cap_are_closed(void)
{
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GSocketListener) probe = NULL;
    g_autoptr(GCancellable) cancel = NULL;
    RedirectDone done = { 0 };
    RedirectPeer peer = { 0 };
    GThread *thread;
    GSource *watchdog;
    guint16 port;
    gint held[16];
    guint i;
    guint8 partial[] = "GET /callback?code=late";
    g_autofree gchar *status = NULL;

    probe = g_socket_listener_new();
    port = g_socket_listener_add_any_inet_port(probe, NULL, NULL);
    g_assert_cmpuint(port, !=, 0);
    g_socket_listener_close(probe);

    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    watchdog = g_timeout_source_new_seconds(20);
    g_source_set_callback(watchdog, redirect_watchdog, NULL, NULL);
    g_source_attach(watchdog, context);

    cancel = g_cancellable_new();
    clawt_oauth_await_redirect_async(port, "kept", 60, cancel, on_redirect_done,
                                     &done);

    /*
     * One at a time, with the context run between them: the listen
     * backlog is short, and a connect() past it would block this thread
     * while nothing accepts.
     */
    for (i = 0; i < G_N_ELEMENTS(held); i++) {
        held[i] = open_partial(port, "GET /callback?co");
        run_for(context, 20);
    }

    /* Every one of the sixteen accepted and reading before the next. */
    run_for(context, 300);

    peer.port = port;
    peer.context = context;
    peer.bytes = partial;
    peer.length = sizeof(partial) - 1;
    thread = g_thread_new("over-cap", redirect_peer_thread, &peer);
    while (!g_atomic_int_get(&peer.done))
        g_main_context_iteration(context, TRUE);
    g_thread_join(thread);
    g_assert_true(g_atomic_int_get(&peer.closed));
    g_assert_false(done.done);

    for (i = 0; i < G_N_ELEMENTS(held); i++)
        close(held[i]);

    /* The listener sees each close and frees the slot. */
    run_for(context, 300);

    status = hit_redirect(context, port, "/callback?code=good&state=kept");
    g_assert_nonnull(status);
    g_assert_nonnull(strstr(status, " 200 "));
    while (!done.done)
        g_main_context_iteration(context, TRUE);
    g_assert_no_error(done.error);
    g_assert_cmpstr(done.code, ==, "good");
    g_free(done.code);

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
}

/*
 * The request line held the authorization code. It is wiped when the
 * connection's last reference goes, not only freed.
 */
static void
test_the_redirect_line_is_wiped(void)
{
    g_autoptr(GMainContext) context = NULL;
    g_autoptr(GSocketListener) probe = NULL;
    g_autoptr(GCancellable) cancel = NULL;
    RedirectDone done = { 0 };
    GSource *watchdog;
    guint16 port;
    guint before;
    g_autofree gchar *status = NULL;

    probe = g_socket_listener_new();
    port = g_socket_listener_add_any_inet_port(probe, NULL, NULL);
    g_assert_cmpuint(port, !=, 0);
    g_socket_listener_close(probe);

    context = g_main_context_new();
    g_main_context_push_thread_default(context);
    watchdog = g_timeout_source_new_seconds(20);
    g_source_set_callback(watchdog, redirect_watchdog, NULL, NULL);
    g_source_attach(watchdog, context);

    before = clawt_http_wipe_count(CLAWT_HTTP_WIPE_REDIRECT_LINE);
    cancel = g_cancellable_new();
    clawt_oauth_await_redirect_async(port, "kept", 60, cancel, on_redirect_done,
                                     &done);
    status = hit_redirect(context, port, "/callback?code=secret&state=kept");
    g_assert_nonnull(status);
    while (!done.done)
        g_main_context_iteration(context, TRUE);
    g_assert_cmpstr(done.code, ==, "secret");
    g_free(done.code);
    run_for(context, 200);
    g_assert_cmpuint(clawt_http_wipe_count(CLAWT_HTTP_WIPE_REDIRECT_LINE), >,
                     before);

    g_source_destroy(watchdog);
    g_source_unref(watchdog);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
}

typedef struct {
    gboolean  done;
    GBytes   *body;
    GError   *error;
} BoundedWait;

static void
on_bounded_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    BoundedWait *wait = user_data;

    (void)source;
    wait->body = clawt_http_send_and_read_bounded_finish(result, &wait->error);
    wait->done = TRUE;
}

static void
serve_big(SoupServer *server, SoupServerMessage *message, const char *path,
          GHashTable *query, gpointer user_data)
{
    gchar *body;

    (void)server;
    (void)path;
    (void)query;
    (void)user_data;
    body = g_malloc(200 * 1024);
    memset(body, 't', 200 * 1024);
    soup_server_message_set_status(message, 200, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_TAKE, body, 200 * 1024);
}

/*
 * A 200 KiB answer outgrows the reader's first block several times.
 * Each outgrown block held part of the answer, and each is wiped before
 * it is freed; so is the last block, when the caller lets go of it.
 */
static void
test_the_bounded_reader_wipes_what_it_outgrows(void)
{
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(SoupSession) session = NULL;
    g_autoptr(SoupMessage) message = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *url = NULL;
    BoundedWait wait = { 0 };
    GSList *uris;
    guint grown;
    guint answered;

    soup_server_add_handler(server, NULL, serve_big, NULL, NULL);
    g_assert_true(soup_server_listen_local(server, 0,
                                           SOUP_SERVER_LISTEN_IPV4_ONLY,
                                           &error));
    g_assert_no_error(error);
    uris = soup_server_get_uris(server);
    url = g_strdup_printf("http://127.0.0.1:%d/big",
                          g_uri_get_port(uris->data));
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

    session = soup_session_new();
    message = soup_message_new("GET", url);
    grown = clawt_http_wipe_count(CLAWT_HTTP_WIPE_GROWTH);
    answered = clawt_http_wipe_count(CLAWT_HTTP_WIPE_RESPONSE);
    clawt_http_send_and_read_bounded_async(session, message, 256 * 1024,
                                           G_PRIORITY_DEFAULT, NULL,
                                           on_bounded_done, &wait);
    while (!wait.done)
        g_main_context_iteration(NULL, TRUE);

    g_assert_no_error(wait.error);
    g_assert_nonnull(wait.body);
    g_assert_cmpuint(g_bytes_get_size(wait.body), ==, 200 * 1024);
    g_assert_cmpuint(clawt_http_wipe_count(CLAWT_HTTP_WIPE_GROWTH) - grown,
                     >=, 3);
    g_bytes_unref(wait.body);
    g_assert_cmpuint(clawt_http_wipe_count(CLAWT_HTTP_WIPE_RESPONSE) -
                     answered, >=, 1);
    soup_server_disconnect(server);
}

typedef struct {
    guint            polls;
    gboolean         always_502;
    gboolean         done;
    ClawtOauthToken *token;
    GError          *error;
} FlakyProvider;

/* A proxy's error page, a dropped connection, then the grant. */
static void
serve_flaky(SoupServer *server, SoupServerMessage *message, const char *path,
            GHashTable *query, gpointer user_data)
{
    static const gchar page[] = "<html>Bad gateway</html>";
    static const gchar grant[] = "{\"access_token\":\"at-last\","
                                 "\"token_type\":\"bearer\"}";
    FlakyProvider *flaky = user_data;

    (void)server;
    (void)path;
    (void)query;
    flaky->polls++;

    if (flaky->always_502 || flaky->polls == 1) {
        soup_server_message_set_status(message, 502, NULL);
        soup_server_message_set_response(message, "text/html",
                                         SOUP_MEMORY_STATIC, page,
                                         sizeof(page) - 1);
    } else if (flaky->polls == 2) {
        g_autoptr(GIOStream) stream =
            soup_server_message_steal_connection(message);

        g_io_stream_close(stream, NULL, NULL);
    } else {
        soup_server_message_set_status(message, 200, NULL);
        soup_server_message_set_response(message, "application/json",
                                         SOUP_MEMORY_STATIC, grant,
                                         sizeof(grant) - 1);
    }
}

static void
on_flaky_polled(GObject *source, GAsyncResult *result, gpointer user_data)
{
    FlakyProvider *flaky = user_data;

    (void)source;
    flaky->token = clawt_oauth_device_poll_finish(result, &flaky->error);
    flaky->done = TRUE;
}

static gboolean
flaky_watchdog(gpointer data)
{
    (void)data;
    g_error("the device flow did not finish within 20 seconds");
    return G_SOURCE_REMOVE;
}

static void
poll_flaky(FlakyProvider *flaky, gint64 seconds_left)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-poll-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "p.sock", NULL);
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(SoupSession) session = NULL;
    g_autoptr(GError) error = NULL;
    ClawtDeviceCode code = { 0 };
    guint watchdog;

    soup_server_add_handler(server, NULL, serve_flaky, flaky, NULL);
    g_assert_true(soup_server_listen(server, address, 0, &error));
    g_assert_no_error(error);
    session = soup_session_new_with_options("remote-connectable", address,
                                            NULL);
    clawt_oauth_set_session(session);

    code.device_code = (gchar *)"dc";
    code.interval = 0;
    code.expires_at = g_get_real_time() / G_USEC_PER_SEC + seconds_left;
    watchdog = g_timeout_add_seconds(20, flaky_watchdog, NULL);
    clawt_oauth_device_poll_async("http://provider.test/token", "cid", NULL,
                                  &code, NULL, on_flaky_polled, flaky);
    while (!flaky->done)
        g_main_context_iteration(NULL, TRUE);

    g_source_remove(watchdog);
    clawt_oauth_set_session(NULL);
    soup_server_disconnect(server);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_unlink(path);
    g_rmdir(dir);
}

/*
 * A device code lives for minutes, and a bad answer in the middle of them
 * is not the end of it: the poll goes on until the code runs out, which
 * then says what the last poll met.
 */
static void
test_a_poll_outlives_a_bad_answer(void)
{
    FlakyProvider flaky = { 0 };
    FlakyProvider down = { 0 };

    poll_flaky(&flaky, 600);
    g_assert_no_error(flaky.error);
    g_assert_cmpstr(flaky.token->access_token, ==, "at-last");
    g_assert_cmpuint(flaky.polls, >=, 3);
    clawt_oauth_token_free(flaky.token);

    down.always_502 = TRUE;
    poll_flaky(&down, 0);
    g_assert_null(down.token);
    g_assert_error(down.error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);
    g_assert_nonnull(strstr(down.error->message, "502"));
    g_clear_error(&down.error);
}

/* A refusal is not "it was dead already", and only the body says which. */
static void
test_a_refused_revocation_is_not_success(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_oauth_parse_revocation(200, NULL, 0, NULL));
    g_assert_true(clawt_oauth_parse_revocation(
        400, "{\"error\":\"invalid_token\"}", -1, NULL));

    g_assert_false(clawt_oauth_parse_revocation(
        400, "{\"error\":\"invalid_client\"}", -1, &error));
    g_assert_nonnull(strstr(error->message, "invalid_client"));
    g_assert_false(clawt_oauth_parse_revocation(400, "nonsense", -1, NULL));
    g_assert_false(clawt_oauth_parse_revocation(503, NULL, 0, NULL));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/oauth/token-parse", test_a_token_is_read);
    g_test_add_func("/oauth/token-expiry-absolute",
                    test_expiry_is_absolute_not_a_duration);
    g_test_add_func("/oauth/token-no-expiry",
                    test_a_token_without_an_expiry_never_expires);
    g_test_add_func("/oauth/token-numeric-string",
                    test_a_numeric_field_may_arrive_as_a_string);
    g_test_add_func("/oauth/token-missing",
                    test_a_response_with_no_token_is_an_error);
    g_test_add_func("/oauth/empty-is-absent",
                    test_an_empty_string_is_not_a_value);
    g_test_add_func("/oauth/empty-access-token",
                    test_an_empty_access_token_is_refused);
    g_test_add_func("/oauth/token-round-trip",
                    test_a_token_survives_a_round_trip_through_a_file);

    g_test_add_func("/oauth/device-code", test_a_device_code_is_read);
    g_test_add_func("/oauth/device-code-url-spelling",
                    test_either_spelling_of_the_verification_page_is_accepted);
    g_test_add_func("/oauth/device-code-interval",
                    test_a_missing_interval_gets_a_sane_one);
    g_test_add_func("/oauth/device-code-refused",
                    test_a_refusal_to_start_a_flow_is_reported);

    g_test_add_func("/oauth/poll-pending-is-not-failure",
                    test_pending_is_not_a_failure);
    g_test_add_func("/oauth/poll-outcomes",
                    test_each_poll_outcome_is_told_apart);

    g_test_add_func("/oauth/pkce-vector",
                    test_the_challenge_matches_the_published_vector);
    g_test_add_func("/oauth/pkce-verifier",
                    test_a_verifier_is_unreserved_and_long_enough);
    g_test_add_func("/oauth/authorize-url",
                    test_an_authorize_url_keeps_a_query_the_endpoint_already_had);

    g_test_add_func("/oauth/redirect", test_a_redirect_is_read);
    g_test_add_func("/oauth/redirect-refused",
                    test_a_refusal_comes_back_through_the_redirect);
    g_test_add_func("/oauth/redirect-not-ours",
                    test_a_request_that_is_not_the_redirect_is_not_one);
    g_test_add_func("/oauth/redirect-escaping",
                    test_escaping_in_a_redirect_is_undone);

    g_test_add_func("/oauth/device-flow-completes",
                    test_a_device_flow_runs_to_a_grant);
    g_test_add_func("/oauth/refresh", test_a_token_is_renewed);
    g_test_add_func("/oauth/cancelled-redirect-frees-the-port",
                    test_a_cancelled_redirect_frees_the_port);
    g_test_add_func("/oauth/overlong-line-is-closed",
                    test_an_overlong_line_is_closed);
    g_test_add_func("/oauth/open-connection-closes-at-settle",
                    test_a_connection_open_at_settle_is_closed);
    g_test_add_func("/oauth/silent-connection-times-out",
                    test_a_silent_connection_times_out);
    g_test_add_func("/oauth/oversize-token-response",
                    test_an_oversize_token_response_is_refused);
    g_test_add_func("/oauth/poll-outlives-a-bad-answer",
                    test_a_poll_outlives_a_bad_answer);
    g_test_add_func("/oauth/refused-revocation-is-not-success",
                    test_a_refused_revocation_is_not_success);
    g_test_add_func("/oauth/connections-past-the-cap-are-closed",
                    test_connections_past_the_cap_are_closed);
    g_test_add_func("/oauth/redirect-line-is-wiped",
                    test_the_redirect_line_is_wiped);
    g_test_add_func("/oauth/bounded-reader-wipes-growth",
                    test_the_bounded_reader_wipes_what_it_outgrows);

    return g_test_run();
}
