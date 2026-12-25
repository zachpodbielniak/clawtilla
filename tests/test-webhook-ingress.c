/*
 * test-webhook-ingress.c - The one door a forge may knock on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What this listener serves is the one question about it worth being
 * sure of, because it is the only part of clawtilla a stranger can
 * reach.  The routing is a pure function precisely so that question is
 * answerable without opening a port. The streaming-size regression also
 * runs by default against an isolated loopback listener: a pure routing
 * test cannot prove that an unfinished oversized upload is stopped.
 *
 * The daemon delivery and binding integration tests sit behind
 * CLAWT_TEST_INTEGRATION,
 * beside the OAuth loopback tests that made the same trade.
 */

#include <clawtilla.h>

#include <libsoup/soup.h>

#include <string.h>

#include "core/clawt-daemon-private.h"
#include "clawt-test-util.h"

static gboolean
integration_enabled(void)
{
    return g_getenv("CLAWT_TEST_INTEGRATION") != NULL;
}

/* ── What is served ──────────────────────────────────────────────── */

/*
 * Two paths, and nothing else.
 *
 * The whole security argument for putting this behind a tunnel is that
 * the port exposes the ability to deliver an event and nothing else
 * about the machine -- not the IPC surface, not a file, not a listing.
 * So the negative half is asserted on explicitly rather than left as an
 * absence somebody would have to notice.
 */
static void
test_only_health_and_hooks_are_served(void)
{
    static const gchar *nothing[] = {
        "/", "/a", "/agents", "/config", "/etc/passwd", "/hooks",
        "/hooks/", "/static/x", "/health/x", "/HEALTH",
        "/../health", "/hooks/../../etc/passwd",
        "/hooks/abc/extra", "/hooks/abc/", NULL
    };
    guint i;

    for (i = 0; nothing[i] != NULL; i++) {
        const gchar *endpoint = (const gchar *)0x1;

        g_assert_cmpint(clawt_webhook_route("POST", nothing[i], &endpoint),
                        ==, CLAWT_WEBHOOK_ROUTE_NONE);

        /* And nothing is handed on from a path that was not one. */
        g_assert_null(endpoint);

        g_assert_cmpint(clawt_webhook_route("GET", nothing[i], NULL), ==,
                        CLAWT_WEBHOOK_ROUTE_NONE);
    }

    g_assert_cmpint(clawt_webhook_route("GET", NULL, NULL), ==,
                    CLAWT_WEBHOOK_ROUTE_NONE);
}

static void
test_health_is_a_get(void)
{
    g_assert_cmpint(clawt_webhook_route("GET", "/health", NULL), ==,
                    CLAWT_WEBHOOK_ROUTE_HEALTH);

    g_assert_cmpint(clawt_webhook_route("POST", "/health", NULL), ==,
                    CLAWT_WEBHOOK_ROUTE_WRONG_METHOD);
}

static void
test_a_delivery_is_a_post_to_an_endpoint(void)
{
    const gchar *endpoint = NULL;

    g_assert_cmpint(clawt_webhook_route("POST", "/hooks/abc123", &endpoint),
                    ==, CLAWT_WEBHOOK_ROUTE_DELIVERY);
    g_assert_cmpstr(endpoint, ==, "abc123");

    /* The right path with the wrong verb is not a delivery. */
    g_assert_cmpint(clawt_webhook_route("GET", "/hooks/abc123", NULL), ==,
                    CLAWT_WEBHOOK_ROUTE_WRONG_METHOD);
    g_assert_cmpint(clawt_webhook_route("PUT", "/hooks/abc123", NULL), ==,
                    CLAWT_WEBHOOK_ROUTE_WRONG_METHOD);
}

/*
 * A traversal is a 404, not a 405.
 *
 * A caller told "that path wants a different verb" has learned that the
 * path exists, which for a secret endpoint is most of what there is to
 * learn -- so the shape of the path is judged before the method.
 */
static void
test_a_traversal_is_not_found_rather_than_wrong_method(void)
{
    g_assert_cmpint(clawt_webhook_route("GET", "/hooks/abc/../../x", NULL),
                    ==, CLAWT_WEBHOOK_ROUTE_NONE);
    g_assert_cmpint(clawt_webhook_route("DELETE", "/hooks/abc/x", NULL), ==,
                    CLAWT_WEBHOOK_ROUTE_NONE);
}

/*
 * An endpoint that happens to look like a traversal but has no slash is
 * simply an endpoint that will not be found.
 *
 * It is looked up in the store, which knows nothing called that -- so it
 * is answered 404 by the same path a wrong guess is, rather than being
 * special-cased into a different answer that would tell a caller its
 * guess was interesting.
 */
static void
test_a_dotted_endpoint_is_still_just_an_endpoint(void)
{
    const gchar *endpoint = NULL;

    g_assert_cmpint(clawt_webhook_route("POST", "/hooks/..", &endpoint), ==,
                    CLAWT_WEBHOOK_ROUTE_DELIVERY);
    g_assert_cmpstr(endpoint, ==, "..");
}

/* ── Binding ─────────────────────────────────────────────────────── */

/*
 * It binds the loopback, and says so from what bound rather than from
 * what was asked for.
 *
 * A convenience address whose bind failed is exactly the interesting
 * case: reporting the request would say the fleet was reachable from a
 * laptop when it was not.
 */
static void
test_it_binds_the_loopback_and_says_what_bound(void)
{
    g_autoptr(ClawtWebhookIngress) ingress = NULL;
    g_autoptr(GError) error = NULL;
    GPtrArray *where;

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    /* Port 0: the kernel picks one, so a developer's own daemon is safe. */
    ingress = clawt_webhook_ingress_new(0, 1024);

    /*
     * FALSE for the tailnet, which is what a test must always pass. A
     * machine with a tailnet would otherwise have this listener
     * reachable from every other device the user enrolled, from a test.
     */
    g_assert_true(clawt_webhook_ingress_start(ingress, FALSE, &error));
    g_assert_no_error(error);

    where = clawt_webhook_ingress_get_addresses(ingress);

    g_assert_nonnull(where);
    g_assert_cmpuint(where->len, ==, 1);
    g_assert_cmpstr(g_ptr_array_index(where, 0), ==, "127.0.0.1");

    clawt_webhook_ingress_stop(ingress);

    /* And it stops saying it is listening once it is not. */
    g_assert_cmpuint(clawt_webhook_ingress_get_addresses(ingress)->len, ==, 0);
}

/*
 * Nothing is listening until somebody starts it.
 *
 * The receiver is off by default, and a constructed-but-unstarted
 * ingress claiming an address would make `trigger.list` print a URL
 * nothing answers on.
 */
static void
test_an_unstarted_ingress_is_listening_nowhere(void)
{
    g_autoptr(ClawtWebhookIngress) ingress = clawt_webhook_ingress_new(8788,
                                                                      1024);

    g_assert_cmpuint(clawt_webhook_ingress_get_port(ingress), ==, 8788);
    g_assert_cmpuint(clawt_webhook_ingress_get_addresses(ingress)->len, ==, 0);

    /* And stopping one that never started is not a crash. */
    clawt_webhook_ingress_stop(ingress);
}

/* ── End to end ──────────────────────────────────────────────────── */

/*
 * The order the checks happen in is the security, and it is the one
 * thing above that cannot be reached without a socket.
 *
 * `on_delivery()` is static inside daemon-trigger.c and takes the whole
 * daemon, so the only honest way to exercise it is to start one and
 * knock. That needs a listener, so it sits behind
 * CLAWT_TEST_INTEGRATION; the default suite runs only isolated ingress.
 * Recorded here rather than left undone: the alternative is a rule
 * defended only by the comments beside it.
 */
typedef struct {
    gchar        *dir;
    gchar        *config_path;
    GMainContext *context;
    ClawtDaemon  *daemon;
    SoupSession  *session;
    guint16       port;
} EndToEnd;

/*
 * A port the kernel is unlikely to have given to anybody else.
 *
 * Not 8788: a developer running this may well have a real daemon on the
 * default, and a test that fought it for the port would fail for a
 * reason that has nothing to do with the code.
 */
#define TEST_WEBHOOK_PORT (18788)

static void
end_to_end_setup(EndToEnd *fixture, const gchar *trigger_yaml)
{
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-hook-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);
    fixture->port = TEST_WEBHOOK_PORT;

    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "  webhook_enabled: true\n"
        "  webhook_port: %u\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "agents:\n  - id: builder\n  - id: reviewer\n"
        "%s",
        fixture->dir, fixture->dir, fixture->dir, (guint)fixture->port,
        fixture->dir, fixture->dir,
        trigger_yaml != NULL ? trigger_yaml : "");

    g_file_set_contents(fixture->config_path, yaml, -1, &error);
    g_assert_no_error(error);

    fixture->context = g_main_context_new();

    /*
     * Pushed for the life of the fixture, so the SoupSession's own
     * sources attach to the context the ingress dispatches on.
     *
     * Without this the client waits on the default context and the
     * server answers on another that nothing is running, so the request
     * never completes -- a hang rather than a failure, which is the
     * worse of the two and exactly what the watchdog in post() is for.
     */
    g_main_context_push_thread_default(fixture->context);

    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);

    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);

    fixture->session = soup_session_new();
}

static void
end_to_end_teardown(EndToEnd *fixture)
{
    g_clear_object(&fixture->session);

    if (fixture->daemon != NULL) {
        clawt_daemon_stop(fixture->daemon);
        clawt_test_daemon_stopped();
        g_clear_object(&fixture->daemon);
    }

    /*
     * Iterated after stopping, as the daemon fixture does: a listener's
     * outstanding accept finishes on the next loop pass, and until it
     * does the whole socket stack is still referenced.
     */
    if (fixture->context != NULL) {
        while (g_main_context_iteration(fixture->context, FALSE))
            ;
    }

    if (fixture->context != NULL)
        g_main_context_pop_thread_default(fixture->context);

    g_clear_pointer(&fixture->context, g_main_context_unref);

    if (fixture->dir != NULL)
        clawt_test_remove_tree(fixture->dir);

    g_clear_pointer(&fixture->dir, g_free);
    g_clear_pointer(&fixture->config_path, g_free);
}

static void
drop_warning(const gchar *domain, GLogLevelFlags level, const gchar *message,
             gpointer data)
{
    guint *said = data;

    (void)domain;
    (void)level;

    if (strstr(message, "0 to 65535") != NULL)
        (*said)++;
}

/*
 * A port that is none is not cut down to one that is: 70001 was served
 * on 4465, where nothing had been told to call.  The receiver stays down
 * and the daemon says so; the IPC listener somebody switched on refuses
 * the start instead, as any address it cannot take does.
 */
static void
test_a_number_that_is_no_port_listens_nowhere(void)
{
    static const gchar *const listeners[] = {
        "  webhook_enabled: true\n  webhook_port: 70001\n",
        "  tcp_enabled: true\n  tcp_port: 70001\n",
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(listeners); i++) {
        g_autofree gchar *dir = g_dir_make_tmp("clawt-port-XXXXXX", NULL);
        g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
        g_autofree gchar *yaml = g_strdup_printf(
            "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
            "  socket: \"%s/daemon.sock\"\n  automation_dir: \"%s/pods\"\n"
            "%s"
            "skills:\n  dir: \"%s/skills\"\n"
            "secrets:\n  dir: \"%s/secrets\"\n"
            "defaults:\n  workspace_root: \"%s/agents\"\n",
            dir, dir, dir, listeners[i], dir, dir, dir);
        g_autoptr(GMainContext) context = g_main_context_new();
        g_autoptr(ClawtDaemon) daemon = NULL;
        g_autoptr(GError) error = NULL;
        GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
        guint said = 0;
        guint handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING,
                                          drop_warning, &said);
        gboolean started;

        g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
        g_main_context_push_thread_default(context);
        daemon = clawt_daemon_new(path, context);
        started = clawt_daemon_start(daemon, &error);

        g_assert_cmpuint(said, >=, 1);

        if (i == 0) {
            g_assert_no_error(error);
            g_assert_true(started);
            g_assert_null(daemon->ingress);
        } else {
            g_assert_false(started);
            g_assert_nonnull(strstr(error->message, "daemon.tcp_port"));
            g_assert_nonnull(strstr(error->message, "0 to 65535"));
        }

        clawt_daemon_stop(daemon);
        clawt_test_daemon_stopped();
        while (g_main_context_iteration(context, FALSE))
            ;
        g_main_context_pop_thread_default(context);
        g_log_remove_handler("Clawtilla", handler);
        g_log_set_always_fatal(fatal);
        clawt_test_remove_tree(dir);
    }
}

/*
 * One request, driven to completion by pumping the one context both
 * halves live on.
 *
 * The deadline is not a nicety. The client and the server are the same
 * loop here, so anything that fails to complete would spin this forever
 * -- and a test that hangs tells you nothing about which assertion was
 * the problem.
 */
typedef struct {
    gboolean  done;
    guint     status;
} Exchange;

static void
on_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Exchange *exchange = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) body = soup_session_send_and_read_finish(
        SOUP_SESSION(source), result, &error);

    (void)body;

    exchange->done = TRUE;

    if (error != NULL)
        g_test_message("delivery failed: %s", error->message);
}

static guint
run_exchange(EndToEnd *fixture, SoupMessage *message)
{
    Exchange exchange = { FALSE, 0 };
    gint64 deadline = g_get_monotonic_time() + (15 * G_USEC_PER_SEC);

    soup_session_send_and_read_async(fixture->session, message,
                                     G_PRIORITY_DEFAULT, NULL, on_sent,
                                     &exchange);

    while (!exchange.done) {
        if (g_get_monotonic_time() > deadline) {
            g_test_message("timed out waiting for a reply");
            return 0;
        }

        g_main_context_iteration(fixture->context, FALSE);
        g_usleep(1000);
    }

    return soup_message_get_status(message);
}

/*
 * One delivery, and the daemon's own loop pumped while it is in flight.
 *
 * The ingress dispatches on the daemon's context, not the caller's, so a
 * request made without iterating that context would sit unanswered until
 * libsoup gave up -- which is a hang, not a failure, and the worse of
 * the two.
 */
static guint
post(EndToEnd *fixture, const gchar *path, GHashTable *headers,
     const gchar *body)
{
    g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u%s",
                                            (guint)fixture->port, path);
    g_autoptr(SoupMessage) message = soup_message_new("POST", url);
    g_autoptr(GBytes) sent = NULL;

    if (headers != NULL) {
        GHashTableIter iter;
        gpointer name;
        gpointer value;

        g_hash_table_iter_init(&iter, headers);

        while (g_hash_table_iter_next(&iter, &name, &value))
            soup_message_headers_append(
                soup_message_get_request_headers(message), name, value);
    }

    if (body != NULL) {
        sent = g_bytes_new(body, strlen(body));
        soup_message_set_request_body_from_bytes(message, "application/json",
                                                 sent);
    }

    return run_exchange(fixture, message);
}

static GHashTable *
signed_headers(const gchar *secret, const gchar *body,
               const gchar *delivery_id)
{
    GHashTable *headers = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, g_free);
    gchar *digest = g_compute_hmac_for_data(
        G_CHECKSUM_SHA256, (const guchar *)secret, strlen(secret),
        (const guchar *)body, strlen(body));

    g_hash_table_insert(headers, g_strdup("X-Forgejo-Event"),
                        g_strdup("push"));
    g_hash_table_insert(headers, g_strdup("X-Forgejo-Signature"), digest);

    if (delivery_id != NULL)
        g_hash_table_insert(headers, g_strdup("X-Forgejo-Delivery"),
                            g_strdup(delivery_id));

    return headers;
}

static gchar *
add_trigger(EndToEnd *fixture, const gchar *json)
{
    g_autoptr(JsonNode) frame = clawt_ipc_request_new("trigger.add", "t1");
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *payload;

    g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
    clawt_ipc_frame_set_payload(frame,
                                json_node_copy(json_parser_get_root(parser)));

    reply = clawt_daemon_handle_request(fixture->daemon, frame);
    g_assert_false(clawt_ipc_frame_is_error(reply));

    payload = json_object_get_object_member(json_node_get_object(reply),
                                            "payload");

    /* The secret, which crosses IPC exactly here and nowhere else. */
    return g_strdup(json_object_get_string_member(payload, "secret"));
}

/*
 * The whole delivery path, in the order it actually happens.
 *
 * Six assertions, and every one of them is a different wrong answer that
 * would look like success from outside: a bad signature accepted, a
 * retry run twice, a disabled trigger admitting that it exists, an
 * unknown endpoint doing the same, an oversized body buffered, and a
 * path that is not served answering at all.
 */
static void
test_the_delivery_path_end_to_end(void)
{
    EndToEnd fixture = { 0 };
    g_autofree gchar *secret = NULL;
    g_autofree gchar *endpoint = NULL;
    static const gchar body[] =
        "{\"ref\": \"refs/heads/master\","
        " \"repository\": {\"full_name\": \"zach/clawtilla\"}}";

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    end_to_end_setup(&fixture, NULL);

    secret = add_trigger(&fixture,
                         "{\"id\": \"ci\", \"agent\": \"builder\","
                         " \"instructions\": \"go\","
                         " \"provider\": \"forgejo\"}");
    g_assert_nonnull(secret);

    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("trigger.list",
                                                          "t2");
        g_autoptr(JsonNode) reply =
            clawt_daemon_handle_request(fixture.daemon, frame);
        JsonObject *first = json_array_get_object_element(
            json_object_get_array_member(
                json_object_get_object_member(json_node_get_object(reply),
                                              "payload"),
                "triggers"), 0);

        endpoint = g_strdup(json_object_get_string_member(first, "endpoint"));
    }

    g_assert_nonnull(endpoint);

    /* Only /health and /hooks/... are served. */
    {
        g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u/health",
                                                (guint)fixture.port);
        g_autoptr(SoupMessage) message = soup_message_new("GET", url);

        g_assert_cmpuint(run_exchange(&fixture, message), ==,
                         SOUP_STATUS_OK);
    }

    g_assert_cmpuint(post(&fixture, "/agents", NULL, "{}"), ==,
                     SOUP_STATUS_NOT_FOUND);

    /* An endpoint nobody registered is a 404, so scanning learns nothing. */
    g_assert_cmpuint(post(&fixture, "/hooks/not-a-real-endpoint", NULL,
                          "{}"),
                     ==, SOUP_STATUS_NOT_FOUND);

    {
        g_autofree gchar *path = g_strdup_printf("/hooks/%s", endpoint);

        /*
         * A wrong signature is a 401 -- reachable because the trigger is
         * still pending, which is the one state a disabled trigger
         * accepts deliveries in.
         */
        {
            g_autoptr(GHashTable) headers = signed_headers("wrong-secret",
                                                            body, "d-1");

            g_assert_cmpuint(post(&fixture, path, headers, body), ==,
                             SOUP_STATUS_UNAUTHORIZED);
        }

        /* An oversized body is refused before any of that. */
        {
            g_autofree gchar *huge = g_strnfill(2 * 1024 * 1024, 'x');
            g_autoptr(GHashTable) headers = signed_headers(secret, huge,
                                                            "d-big");

            g_assert_cmpuint(
                post(&fixture, path, headers, huge), ==,
                SOUP_STATUS_REQUEST_ENTITY_TOO_LARGE);
        }

        /*
         * The first good delivery is captured, not run: a new trigger is
         * unverified, and that is the handshake.
         */
        {
            g_autoptr(GHashTable) headers = signed_headers(secret, body,
                                                            "d-2");

            g_assert_cmpuint(post(&fixture, path, headers, body), ==,
                             SOUP_STATUS_OK);
        }

        /*
         * And now that the handshake is done it is disabled-and-verified,
         * which answers as though the endpoint does not exist -- so a
         * trigger somebody switched off tells a caller nothing.
         */
        {
            g_autoptr(GHashTable) headers = signed_headers(secret, body,
                                                            "d-3");

            g_assert_cmpuint(post(&fixture, path, headers, body), ==,
                             SOUP_STATUS_NOT_FOUND);
        }
    }

    /* An enabled batch queues each unique recipient once. A missing agent
     * records its own failure without retrying either successful sibling. */
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("trigger.update", "fanout");
        g_autoptr(JsonParser) parser = json_parser_new();
        g_autoptr(JsonNode) reply = NULL;
        g_autofree gchar *path = g_strdup_printf("/hooks/%s", endpoint);
        g_autofree gchar *store_path = g_build_filename(fixture.dir, "state", "triggers.db", NULL);
        g_autoptr(ClawtTriggerStore) store = NULL;
        g_autoptr(GHashTable) headers = signed_headers(secret, body, "fanout-1");
        ClawtAgentManager *agents;

        g_assert_true(json_parser_load_from_data(parser,
            "{\"id\":\"ci\",\"enabled\":true,\"isolate\":true,"
            "\"agents\":[\"reviewer\",\"builder\"]}", -1, NULL));
        clawt_ipc_frame_set_payload(frame, json_node_copy(json_parser_get_root(parser)));
        reply = clawt_daemon_handle_request(fixture.daemon, frame);
        if (clawt_ipc_frame_is_error(reply)) {
            g_autofree gchar *failure = json_to_string(reply, FALSE);
            g_test_message("fan-out setup failed: %s", failure);
        }
        g_assert_false(clawt_ipc_frame_is_error(reply));
        {
            /* A name nobody has is refused there; an old file may hold one. */
            const gchar *const recipients[] = {
                "reviewer", "builder", "missing", "reviewer", NULL
            };

            g_assert_true(clawt_trigger_set_string_list(
                clawt_config_get_trigger(fixture.daemon->config, "ci"),
                "agents", recipients));
        }
        agents = clawt_daemon_get_agents(fixture.daemon);
        g_assert_cmpuint(post(&fixture, path, headers, body), ==, SOUP_STATUS_OK);
        store = clawt_trigger_store_new(store_path, NULL);
        g_assert_nonnull(store);
        g_assert_cmpuint(clawt_trigger_store_count_unfinished(store, "ci"), ==, 2);
        g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(clawt_agent_manager_get(agents, "builder"))), ==, 1);
        g_assert_cmpuint(clawt_mailbox_depth(clawt_agent_get_mailbox(clawt_agent_manager_get(agents, "reviewer"))), ==, 1);
        g_assert_cmpuint(post(&fixture, path, headers, body), ==, SOUP_STATUS_OK);
        g_assert_cmpuint(clawt_trigger_store_count_unfinished(store, "ci"), ==, 2);
        g_hash_table_replace(headers, g_strdup("x-forgejo-delivery"), g_strdup("fanout-2"));
        g_assert_cmpuint(post(&fixture, path, headers, body), ==, 429);
        g_assert_false(clawt_trigger_store_seen_delivery(store, "ci", "fanout-2"));
    }

    /* Every one of those left a receipt saying which it was. */
    {
        g_autoptr(JsonNode) frame =
            clawt_ipc_request_new("trigger.deliveries", "t3");
        g_autoptr(JsonNode) reply =
            clawt_daemon_handle_request(fixture.daemon, frame);
        JsonArray *rows = json_object_get_array_member(
            json_object_get_object_member(json_node_get_object(reply),
                                          "payload"),
            "deliveries");

        g_assert_cmpuint(json_array_get_length(rows), >=, 2);
    }

    end_to_end_teardown(&fixture);
}

/*
 * The capability URL, driven through the real listener.
 *
 * clawt_trigger_verify_url_secret() is unit-tested in test-venture.c,
 * but a rule that reaches nobody is the shape this codebase keeps
 * hitting: the secret has to survive libsoup's query parsing, the
 * ingress has to hand it on, and the delivery path has to prefer it
 * over the header check. None of that is visible from the function.
 *
 * The sender this is for is podomation's webhook module, whose post()
 * takes a URL and sets no headers at all -- so if this does not work,
 * the shipped VENTURE recipe authenticates nothing.
 */
static void
test_a_capability_url_opens_a_generic_trigger(void)
{
    EndToEnd fixture = { 0 };
    g_autofree gchar *generic_secret = NULL;
    g_autofree gchar *forge_secret = NULL;
    g_autofree gchar *generic_endpoint = NULL;
    g_autofree gchar *forge_endpoint = NULL;
    static const gchar body[] = "{\"type\": \"sale\", \"id\": 42}";

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    end_to_end_setup(&fixture, NULL);

    generic_secret = add_trigger(&fixture,
                                 "{\"id\": \"deal\", \"agent\": \"builder\","
                                 " \"instructions\": \"go\","
                                 " \"provider\": \"generic\"}");
    forge_secret = add_trigger(&fixture,
                               "{\"id\": \"ci\", \"agent\": \"builder\","
                               " \"instructions\": \"go\","
                               " \"provider\": \"forgejo\"}");

    g_assert_nonnull(generic_secret);
    g_assert_nonnull(forge_secret);

    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("trigger.list",
                                                          "t2");
        g_autoptr(JsonNode) reply =
            clawt_daemon_handle_request(fixture.daemon, frame);
        JsonArray *rows = json_object_get_array_member(
            json_object_get_object_member(json_node_get_object(reply),
                                          "payload"),
            "triggers");
        guint i;

        for (i = 0; i < json_array_get_length(rows); i++) {
            JsonObject *row = json_array_get_object_element(rows, i);
            const gchar *id = json_object_get_string_member(row, "id");

            if (g_strcmp0(id, "deal") == 0)
                generic_endpoint =
                    g_strdup(json_object_get_string_member(row, "endpoint"));
            else if (g_strcmp0(id, "ci") == 0)
                forge_endpoint =
                    g_strdup(json_object_get_string_member(row, "endpoint"));
        }
    }

    g_assert_nonnull(generic_endpoint);
    g_assert_nonnull(forge_endpoint);

    /* The wrong secret in the URL is a 401, not an accident. */
    {
        g_autofree gchar *path =
            g_strdup_printf("/hooks/%s?token=not-the-secret",
                            generic_endpoint);

        g_assert_cmpuint(post(&fixture, path, NULL, body), ==,
                         SOUP_STATUS_UNAUTHORIZED);
    }

    /* And no secret at all, which is what an open endpoint would be. */
    {
        g_autofree gchar *path = g_strdup_printf("/hooks/%s",
                                                 generic_endpoint);

        g_assert_cmpuint(post(&fixture, path, NULL, body), ==,
                         SOUP_STATUS_UNAUTHORIZED);
    }

    /* The right one, with no headers whatsoever, is accepted. */
    {
        g_autofree gchar *path = g_strdup_printf("/hooks/%s?token=%s",
                                                 generic_endpoint,
                                                 generic_secret);

        g_assert_cmpuint(post(&fixture, path, NULL, body), ==,
                         SOUP_STATUS_OK);
    }

    /*
     * And the same proof against a forge is refused.
     *
     * A forge can sign, and every one of them does. If a query string
     * opened this, the weakest scheme any caller could reach for would
     * be the scheme every trigger accepted.
     */
    {
        g_autofree gchar *path = g_strdup_printf("/hooks/%s?token=%s",
                                                 forge_endpoint,
                                                 forge_secret);

        g_assert_cmpuint(post(&fixture, path, NULL, body), ==,
                         SOUP_STATUS_UNAUTHORIZED);
    }

    end_to_end_teardown(&fixture);
}

/*
 * StreamingLimits:
 * @calls: deliveries accepted by the isolated listener
 * @expected: exact body expected after HTTP chunk framing is removed
 *
 * The callback checks the bytes, not just the status: disabling libsoup's
 * accumulation must not silently hand an empty body to signature checks.
 */
typedef struct {
	guint calls;
	const gchar *expected;
} StreamingLimits;

static gchar *
streaming_deliver(const gchar *endpoint, GHashTable *headers,
	const gchar *presented, const guchar *body, gsize length,
	gpointer user_data, guint *status)
{
	StreamingLimits *fixture = user_data;

	(void)headers;
	(void)presented;
	g_assert_cmpstr(endpoint, ==, "test");
	g_assert_cmpuint(length, ==, strlen(fixture->expected));
	g_assert_cmpmem(body, length, fixture->expected, strlen(fixture->expected));
	fixture->calls++;
	*status = SOUP_STATUS_OK;
	return g_strdup("accepted\n");
}

/*
 * streaming_exchange:
 * @ingress: loopback-only listener
 * @request: raw HTTP request, optionally deliberately unfinished
 *
 * Iterate the server while polling a nonblocking client. The deadline
 * makes waiting for an absent terminal chunk a test failure, not a hang.
 */
static gchar *
streaming_exchange(ClawtWebhookIngress *ingress, const gchar *request)
{
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) response = g_string_new(NULL);
	GSocket *socket;
	gint64 deadline;
	gboolean saw_eof = FALSE;

	g_socket_client_set_timeout(client, 3);
	g_socket_client_set_enable_proxy(client, FALSE);
	connection = g_socket_client_connect_to_host(client, "127.0.0.1",
		clawt_webhook_ingress_get_port(ingress), NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(connection);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(connection)),
		request, strlen(request), NULL, NULL, &error));
	g_assert_no_error(error);
	socket = g_socket_connection_get_socket(connection);
	g_socket_set_blocking(socket, FALSE);
	deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline) {
		gchar buffer[1024];
		gssize count;

		while (g_main_context_iteration(NULL, FALSE))
			;
		count = g_socket_receive(socket, buffer, sizeof(buffer), NULL, &error);
		if (count > 0) {
			g_string_append_len(response, buffer, count);

		} else if (count == 0) {
			saw_eof = TRUE;
			break;
		} else {
			g_assert_error(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
			g_clear_error(&error);
		}
		g_usleep(1000);
	}
	/* Even an idle unfinished sender must lose its connection promptly. */
	g_assert_true(saw_eof);
	return g_string_free(g_steal_pointer(&response), FALSE);
}

/*
 * test_streaming_body_limit:
 *
 * Reserve a kernel-selected loopback port, then transfer it to ingress.
 * The unfinished oversized request is the regression: a post-body check
 * never answers it. Valid fixed-length and chunked bodies, including the
 * exact cap, must still reach the callback byte-for-byte.
 */
static void
test_streaming_body_limit(void)
{
	g_autoptr(GSocket) reservation = NULL;
	g_autoptr(GInetAddress) inet = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	g_autoptr(GSocketAddress) bind_address = g_inet_socket_address_new(inet, 0);
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(ClawtWebhookIngress) ingress = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *response = NULL;
	StreamingLimits fixture = { 0, "abcdefgh" };
	guint16 port;

	reservation = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_TCP, &error);
	g_assert_no_error(error);
	g_assert_true(g_socket_bind(reservation, bind_address, FALSE, &error));
	g_assert_no_error(error);
	bound = g_socket_get_local_address(reservation, &error);
	g_assert_no_error(error);
	port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
	g_assert_true(g_socket_close(reservation, &error));
	g_assert_no_error(error);
	ingress = clawt_webhook_ingress_new(port, 8);
	clawt_webhook_ingress_set_deliver_func(ingress, streaming_deliver, &fixture);
	g_assert_true(clawt_webhook_ingress_start(ingress, FALSE, &error));
	g_assert_no_error(error);

	/* A normal HTTP client must receive 413 even while uploading its body. */
	{
		g_autoptr(SoupSession) session = soup_session_new();
		g_autofree gchar *huge = g_strnfill(2 * 1024 * 1024, 'x');
		EndToEnd exchange = { 0 };

		exchange.session = session;
		exchange.port = port;
		g_assert_cmpuint(post(&exchange, "/hooks/test", NULL, huge), ==,
			SOUP_STATUS_REQUEST_ENTITY_TOO_LARGE);
		g_assert_cmpuint(fixture.calls, ==, 0);
	}

	response = streaming_exchange(ingress,
		"POST /hooks/test HTTP/1.1\r\nHost: localhost\r\n"
		"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
		"4\r\nabcd\r\n4\r\nefgh\r\n1\r\ni\r\n");
	g_assert_nonnull(strstr(response, " 413 "));
	g_assert_cmpuint(fixture.calls, ==, 0);
	g_clear_pointer(&response, g_free);

	/* A huge HTTP chunk must be limited before that chunk is complete. */
	response = streaming_exchange(ingress,
		"POST /hooks/test HTTP/1.1\r\nHost: localhost\r\n"
		"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
		"100000000\r\nabcdefghi");
	g_assert_nonnull(strstr(response, " 413 "));
	g_assert_cmpuint(fixture.calls, ==, 0);
	g_clear_pointer(&response, g_free);

	response = streaming_exchange(ingress,
		"POST /hooks/test HTTP/1.1\r\nHost: localhost\r\n"
		"Content-Length: 9\r\nConnection: close\r\n\r\n");
	g_assert_nonnull(strstr(response, " 413 "));
	g_assert_cmpuint(fixture.calls, ==, 0);
	g_clear_pointer(&response, g_free);

	response = streaming_exchange(ingress,
		"POST /hooks/test HTTP/1.1\r\nHost: localhost\r\n"
		"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
		"4\r\nabcd\r\n4\r\nefgh\r\n0\r\n\r\n");
	g_assert_nonnull(strstr(response, " 200 "));
	g_assert_cmpuint(fixture.calls, ==, 1);
	g_clear_pointer(&response, g_free);

	response = streaming_exchange(ingress,
		"POST /hooks/test HTTP/1.1\r\nHost: localhost\r\n"
		"Content-Length: 8\r\nConnection: close\r\n\r\nabcdefgh");
	g_assert_nonnull(strstr(response, " 200 "));
	g_assert_cmpuint(fixture.calls, ==, 2);
	g_clear_pointer(&response, g_free);
	fixture.expected = "abc";
	response = streaming_exchange(ingress,
		"POST /hooks/test HTTP/1.1\r\nHost: localhost\r\n"
		"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
		"3\r\nabc\r\n0\r\n\r\n");
	g_assert_nonnull(strstr(response, " 200 "));
	g_assert_cmpuint(fixture.calls, ==, 3);
	g_clear_pointer(&response, g_free);
	response = streaming_exchange(ingress,
		"POST /hooks/test HTTP/1.1\r\nHost: localhost\r\n"
		"Content-Length: 3\r\nConnection: close\r\n\r\nabc");
	g_assert_nonnull(strstr(response, " 200 "));
	g_assert_cmpuint(fixture.calls, ==, 4);
	clawt_webhook_ingress_stop(ingress);
	while (g_main_context_iteration(NULL, FALSE))
		;
}

/*
 * The Grok routes, through the real listener.
 *
 * Every Grok test called the handler directly with a body in hand, so a
 * route that read the request buffer without flattening it -- and handed
 * the handler nothing -- passed them all, and the first real report was
 * answered 400.  This one sends the bytes over a socket, fixed-length and
 * chunked, and checks they arrive whole.
 */
typedef struct {
	guint        calls;
	const gchar *expected;
	ClawtWebhookRoute route;
	gchar       *job;
} GrokCapture;

static gchar *
grok_capture(ClawtWebhookRoute route, const gchar *job_id,
	GHashTable *headers, const guchar *body, gsize length,
	gpointer user_data, guint *status, const gchar **content_type)
{
	GrokCapture *capture = user_data;

	(void)headers;
	g_assert_nonnull(body);
	g_assert_cmpuint(length, ==, strlen(capture->expected));
	g_assert_cmpmem(body, length, capture->expected,
		strlen(capture->expected));
	capture->calls++;
	capture->route = route;
	g_free(capture->job);
	capture->job = g_strdup(job_id);
	*status = SOUP_STATUS_OK;
	*content_type = "application/json";
	return g_strdup("{}");
}

static void
test_grok_routes_receive_the_whole_body(void)
{
	g_autoptr(GSocket) reservation = NULL;
	g_autoptr(GInetAddress) inet = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	g_autoptr(GSocketAddress) bind_address = g_inet_socket_address_new(inet, 0);
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(ClawtWebhookIngress) ingress = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *response = NULL;
	GrokCapture capture = { 0, "{\"status\":\"done\",\"result\":\"pong\"}",
		CLAWT_WEBHOOK_ROUTE_NONE, NULL };
	g_autofree gchar *fixed = NULL;
	guint16 port;

	reservation = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_TCP, &error);
	g_assert_no_error(error);
	g_assert_true(g_socket_bind(reservation, bind_address, FALSE, &error));
	bound = g_socket_get_local_address(reservation, &error);
	g_assert_no_error(error);
	port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
	g_assert_true(g_socket_close(reservation, &error));
	ingress = clawt_webhook_ingress_new(port, 256 * 1024);
	clawt_webhook_ingress_set_grok_func(ingress, grok_capture, &capture);
	g_assert_true(clawt_webhook_ingress_start(ingress, FALSE, &error));
	g_assert_no_error(error);

	fixed = g_strdup_printf(
		"POST /grok/gj-70d186db8fb7 HTTP/1.1\r\nHost: localhost\r\n"
		"Content-Type: application/json\r\nContent-Length: %u\r\n"
		"Connection: close\r\n\r\n%s",
		(guint)strlen(capture.expected), capture.expected);
	response = streaming_exchange(ingress, fixed);
	g_assert_nonnull(strstr(response, " 200 "));
	g_assert_cmpuint(capture.calls, ==, 1);
	g_assert_cmpint(capture.route, ==, CLAWT_WEBHOOK_ROUTE_GROK_REPORT);
	g_assert_cmpstr(capture.job, ==, "gj-70d186db8fb7");
	g_clear_pointer(&response, g_free);

	/* In two chunks: the shape that had no contiguous data unflattened. */
	response = streaming_exchange(ingress,
		"POST /mcp/grok HTTP/1.1\r\nHost: localhost\r\n"
		"Content-Type: application/json\r\n"
		"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
		"11\r\n{\"status\":\"done\",\r\n"
		"10\r\n\"result\":\"pong\"}\r\n0\r\n\r\n");
	g_assert_nonnull(strstr(response, " 200 "));
	g_assert_cmpuint(capture.calls, ==, 2);
	g_assert_cmpint(capture.route, ==, CLAWT_WEBHOOK_ROUTE_GROK_MCP);

	g_free(capture.job);
}

static gboolean
note_gap(gpointer data)
{
    gint64 *last_and_gap = data;
    gint64 now = g_get_monotonic_time();

    if (now - last_and_gap[0] > last_and_gap[1])
        last_and_gap[1] = now - last_and_gap[0];
    last_and_gap[0] = now;
    return G_SOURCE_CONTINUE;
}

/*
 * A trigger whose secret is a command: the command waits (a locked pass
 * store does), and it was run on the loop for every delivery -- before
 * anything was authenticated, so anybody who could reach the port could
 * hold the daemon (VENTURE #771).  Resolved on a worker now: a 20 ms
 * timer keeps firing through a one-second command, and the delivery
 * still authenticates against what the command printed.
 *
 * clawt-test: serial /webhook/command-secret-keeps-the-loop
 * Its bound is on wall-clock time.
 */
static void
test_a_command_secret_keeps_the_loop(void)
{
    EndToEnd fixture = { 0 };
    g_autofree gchar *endpoint = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *minted = NULL;
    gint64 last_and_gap[2] = { 0, 0 };
    GSource *tick;
    guint status;
    static const gchar body[] =
        "{\"ref\": \"refs/heads/master\","
        " \"repository\": {\"full_name\": \"zach/clawtilla\"}}";

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    end_to_end_setup(&fixture, NULL);
    minted = add_trigger(&fixture,
                         "{\"id\": \"slow\", \"agent\": \"builder\","
                         " \"instructions\": \"go\","
                         " \"provider\": \"forgejo\"}");
    g_assert_nonnull(minted);
    clawt_trigger_set_secret(
        clawt_config_get_trigger(fixture.daemon->config, "slow"), "secret",
        CLAWT_SECRET_BACKEND_COMMAND, "sh -c 'sleep 1; printf s3cret'");
    endpoint = clawt_trigger_store_endpoint_for(fixture.daemon->trigger_store,
                                                "slow", TRUE, NULL);
    g_assert_nonnull(endpoint);
    path = g_strdup_printf("/hooks/%s", endpoint);

    tick = g_timeout_source_new(20);
    g_source_set_callback(tick, note_gap, last_and_gap, NULL);
    g_source_attach(tick, fixture.context);
    last_and_gap[0] = g_get_monotonic_time();
    {
        g_autoptr(GHashTable) headers = signed_headers("s3cret", body, "d-1");

        status = post(&fixture, path, headers, body);
    }
    g_source_destroy(tick);
    g_source_unref(tick);

    g_test_message("longest gap %" G_GINT64_FORMAT " us", last_and_gap[1]);
    g_assert_cmpuint(status, ==, SOUP_STATUS_OK);
    g_assert_cmpint(last_and_gap[1], <, 500 * 1000);

    end_to_end_teardown(&fixture);
}

/* ── A trigger's secret is kept, and resolved once per trigger ───── */

typedef struct {
    guint  pending;
    guint  status;
} Burst;

static void
on_burst_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
    SoupMessage *message = soup_session_get_async_result_message(
        SOUP_SESSION(source), result);
    Burst *burst = g_object_get_data(G_OBJECT(message), "burst");
    g_autoptr(GBytes) body = soup_session_send_and_read_finish(
        SOUP_SESSION(source), result, NULL);

    (void)user_data;
    (void)body;
    burst->status = soup_message_get_status(message);
    burst->pending--;
}

/* Starts one POST of @body to @path and counts it into @burst. */
static SoupMessage *
burst_post(EndToEnd *fixture, Burst *burst, const gchar *path,
           GHashTable *headers, const gchar *body)
{
    g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u%s",
                                            (guint)fixture->port, path);
    SoupMessage *message = soup_message_new("POST", url);
    g_autoptr(GBytes) sent = g_bytes_new(body, strlen(body));

    if (headers != NULL) {
        GHashTableIter iter;
        gpointer name;
        gpointer value;

        g_hash_table_iter_init(&iter, headers);
        while (g_hash_table_iter_next(&iter, &name, &value))
            soup_message_headers_append(
                soup_message_get_request_headers(message), name, value);
    }
    soup_message_set_request_body_from_bytes(message, "application/json",
                                             sent);
    g_object_set_data(G_OBJECT(message), "burst", burst);
    burst->pending++;
    soup_session_send_and_read_async(fixture->session, message,
                                     G_PRIORITY_DEFAULT, NULL, on_burst_sent,
                                     NULL);
    return message;
}

/* Pumps the fixture's context until @burst is answered, or 20 s pass. */
static gboolean
burst_wait(EndToEnd *fixture, Burst *burst)
{
    gint64 deadline = g_get_monotonic_time() + (20 * G_USEC_PER_SEC);

    while (burst->pending > 0) {
        if (g_get_monotonic_time() > deadline)
            return FALSE;
        g_main_context_iteration(fixture->context, FALSE);
        g_usleep(1000);
    }
    return TRUE;
}

/* Lines in @path: how many times a command secret ran. */
static guint
runs_in(const gchar *path)
{
    g_autofree gchar *contents = NULL;
    guint n = 0;
    const gchar *at;

    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return 0;
    for (at = contents; *at != '\0'; at++)
        if (*at == '\n')
            n++;
    return n;
}

/*
 * Every delivery resolved its trigger's secret before it was
 * authenticated, uncached, under one cap of 8 for the whole daemon: ten
 * junk POSTs at one known endpoint ran its password manager ten times
 * and answered 503 to a forge's real delivery to another trigger, which
 * GitHub does not retry (VENTURE #858).  Now the junk shares one
 * resolve, the other trigger's delivery is answered 200, and a delivery
 * inside the keep window runs nothing at all.
 */
static void
test_a_trigger_secret_is_resolved_once(void)
{
    EndToEnd fixture = { 0 };
    g_autofree gchar *slow_runs = NULL;
    g_autofree gchar *other_runs = NULL;
    g_autofree gchar *slow_command = NULL;
    g_autofree gchar *other_command = NULL;
    g_autofree gchar *slow_path = NULL;
    g_autofree gchar *other_path = NULL;
    g_autoptr(GPtrArray) sent = g_ptr_array_new_with_free_func(g_object_unref);
    Burst junk = { 0, 0 };
    Burst real = { 0, 0 };
    Burst again = { 0, 0 };
    guint i;
    static const gchar body[] =
        "{\"ref\": \"refs/heads/master\","
        " \"repository\": {\"full_name\": \"zach/clawtilla\"}}";

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    end_to_end_setup(&fixture, NULL);
    g_clear_object(&fixture.session);
    fixture.session = soup_session_new_with_options(
        "max-conns", 64, "max-conns-per-host", 32, NULL);

    g_free(add_trigger(&fixture,
                       "{\"id\": \"slow\", \"agent\": \"builder\","
                       " \"instructions\": \"go\", \"provider\": \"forgejo\"}"));
    g_free(add_trigger(&fixture,
                       "{\"id\": \"other\", \"agent\": \"reviewer\","
                       " \"instructions\": \"go\", \"provider\": \"forgejo\"}"));
    slow_runs = g_build_filename(fixture.dir, "slow-runs", NULL);
    other_runs = g_build_filename(fixture.dir, "other-runs", NULL);
    slow_command = g_strdup_printf(
        "sh -c 'echo run >> %s; sleep 1; printf s3cret'", slow_runs);
    other_command = g_strdup_printf(
        "sh -c 'echo run >> %s; printf 0ther'", other_runs);
    clawt_trigger_set_secret(
        clawt_config_get_trigger(fixture.daemon->config, "slow"), "secret",
        CLAWT_SECRET_BACKEND_COMMAND, slow_command);
    clawt_trigger_set_secret(
        clawt_config_get_trigger(fixture.daemon->config, "other"), "secret",
        CLAWT_SECRET_BACKEND_COMMAND, other_command);
    {
        g_autofree gchar *slow = clawt_trigger_store_endpoint_for(
            fixture.daemon->trigger_store, "slow", TRUE, NULL);
        g_autofree gchar *other = clawt_trigger_store_endpoint_for(
            fixture.daemon->trigger_store, "other", TRUE, NULL);

        slow_path = g_strdup_printf("/hooks/%s", slow);
        other_path = g_strdup_printf("/hooks/%s", other);
    }

    /* Ten unsigned junk deliveries at the slow trigger, all at once. */
    for (i = 0; i < 10; i++)
        g_ptr_array_add(sent, burst_post(&fixture, &junk, slow_path, NULL,
                                         body));
    {
        gint64 settle = g_get_monotonic_time() + (200 * G_TIME_SPAN_MILLISECOND);

        while (g_get_monotonic_time() < settle) {
            g_main_context_iteration(fixture.context, FALSE);
            g_usleep(1000);
        }
    }

    /* A forge's real delivery to the other trigger, meanwhile. */
    {
        g_autoptr(GHashTable) headers = signed_headers("0ther", body, "d-858");

        g_ptr_array_add(sent, burst_post(&fixture, &real, other_path, headers,
                                         body));
    }

    g_assert_true(burst_wait(&fixture, &real));
    g_assert_cmpuint(real.status, ==, SOUP_STATUS_OK);
    g_assert_true(burst_wait(&fixture, &junk));
    g_assert_cmpuint(runs_in(slow_runs), ==, 1);

    /* Inside the keep window: a signed delivery runs nothing. */
    {
        g_autoptr(GHashTable) headers = signed_headers("s3cret", body, "d-858b");

        g_ptr_array_add(sent, burst_post(&fixture, &again, slow_path, headers,
                                         body));
    }
    g_assert_true(burst_wait(&fixture, &again));
    g_assert_cmpuint(again.status, ==, SOUP_STATUS_OK);
    g_assert_cmpuint(runs_in(slow_runs), ==, 1);

    end_to_end_teardown(&fixture);
}

static void
count_unresolved(const gchar *domain, GLogLevelFlags level,
                 const gchar *message, gpointer data)
{
    guint *said = data;

    (void)domain;
    (void)level;

    if (strstr(message, "could not resolve") != NULL)
        (*said)++;
}

/*
 * A trigger whose secret cannot be had refuses every delivery, a signed
 * one and one signed with nothing alike; once it has been had, the last
 * good one goes on checking signatures while the command fails, and a
 * wrong signature is refused all the same (#1034).
 */
static void
test_a_trigger_with_no_secret_refuses(void)
{
    static const struct {
        gboolean     works;      /* the command, from this delivery on */
        const gchar *signed_by;
        guint        status;
        guint        warnings;   /* so far */
    } steps[] = {
        { FALSE, "s3cret", 401, 1 },
        { FALSE, "",       401, 2 },
        { TRUE,  "s3cret", 200, 2 },
        { FALSE, "s3cret", 200, 3 },
        { FALSE, "wrong",  401, 4 },
        { FALSE, "",       401, 5 }
    };
    EndToEnd fixture = { 0 };
    g_autofree gchar *value = NULL;
    g_autofree gchar *command = NULL;
    g_autofree gchar *endpoint = NULL;
    g_autofree gchar *path = NULL;
    GLogLevelFlags fatal;
    guint handler;
    guint said = 0;
    guint i;
    static const gchar body[] =
        "{\"ref\": \"refs/heads/master\","
        " \"repository\": {\"full_name\": \"zach/clawtilla\"}}";

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    end_to_end_setup(&fixture, NULL);
    g_free(add_trigger(&fixture,
                       "{\"id\": \"locked\", \"agent\": \"builder\","
                       " \"instructions\": \"go\","
                       " \"provider\": \"forgejo\"}"));
    value = g_build_filename(fixture.dir, "value", NULL);
    command = g_strdup_printf("cat %s", value);
    clawt_trigger_set_secret(
        clawt_config_get_trigger(fixture.daemon->config, "locked"), "secret",
        CLAWT_SECRET_BACKEND_COMMAND, command);
    endpoint = clawt_trigger_store_endpoint_for(fixture.daemon->trigger_store,
                                                "locked", TRUE, NULL);
    path = g_strdup_printf("/hooks/%s", endpoint);

    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING,
                                count_unresolved, &said);
    for (i = 0; i < G_N_ELEMENTS(steps); i++) {
        g_autofree gchar *delivery = g_strdup_printf("d-1034-%u", i);
        g_autoptr(GHashTable) headers =
            signed_headers(steps[i].signed_by, body, delivery);

        if (steps[i].works)
            g_assert_true(g_file_set_contents(value, "s3cret", -1, NULL));
        else
            g_unlink(value);
        clawt_daemon_trigger_secrets_test_age(fixture.daemon,
                                              61 * G_USEC_PER_SEC);

        g_test_message("step %u", i);
        g_assert_cmpuint(post(&fixture, path, headers, body), ==,
                         steps[i].status);
        g_assert_cmpuint(said, ==, steps[i].warnings);

        /* The first good one is held to be looked at, then switched on. */
        if (steps[i].works) {
            g_autoptr(JsonNode) frame =
                clawt_ipc_request_new("trigger.update", "on");
            g_autoptr(JsonNode) reply = NULL;

            clawt_ipc_frame_set_payload(frame, json_from_string(
                "{\"id\": \"locked\", \"enabled\": true}", NULL));
            reply = clawt_daemon_handle_request(fixture.daemon, frame);
            g_assert_false(clawt_ipc_frame_is_error(reply));
        }
    }
    g_log_remove_handler("Clawtilla", handler);
    g_log_set_always_fatal(fatal);

    end_to_end_teardown(&fixture);
}

/* A trigger called "ci" whose secret is @locator; its path. */
static gchar *
trigger_with_secret(EndToEnd *fixture, ClawtSecretBackend backend,
                    const gchar *locator)
{
    g_autofree gchar *endpoint = NULL;
    g_autoptr(GError) error = NULL;

    g_free(add_trigger(fixture,
                       "{\"id\": \"ci\", \"agent\": \"builder\","
                       " \"instructions\": \"go\","
                       " \"provider\": \"forgejo\"}"));
    clawt_trigger_set_secret(
        clawt_config_get_trigger(fixture->daemon->config, "ci"), "secret",
        backend, locator);
    g_assert_true(clawt_config_save(fixture->daemon->config, &error));
    g_assert_no_error(error);
    endpoint = clawt_trigger_store_endpoint_for(fixture->daemon->trigger_store,
                                                "ci", TRUE, NULL);
    return g_strdup_printf("/hooks/%s", endpoint);
}

/* On, once its first delivery has been looked at; until then it is held. */
static void
switch_on(EndToEnd *fixture)
{
    g_autoptr(JsonNode) frame = clawt_ipc_request_new("trigger.update", "on");
    g_autoptr(JsonNode) reply = NULL;

    clawt_ipc_frame_set_payload(frame, json_from_string(
        "{\"id\": \"ci\", \"enabled\": true}", NULL));
    reply = clawt_daemon_handle_request(fixture->daemon, frame);
    g_assert_false(clawt_ipc_frame_is_error(reply));
}

#define PUSH \
    "{\"ref\": \"refs/heads/master\"," \
    " \"repository\": {\"full_name\": \"zach/clawtilla\"}}"

/*
 * A secret that was withdrawn stops opening its trigger: at once after a
 * reload, and when the kept minute is over without one.  Only a program
 * that fails is bridged, as a locked password manager is, for five
 * minutes since it last answered.
 */
static void
test_a_withdrawn_secret_refuses(void)
{
    static const struct {
        const gchar        *what;
        ClawtSecretBackend  backend;
        gboolean            emptied;    /* rather than removed */
        gboolean            reload;
        guint               seconds;
        guint               status;
    } ways[] = {
        { "file, reload", CLAWT_SECRET_BACKEND_FILE, FALSE, TRUE, 0, 401 },
        { "file, a minute", CLAWT_SECRET_BACKEND_FILE, FALSE, FALSE, 61, 401 },
        { "file emptied", CLAWT_SECRET_BACKEND_FILE, TRUE, TRUE, 0, 401 },
        { "env, reload", CLAWT_SECRET_BACKEND_ENV, FALSE, TRUE, 0, 401 },
        { "env, a minute", CLAWT_SECRET_BACKEND_ENV, FALSE, FALSE, 61, 401 },
        { "command, reload", CLAWT_SECRET_BACKEND_COMMAND, FALSE, TRUE, 0,
          401 },
        { "command, a minute", CLAWT_SECRET_BACKEND_COMMAND, FALSE, FALSE, 61,
          200 },
        { "command, five", CLAWT_SECRET_BACKEND_COMMAND, FALSE, FALSE, 301,
          401 },
        { "command emptied", CLAWT_SECRET_BACKEND_COMMAND, TRUE, FALSE, 61,
          401 }
    };
    GLogLevelFlags fatal;
    guint said = 0;
    guint handler;
    guint i;

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_WARNING,
                                count_unresolved, &said);

    for (i = 0; i < G_N_ELEMENTS(ways); i++) {
        EndToEnd fixture = { 0 };
        g_autofree gchar *value = NULL;
        g_autofree gchar *command = NULL;
        g_autofree gchar *path = NULL;
        g_autoptr(GHashTable) before = signed_headers("s3cret", PUSH, "d-1");
        g_autoptr(GHashTable) after = signed_headers("s3cret", PUSH, "d-2");

        g_test_message("%s", ways[i].what);
        end_to_end_setup(&fixture, NULL);
        value = g_build_filename(fixture.dir, "value", NULL);
        command = g_strdup_printf("cat %s", value);
        g_assert_true(g_file_set_contents(value, "s3cret", -1, NULL));
        g_setenv("CLAWT_TEST_HOOK_SECRET", "s3cret", TRUE);
        path = trigger_with_secret(
            &fixture, ways[i].backend,
            ways[i].backend == CLAWT_SECRET_BACKEND_FILE ? value
            : ways[i].backend == CLAWT_SECRET_BACKEND_ENV
                ? "CLAWT_TEST_HOOK_SECRET" : command);
        g_assert_cmpuint(post(&fixture, path, before, PUSH), ==, 200);
        switch_on(&fixture);

        g_unsetenv("CLAWT_TEST_HOOK_SECRET");
        if (ways[i].emptied)
            g_assert_true(g_file_set_contents(value, "\n", -1, NULL));
        else
            g_assert_cmpint(g_unlink(value), ==, 0);
        if (ways[i].reload)
            g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
        clawt_daemon_trigger_secrets_test_age(
            fixture.daemon, ways[i].seconds * G_USEC_PER_SEC);

        g_assert_cmpuint(post(&fixture, path, after, PUSH), ==,
                         ways[i].status);
        end_to_end_teardown(&fixture);
    }

    g_log_remove_handler("Clawtilla", handler);
    g_log_set_always_fatal(fatal);
    g_assert_cmpuint(said, ==, G_N_ELEMENTS(ways));
}

/*
 * A delivery that waited for its trigger's secret is judged as things are
 * when that is in: a trigger switched off or removed meanwhile answers as
 * one that is, and one given another secret, or reloaded, is checked with
 * what the secret is now.
 */
static void
test_a_waiting_delivery_is_judged_anew(void)
{
    enum { OFF, REMOVED, ANOTHER, RELOADED };
    static const guint statuses[] = { 404, 404, 401, 401 };
    guint what;

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    for (what = OFF; what <= RELOADED; what++) {
        EndToEnd fixture = { 0 };
        Burst waiting = { 0, 0 };
        g_autofree gchar *value = NULL;
        g_autofree gchar *runs = NULL;
        g_autofree gchar *command = NULL;
        g_autofree gchar *path = NULL;
        g_autoptr(GHashTable) headers = signed_headers("s3cret", PUSH, "d-1");
        g_autoptr(SoupMessage) message = NULL;
        g_autoptr(JsonNode) frame = NULL;
        g_autoptr(JsonNode) reply = NULL;
        ClawtTrigger *trigger;
        gint64 until;

        g_test_message("%u", what);
        end_to_end_setup(&fixture, NULL);
        value = g_build_filename(fixture.dir, "value", NULL);
        runs = g_build_filename(fixture.dir, "runs", NULL);
        /* read first, and slow to say so */
        command = g_strdup_printf(
            "sh -c 'v=$(cat %s); echo run >> %s; sleep 1; echo $v'", value,
            runs);
        g_assert_true(g_file_set_contents(value, "s3cret", -1, NULL));

        /*
         * Looked at and switched on first: one still waiting for its
         * first delivery takes it while it is off.
         */
        path = trigger_with_secret(&fixture, CLAWT_SECRET_BACKEND_FILE, value);
        {
            g_autoptr(GHashTable) hello = signed_headers("s3cret", PUSH,
                                                         "d-0");

            g_assert_cmpuint(post(&fixture, path, hello, PUSH), ==, 200);
        }
        switch_on(&fixture);
        clawt_trigger_set_secret(
            clawt_config_get_trigger(fixture.daemon->config, "ci"), "secret",
            CLAWT_SECRET_BACKEND_COMMAND, command);
        g_assert_true(clawt_config_save(fixture.daemon->config, NULL));

        message = burst_post(&fixture, &waiting, path, headers, PUSH);
        until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
        while (runs_in(runs) == 0 && g_get_monotonic_time() < until) {
            g_main_context_iteration(fixture.context, FALSE);
            g_usleep(1000);
        }
        g_assert_cmpuint(runs_in(runs), ==, 1);

        trigger = clawt_config_get_trigger(fixture.daemon->config, "ci");
        switch (what) {
        case OFF:
            frame = clawt_ipc_request_new("trigger.update", "t");
            clawt_ipc_frame_set_payload(frame, json_from_string(
                "{\"id\": \"ci\", \"enabled\": false}", NULL));
            break;
        case REMOVED:
            frame = clawt_ipc_request_new("trigger.remove", "t");
            clawt_ipc_frame_set_payload(frame, json_from_string(
                "{\"id\": \"ci\"}", NULL));
            break;
        case ANOTHER:
            clawt_trigger_set_secret(trigger, "secret",
                                     CLAWT_SECRET_BACKEND_COMMAND,
                                     "echo another");
            break;
        default:
            g_assert_true(g_file_set_contents(value, "another", -1, NULL));
            g_assert_true(clawt_daemon_reload(fixture.daemon, NULL));
            break;
        }
        if (frame != NULL) {
            reply = clawt_daemon_handle_request(fixture.daemon, frame);
            g_assert_false(clawt_ipc_frame_is_error(reply));
        }

        g_assert_true(burst_wait(&fixture, &waiting));
        g_assert_cmpuint(waiting.status, ==, statuses[what]);
        end_to_end_teardown(&fixture);
    }
}

/*
 * A delivery still waiting on its trigger's secret when the daemon stops
 * is refused, not handed to a store that has been closed (#1002).
 */
static void
test_a_stop_refuses_a_waiting_delivery(void)
{
    EndToEnd fixture = { 0 };
    Burst waiting = { 0, 0 };
    g_autofree gchar *endpoint = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(GHashTable) headers = NULL;
    g_autoptr(SoupMessage) message = NULL;
    gint64 until;
    static const gchar body[] = "{\"ref\": \"refs/heads/master\"}";

    if (!integration_enabled()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    end_to_end_setup(&fixture, NULL);
    g_free(add_trigger(&fixture,
                       "{\"id\": \"slow\", \"agent\": \"builder\","
                       " \"instructions\": \"go\", \"provider\": \"forgejo\"}"));
    clawt_trigger_set_secret(
        clawt_config_get_trigger(fixture.daemon->config, "slow"), "secret",
        CLAWT_SECRET_BACKEND_COMMAND, "sh -c 'sleep 1; printf s3cret'");
    endpoint = clawt_trigger_store_endpoint_for(fixture.daemon->trigger_store,
                                                "slow", TRUE, NULL);
    path = g_strdup_printf("/hooks/%s", endpoint);
    headers = signed_headers("s3cret", body, "d-1002");
    message = burst_post(&fixture, &waiting, path, headers, body);

    /* until the delivery is waiting on the command, then stop under it */
    until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (fixture.daemon->trigger_secrets == NULL &&
           g_get_monotonic_time() < until) {
        g_main_context_iteration(fixture.context, FALSE);
        g_usleep(1000);
    }
    g_assert_nonnull(fixture.daemon->trigger_secrets);
    clawt_daemon_stop(fixture.daemon);

    /* the command ends in here; a critical from the closed store is fatal */
    until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
    while (g_get_monotonic_time() < until) {
        g_main_context_iteration(fixture.context, FALSE);
        g_usleep(1000);
    }
    g_assert_cmpuint(waiting.pending, ==, 0);
    g_assert_cmpuint(waiting.status, !=, SOUP_STATUS_OK);

    end_to_end_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);
	g_test_add_func("/webhook/streaming-body-limit", test_streaming_body_limit);
	g_test_add_func("/webhook/grok-routes-whole-body",
		test_grok_routes_receive_the_whole_body);

    g_test_add_func("/webhook/trigger-secret-resolved-once",
                    test_a_trigger_secret_is_resolved_once);
    g_test_add_func("/webhook/stop-refuses-a-waiting-delivery",
                    test_a_stop_refuses_a_waiting_delivery);
    g_test_add_func("/webhook/only-two-paths",
                    test_only_health_and_hooks_are_served);
    g_test_add_func("/webhook/health-is-a-get", test_health_is_a_get);
    g_test_add_func("/webhook/delivery-is-a-post",
                    test_a_delivery_is_a_post_to_an_endpoint);
    g_test_add_func("/webhook/traversal-is-not-found",
                    test_a_traversal_is_not_found_rather_than_wrong_method);
    g_test_add_func("/webhook/dotted-endpoint",
                    test_a_dotted_endpoint_is_still_just_an_endpoint);
    g_test_add_func("/webhook/binds-loopback",
                    test_it_binds_the_loopback_and_says_what_bound);
    g_test_add_func("/webhook/unstarted-listens-nowhere",
                    test_an_unstarted_ingress_is_listening_nowhere);
    g_test_add_func("/webhook/no-port-listens-nowhere",
                    test_a_number_that_is_no_port_listens_nowhere);
    g_test_add_func("/webhook/end-to-end", test_the_delivery_path_end_to_end);
    g_test_add_func("/webhook/command-secret-keeps-the-loop",
                    test_a_command_secret_keeps_the_loop);
    g_test_add_func("/webhook/no-secret-refuses",
                    test_a_trigger_with_no_secret_refuses);
    g_test_add_func("/webhook/withdrawn-secret-refuses",
                    test_a_withdrawn_secret_refuses);
    g_test_add_func("/webhook/waiting-delivery-is-judged-anew",
                    test_a_waiting_delivery_is_judged_anew);
    g_test_add_func("/webhook/capability-url",
                    test_a_capability_url_opens_a_generic_trigger);

    return g_test_run();
}
