/*
 * test-connector.c - The catalogue, and what reaches the tool server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The plan tests carry the weight here, and the assertion that matters
 * in them is a negative one: that the credential is in the environment
 * or a header and *nowhere in the argument vector*.  An argv is readable
 * from the process table by everything on the machine, so a credential
 * that reached it would be exposed to precisely what the broker exists
 * to keep it from -- and that is not visible by reading the code which
 * builds the argv. It is visible by looking for the value in the result.
 */

#include <clawtilla.h>

#include <fcntl.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <gio/gunixsocketaddress.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>

#include "clawt-test-util.h"

/* ── The catalogue ───────────────────────────────────────────────── */

static void
test_the_builtin_catalogue_is_whole(void)
{
    gsize n = 0;
    const ClawtConnectorInfo *builtin = clawt_connector_catalog_builtin(&n);
    gsize i;

    g_assert_cmpuint(n, >, 0);

    for (i = 0; i < n; i++) {
        /*
         * A connector with no category is invisible in a list grouped by
         * category, and one with no name shows as a blank row.
         */
        g_assert_nonnull(builtin[i].id);
        g_assert_nonnull(builtin[i].name);
        g_assert_nonnull(builtin[i].category);

        /*
         * An OAuth connector with no endpoints cannot start a flow --
         * unless it discovers them, which only a server reached by URL
         * can, so such an entry must name no stdio server either, and
         * must be the generic remote entry or name its server's URL
         * (higgsfield does) -- anything else has nobody to ask.
         */
        if ((builtin[i].auth == CLAWT_CONNECTOR_AUTH_DEVICE ||
             builtin[i].auth == CLAWT_CONNECTOR_AUTH_PKCE) &&
            (builtin[i].auth_url == NULL || builtin[i].token_url == NULL)) {
            g_assert_true(g_strcmp0(builtin[i].id,
                                    CLAWT_CONNECTOR_PROVIDER_REMOTE) == 0 ||
                          builtin[i].server_url != NULL);
            g_assert_null(builtin[i].server_command);
            g_assert_cmpint(builtin[i].placement, ==,
                            CLAWT_CREDENTIAL_PLACEMENT_HEADER);
        }

        /* And one with no name for its credential cannot pass it on. */
        g_assert_nonnull(builtin[i].credential_name);
    }
}

static gchar *
write_overlay(const gchar *body)
{
    gchar *dir = g_dir_make_tmp("clawt-conn-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "10-extra.yaml", NULL);

    g_file_set_contents(path, body, -1, NULL);

    return dir;
}

static void
test_an_overlay_adds_a_connector(void)
{
    g_autofree gchar *dir = write_overlay(
        "connectors:\n"
        "  - id: acme\n"
        "    name: Acme\n"
        "    category: Testing\n"
        "    auth: api_key\n"
        "    credential_name: ACME_KEY\n");
    g_autoptr(GPtrArray) catalog = clawt_connector_catalog_load(dir, NULL);
    const ClawtConnectorInfo *found =
        clawt_connector_catalog_find(catalog, "acme");

    g_assert_nonnull(found);
    g_assert_cmpstr(found->name, ==, "Acme");
    g_assert_cmpint(found->auth, ==, CLAWT_CONNECTOR_AUTH_API_KEY);

    /* And the built-ins are still there beside it. */
    g_assert_nonnull(clawt_connector_catalog_find(catalog, "github"));

    clawt_test_remove_tree(dir);
}

/*
 * Replaced wholesale rather than merged.
 *
 * Half an override -- a new token endpoint against an old authorization
 * endpoint -- is a combination nobody wrote down, and it fails pointing
 * at neither file.
 */
static void
test_an_overlay_replaces_rather_than_merges(void)
{
    g_autofree gchar *dir = write_overlay(
        "connectors:\n"
        "  - id: github\n"
        "    name: Our GitHub Enterprise\n"
        "    category: Code forges\n"
        "    auth: device\n"
        "    auth_url: https://ghe.example.com/login/device/code\n"
        "    credential_name: GH_TOKEN\n");
    g_autoptr(GPtrArray) catalog = clawt_connector_catalog_load(dir, NULL);
    const ClawtConnectorInfo *found =
        clawt_connector_catalog_find(catalog, "github");

    g_assert_nonnull(found);
    g_assert_cmpstr(found->name, ==, "Our GitHub Enterprise");
    g_assert_cmpstr(found->auth_url, ==,
                    "https://ghe.example.com/login/device/code");

    /* The built-in's token_url must not survive underneath. */
    g_assert_null(found->token_url);

    clawt_test_remove_tree(dir);
}

/*
 * One unusable entry must not take the others away: this is read on the
 * path that starts the daemon.
 */
static void
test_a_broken_entry_does_not_take_the_file_with_it(void)
{
    g_autofree gchar *dir = write_overlay(
        "connectors:\n"
        "  - name: no id at all\n"
        "  - id: fine\n"
        "    name: Fine\n"
        "    category: Testing\n"
        "    credential_name: K\n");
    g_autoptr(GPtrArray) catalog = NULL;

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*needs an id*");

    catalog = clawt_connector_catalog_load(dir, NULL);

    g_test_assert_expected_messages();

    g_assert_nonnull(clawt_connector_catalog_find(catalog, "fine"));

    clawt_test_remove_tree(dir);
}

/*
 * `credential_format` reaches a substitution and arrives from a file
 * somebody edited.  Anything other than one %s is refused at load, so a
 * typo cannot become a wrong credential -- or worse.
 */
static void
test_a_format_string_must_be_one_placeholder(void)
{
    g_autofree gchar *dir = write_overlay(
        "connectors:\n"
        "  - id: bad\n"
        "    name: Bad\n"
        "    category: Testing\n"
        "    credential_name: Authorization\n"
        "    credential_format: \"Bearer %d\"\n");
    g_autoptr(GPtrArray) catalog = NULL;

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*credential_format*");

    catalog = clawt_connector_catalog_load(dir, NULL);

    g_test_assert_expected_messages();
    g_assert_null(clawt_connector_catalog_find(catalog, "bad"));

    clawt_test_remove_tree(dir);
}

static void
test_a_credential_is_formatted(void)
{
    gsize n = 0;
    const ClawtConnectorInfo *builtin = clawt_connector_catalog_builtin(&n);
    const ClawtConnectorInfo *bearer = NULL;
    const ClawtConnectorInfo *plain = NULL;
    g_autofree gchar *decorated = NULL;
    g_autofree gchar *bare = NULL;
    gsize i;

    for (i = 0; i < n; i++) {
        if (g_strcmp0(builtin[i].id, "bearer") == 0)
            bearer = &builtin[i];
        else if (g_strcmp0(builtin[i].id, "api-key") == 0)
            plain = &builtin[i];
    }

    g_assert_nonnull(bearer);
    g_assert_nonnull(plain);

    decorated = clawt_connector_format_credential(bearer, "abc123");
    bare = clawt_connector_format_credential(plain, "abc123");

    /*
     * The difference between these two is invisible in a config file and
     * produces a 401 that names neither.
     */
    g_assert_cmpstr(decorated, ==, "Bearer abc123");
    g_assert_cmpstr(bare, ==, "abc123");
}

/* ── Endpoints for a service somebody hosts themselves ───────────── */

static void
test_a_hosted_service_joins_its_endpoints(void)
{
    g_autoptr(GPtrArray) catalog = clawt_connector_catalog_load(NULL, NULL);
    const ClawtConnectorInfo *gitlab =
        clawt_connector_catalog_find(catalog, "gitlab");
    const ClawtConnectorInfo *github =
        clawt_connector_catalog_find(catalog, "github");
    g_autofree gchar *flagship = NULL;
    g_autofree gchar *own = NULL;
    g_autofree gchar *bare_host = NULL;
    g_autofree gchar *trailing = NULL;
    g_autofree gchar *absolute = NULL;

    g_assert_nonnull(gitlab);
    g_assert_nonnull(github);

    /* No instance named: the provider's own host. */
    flagship = clawt_connector_resolve_url(gitlab, gitlab->token_url, NULL);
    g_assert_cmpstr(flagship, ==, "https://gitlab.com/oauth/token");

    /* One named: theirs. */
    own = clawt_connector_resolve_url(gitlab, gitlab->token_url,
                                      "https://gitlab.example.com");
    g_assert_cmpstr(own, ==, "https://gitlab.example.com/oauth/token");

    /*
     * A host with no scheme gets https rather than http. Somebody who
     * typed a bare hostname did not mean to send an OAuth exchange in
     * the clear.
     */
    bare_host = clawt_connector_resolve_url(gitlab, gitlab->token_url,
                                            "gitlab.example.com");
    g_assert_cmpstr(bare_host, ==, "https://gitlab.example.com/oauth/token");

    /* A trailing slash must not produce a doubled one. */
    trailing = clawt_connector_resolve_url(gitlab, gitlab->token_url,
                                           "https://gitlab.example.com/");
    g_assert_cmpstr(trailing, ==, "https://gitlab.example.com/oauth/token");

    /*
     * A connector that is not self-hostable ignores an instance
     * entirely: github.com is where GitHub is.
     */
    absolute = clawt_connector_resolve_url(github, github->token_url,
                                           "https://elsewhere.example.com");
    g_assert_cmpstr(absolute, ==,
                    "https://github.com/login/oauth/access_token");
}

/*
 * An instance name comes from a config file, so it may hold a slash --
 * which would put the credential outside the secrets directory, possibly
 * on top of something else.
 */
static void
test_a_token_path_stays_in_the_secrets_directory(void)
{
    g_autofree gchar *ordinary = clawt_connector_token_path("/s", "work");
    g_autofree gchar *awkward =
        clawt_connector_token_path("/s", "../../etc/shadow");
    g_autofree gchar *legacy = clawt_connector_legacy_token_path("/s",
                                                                 "work");
    g_autofree gchar *legacy_awkward =
        clawt_connector_legacy_token_path("/s", "../../etc/shadow");

    g_assert_cmpstr(ordinary, ==, "/s/connectors/work/token.json");
    g_assert_null(strstr(awkward, "/etc/"));
    g_assert_true(g_str_has_prefix(awkward, "/s/connectors/"));

    g_assert_cmpstr(legacy, ==, "/s/connector-work.json");
    g_assert_null(strstr(legacy_awkward, "/etc/"));
    g_assert_true(g_str_has_prefix(legacy_awkward, "/s/"));
}

/*
 * The directory a confined box binds.  A name that would make it the
 * whole of secrets.dir (`..`), all of connectors/ (`` or `.`), or a
 * directory outside it, is folded into a name of its own -- because
 * that directory bound into one agent's box would hand it every
 * connector's credential.
 */
static void
test_a_token_dir_is_one_connector_and_nothing_more(void)
{
    static const gchar *const names[] = {
        "..", ".", "", "../x", "a/b", ".hidden", " spaced", NULL
    };
    g_autofree gchar *plain = clawt_connector_token_dir("/s", "work");
    guint i;

    g_assert_cmpstr(plain, ==, "/s/connectors/work");

    for (i = 0; names[i] != NULL; i++) {
        g_autofree gchar *dir = clawt_connector_token_dir("/s", names[i]);
        g_autofree gchar *base = g_path_get_basename(dir);
        g_autofree gchar *parent = g_path_get_dirname(dir);

        g_test_message("'%s' -> %s", names[i], dir);
        g_assert_cmpstr(parent, ==, "/s/connectors");
        g_assert_cmpstr(base, !=, ".");
        g_assert_cmpstr(base, !=, "..");
        g_assert_true(*base != '\0' && base[0] != '.');
        g_assert_null(strchr(base, '/'));
    }
}

/*
 * Which file holds the credential now.  A path somebody chose wins; the
 * daemon's own wins over the old flat layout and over a config that
 * names nothing yet, because a confined relay reads the config its box
 * started with and the credential may have moved or arrived since.
 */
static void
test_the_current_token_file_is_found(void)
{
    g_autofree gchar *made = g_dir_make_tmp("clawt-token-file-XXXXXX", NULL);
    g_autofree gchar *dir = clawt_canonicalize_missing(made);
    g_autofree gchar *current = clawt_connector_token_path(dir, "work");
    g_autofree gchar *legacy = clawt_connector_legacy_token_path(dir, "work");
    g_autofree gchar *chosen = g_build_filename(dir, "chosen.json", NULL);
    g_autofree gchar *found = NULL;
    g_autofree gchar *current_dir = clawt_connector_token_dir(dir, "work");

    /* Nothing moved yet: the config is the answer, or nothing is. */
    found = clawt_connector_find_token_file(dir, "work", legacy);
    g_assert_cmpstr(found, ==, legacy);
    g_clear_pointer(&found, g_free);
    found = clawt_connector_find_token_file(dir, "work", NULL);
    g_assert_null(found);

    /* Moved, or connected since the config was read. */
    g_assert_cmpint(g_mkdir_with_parents(current_dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(current, "{}", -1, NULL));
    found = clawt_connector_find_token_file(dir, "work", legacy);
    g_assert_cmpstr(found, ==, current);
    g_clear_pointer(&found, g_free);
    found = clawt_connector_find_token_file(dir, "work", NULL);
    g_assert_cmpstr(found, ==, current);
    g_clear_pointer(&found, g_free);
    found = clawt_connector_find_token_file(dir, "work", current);
    g_assert_cmpstr(found, ==, current);
    g_clear_pointer(&found, g_free);

    /* A path somebody chose is used as written, even with ours there. */
    found = clawt_connector_find_token_file(dir, "work", chosen);
    g_assert_cmpstr(found, ==, chosen);
    g_clear_pointer(&found, g_free);

    clawt_test_remove_tree(dir);
}

/* ── What the relay says back ────────────────────────────────────── */

/*
 * forward_one()'s empty-reply bug, without a socket: the copy read the
 * length before the call that sets it, so every successful reply from a
 * remote connector became "" and was dropped.  The whole body must come
 * back.
 */
static void
test_a_reply_body_is_copied_whole(void)
{
    static const gchar reply[] =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"result\":{}}";
    g_autoptr(GBytes) body = g_bytes_new_static(reply, sizeof(reply) - 1);
    g_autoptr(GBytes) empty = g_bytes_new_static("", 0);
    g_autofree gchar *text = clawt_connector_relay_body_text(body);
    g_autofree gchar *nothing = clawt_connector_relay_body_text(empty);
    g_autofree gchar *null_body = clawt_connector_relay_body_text(NULL);

    g_assert_cmpstr(text, ==, reply);
    g_assert_cmpuint(strlen(text), ==, sizeof(reply) - 1);
    g_assert_cmpstr(nothing, ==, "");
    g_assert_cmpstr(null_body, ==, "");
}

/* ── A successful reply through the HTTP bridge ──────────────────── */

typedef struct {
    guint  requests;
    guint  with_credential;
    guint  with_session;
    gchar *methods;
} FakeMcpServer;

/*
 * A streamable-HTTP MCP server, as small as one gets: initialize answers
 * JSON with a session id, the initialized notification gets 202 and
 * nothing, and tools/list answers as an SSE stream -- both shapes a
 * server may choose per request.
 */
static void
mcp_handler(SoupServer        *server,
            SoupServerMessage *message,
            const char        *path,
            GHashTable        *query,
            gpointer           user_data)
{
    FakeMcpServer *seen = user_data;
    SoupMessageHeaders *in = soup_server_message_get_request_headers(message);
    SoupMessageHeaders *out = soup_server_message_get_response_headers(message);
    g_autoptr(GBytes) body = soup_message_body_flatten(
        soup_server_message_get_request_body(message));
    g_autofree gchar *text = g_strndup(g_bytes_get_data(body, NULL),
                                       g_bytes_get_size(body));
    g_autoptr(JsonNode) node = json_from_string(text, NULL);
    const gchar *method;
    gchar *joined;

    seen->requests++;

    if (g_strcmp0(soup_message_headers_get_one(in, "Authorization"),
                  "Bearer tk-relay") == 0)
        seen->with_credential++;

    if (g_strcmp0(soup_message_headers_get_one(in, "Mcp-Session-Id"),
                  "s-42") == 0)
        seen->with_session++;

    g_assert_nonnull(node);
    method = json_object_get_string_member_with_default(
        json_node_get_object(node), "method", "?");
    joined = g_strconcat(seen->methods != NULL ? seen->methods : "",
                         method, " ", NULL);
    g_free(seen->methods);
    seen->methods = joined;

    if (g_strcmp0(method, "initialize") == 0) {
        static const gchar reply[] =
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":"
            "\"2025-06-18\",\"capabilities\":{},\"serverInfo\":"
            "{\"name\":\"fake\",\"version\":\"1\"}}}";

        soup_message_headers_replace(out, "Mcp-Session-Id", "s-42");
        soup_server_message_set_status(message, 200, NULL);
        soup_server_message_set_response(message, "application/json",
                                         SOUP_MEMORY_STATIC, reply,
                                         sizeof(reply) - 1);
        return;
    }

    if (g_strcmp0(method, "tools/list") == 0) {
        static const gchar reply[] =
            "event: message\n"
            "data: {\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":"
            "[{\"name\":\"ping\",\"description\":\"Answers pong.\","
            "\"inputSchema\":{\"type\":\"object\"}}]}}\n\n";

        soup_server_message_set_status(message, 200, NULL);
        soup_server_message_set_response(message, "text/event-stream",
                                         SOUP_MEMORY_STATIC, reply,
                                         sizeof(reply) - 1);
        return;
    }

    soup_server_message_set_status(message, 202, NULL);
}

typedef struct {
    ClawtConnectorPlan *plan;
    GSocketAddress     *address;
    GBytes             *input;
    gchar              *output;
    gint                status;
    gint                done;
} RelayRun;

/* The directory the bridge is given, for the test that sets one. */
static ClawtMcpDirectory *relay_directory = NULL;

/*
 * The relay is synchronous, so it runs here, off the thread whose loop
 * serves the fake server -- with a context of its own pushed before the
 * session is made, since a worker has no thread-default and the session
 * would otherwise bind to the loop the main thread is running.
 */
static gpointer
relay_thread(gpointer data)
{
    RelayRun *run = data;
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(SoupSession) session = NULL;
    g_autoptr(GInputStream) in = NULL;
    g_autoptr(GOutputStream) out = NULL;

    g_main_context_push_thread_default(context);

    session = soup_session_new_with_options("remote-connectable",
                                            run->address, NULL);
    in = g_memory_input_stream_new_from_bytes(run->input);
    out = g_memory_output_stream_new_resizable();

    run->status = clawt_connector_relay_run_http_on(run->plan, NULL, NULL,
                                                    relay_directory, session,
                                                    in, out);

    g_output_stream_write_all(out, "", 1, NULL, NULL, NULL);
    g_output_stream_close(out, NULL, NULL);
    run->output = g_memory_output_stream_steal_data(
        G_MEMORY_OUTPUT_STREAM(out));

    g_clear_object(&session);
    g_main_context_pop_thread_default(context);

    g_atomic_int_set(&run->done, 1);
    g_main_context_wakeup(NULL);

    return NULL;
}

static gboolean
relay_watchdog(gpointer data)
{
    g_error("the HTTP bridge did not finish within 20 seconds");
    return G_SOURCE_REMOVE;
}

/*
 * forward_one()'s class of bug, end to end: every successful reply from
 * every remote connector once arrived empty and was dropped, and only a
 * real server showed it.  The bridge runs against a streamable-HTTP
 * server on a unix socket, and the client must get both answers whole --
 * the JSON one and the SSE one -- with the credential on every request,
 * the session id carried back after initialize, and nothing written for
 * the notification.
 */
static void
test_the_http_bridge_relays_a_successful_reply(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-relay-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "mcp.sock", NULL);
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) lines = NULL;
    static const gchar requests[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n";
    ClawtConnectorPlan *plan = g_new0(ClawtConnectorPlan, 1);
    FakeMcpServer seen = { 0 };
    RelayRun run = { 0 };
    GThread *thread;
    guint watchdog;

    soup_server_add_handler(server, NULL, mcp_handler, &seen, NULL);
    g_assert_true(soup_server_listen(server, address, 0, &error));
    g_assert_no_error(error);

    plan->name = g_strdup("fake");
    plan->url = g_strdup("http://mcp.test/mcp");
    plan->header_name = g_strdup("Authorization");
    plan->header_value = g_strdup("Bearer tk-relay");

    run.plan = plan;
    run.address = address;
    run.input = g_bytes_new_static(requests, strlen(requests));

    thread = g_thread_new("relay", relay_thread, &run);
    watchdog = g_timeout_add_seconds(20, relay_watchdog, NULL);

    while (!g_atomic_int_get(&run.done))
        g_main_context_iteration(NULL, TRUE);

    g_thread_join(thread);
    g_source_remove(watchdog);

    g_assert_cmpint(run.status, ==, EXIT_SUCCESS);
    g_assert_cmpstr(seen.methods, ==,
                    "initialize notifications/initialized tools/list ");
    g_assert_cmpuint(seen.requests, ==, 3);
    g_assert_cmpuint(seen.with_credential, ==, 3);
    g_assert_cmpuint(seen.with_session, ==, 2);

    /* Two answers, whole, and nothing for the notification. */
    lines = g_strsplit(g_strchomp(run.output), "\n", -1);
    g_assert_cmpuint(g_strv_length(lines), ==, 2);
    g_assert_nonnull(strstr(lines[0], "\"id\":1"));
    g_assert_nonnull(strstr(lines[0], "\"serverInfo\""));
    g_assert_nonnull(strstr(lines[1], "\"id\":2"));
    g_assert_nonnull(strstr(lines[1], "\"ping\""));
    g_assert_null(strstr(run.output, "tk-relay"));

    soup_server_disconnect(server);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_bytes_unref(run.input);
    g_free(run.output);
    g_free(seen.methods);
    clawt_connector_plan_free(plan);
    clawt_test_remove_tree(dir);
}

/* The bridge over @requests against @handler at @url; what it wrote. */
static gchar *
relay_over(SoupServerCallback handler, gpointer data, const gchar *url,
           const gchar *requests)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-relay-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "mcp.sock", NULL);
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(ClawtConnectorPlan) plan = g_new0(ClawtConnectorPlan, 1);
    g_autoptr(GError) error = NULL;
    RelayRun run = { 0 };
    GThread *thread;
    guint watchdog;

    soup_server_add_handler(server, NULL, handler, data, NULL);
    g_assert_true(soup_server_listen(server, address, 0, &error));
    g_assert_no_error(error);

    plan->name = g_strdup("fake");
    plan->url = g_strdup(url);
    run.plan = plan;
    run.address = address;
    run.input = g_bytes_new(requests, strlen(requests));

    thread = g_thread_new("relay", relay_thread, &run);
    watchdog = g_timeout_add_seconds(20, relay_watchdog, NULL);

    while (!g_atomic_int_get(&run.done))
        g_main_context_iteration(NULL, TRUE);

    g_thread_join(thread);
    g_source_remove(watchdog);
    g_assert_cmpint(run.status, ==, EXIT_SUCCESS);

    soup_server_disconnect(server);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_bytes_unref(run.input);
    clawt_test_remove_tree(dir);

    return run.output;
}

typedef struct {
    GString *methods;
    guint    opened;      /* sessions given out */
    guint    current;     /* the one it knows, 0 for none */
    guint    max_opened;  /* how many it will give out */
} ForgetfulServer;

/* Knows a session until it has answered one tools/list in it. */
static void
forgetful_handler(SoupServer        *server,
                  SoupServerMessage *message,
                  const char        *path,
                  GHashTable        *query,
                  gpointer           user_data)
{
    ForgetfulServer *self = user_data;
    const gchar *sent = soup_message_headers_get_one(
        soup_server_message_get_request_headers(message), "Mcp-Session-Id");
    g_autoptr(GBytes) body = soup_message_body_flatten(
        soup_server_message_get_request_body(message));
    g_autofree gchar *text = g_strndup(g_bytes_get_data(body, NULL),
                                       g_bytes_get_size(body));
    g_autoptr(JsonNode) node = json_from_string(text, NULL);
    JsonObject *request = json_node_get_object(node);
    const gchar *method = json_object_get_string_member(request, "method");
    g_autofree gchar *known = g_strdup_printf("s-%u", self->current);
    g_autofree gchar *reply = NULL;
    guint status = 200;

    g_string_append_printf(self->methods, "%s ", method);

    if (g_strcmp0(method, "initialize") == 0) {
        /* the handshake opens a session, so it never carries an old one */
        g_assert_null(sent);

        if (self->opened == self->max_opened) {
            soup_server_message_set_status(message, 503, NULL);
            return;
        }

        self->current = ++self->opened;
        g_free(known);
        known = g_strdup_printf("s-%u", self->current);
        soup_message_headers_replace(
            soup_server_message_get_response_headers(message),
            "Mcp-Session-Id", known);
    } else if (self->current == 0 || g_strcmp0(sent, known) != 0) {
        status = 404;
    }

    if (!json_object_has_member(request, "id")) {
        soup_server_message_set_status(message, status == 200 ? 202 : status,
                                       NULL);
        return;
    }

    if (status == 404)
        reply = g_strdup("{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":"
                         "{\"code\":-32001,\"message\":"
                         "\"Session not found\"}}");
    else
        reply = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":%"
                                G_GINT64_FORMAT ",\"result\":{\"in\":%u}}",
                                json_object_get_int_member(request, "id"),
                                self->current);

    if (status == 200 && g_strcmp0(method, "tools/list") == 0)
        self->current = 0;

    soup_server_message_set_status(message, status, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_COPY, reply, strlen(reply));
}

/*
 * A server that restarted answers 404 to the session it no longer knows.
 * The client did its handshake once and will not do it again, so the
 * bridge does, and the request is answered in the new session; the client
 * sees one answer to each of its own requests and nothing else.  When no
 * new session is to be had, the request is still answered.
 */
static void
test_the_bridge_opens_a_new_session(void)
{
    static const gchar requests[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}\n";
    ForgetfulServer again = { NULL, 0, 0, 9 };
    ForgetfulServer never = { NULL, 0, 0, 1 };
    g_autofree gchar *output = NULL;
    g_autofree gchar *refused = NULL;
    g_auto(GStrv) lines = NULL;

    again.methods = g_string_new(NULL);
    output = relay_over(forgetful_handler, &again, "http://mcp.test/mcp",
                        requests);
    g_assert_cmpstr(again.methods->str, ==,
                    "initialize notifications/initialized tools/list "
                    "tools/list "
                    "initialize notifications/initialized tools/list ");
    g_assert_cmpstr(output, ==,
                    "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"in\":1}}\n"
                    "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"in\":1}}\n"
                    "{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"in\":2}}\n");

    never.methods = g_string_new(NULL);
    refused = relay_over(forgetful_handler, &never, "http://mcp.test/mcp",
                         requests);
    lines = g_strsplit(g_strchomp(refused), "\n", -1);
    g_assert_cmpuint(g_strv_length(lines), ==, 3);
    g_assert_nonnull(strstr(lines[2], "\"id\":3"));
    g_assert_nonnull(strstr(lines[2], "forgotten this session"));

    g_string_free(again.methods, TRUE);
    g_string_free(never.methods, TRUE);
}

/* What the server below answers with, the initialize aside. */
typedef struct {
    const gchar *type;
    const gchar *body;
    guint        length;    /* what it claims, 0 for an honest answer */
} OddAnswer;

/*
 * Answers `initialize` properly and everything else with @user_data's
 * answer.  One that claims more than it sends is written to the socket
 * by hand and hung up on: a body that broke off.
 */
static void
odd_handler(SoupServer        *server,
            SoupServerMessage *message,
            const char        *path,
            GHashTable        *query,
            gpointer           user_data)
{
    const OddAnswer *odd = user_data;
    g_autoptr(GBytes) body = soup_message_body_flatten(
        soup_server_message_get_request_body(message));
    g_autofree gchar *text = g_strndup(g_bytes_get_data(body, NULL),
                                       g_bytes_get_size(body));

    (void)server;
    (void)path;
    (void)query;

    if (strstr(text, "\"initialize\"") != NULL) {
        static const gchar hello[] =
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}";

        soup_server_message_set_status(message, 200, NULL);
        soup_server_message_set_response(message, "application/json",
                                         SOUP_MEMORY_STATIC, hello,
                                         strlen(hello));
        return;
    }

    /* the client's own answer to the server, which it cannot take */
    if (strstr(text, "\"method\"") == NULL) {
        soup_server_message_set_status(message, 500, NULL);
        return;
    }

    if (odd->length > 0) {
        g_autoptr(GIOStream) stream =
            soup_server_message_steal_connection(message);
        g_autofree gchar *raw = g_strdup_printf(
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
            "Content-Length: %u\r\n\r\n%s",
            odd->type, odd->length, odd->body);

        g_output_stream_write_all(g_io_stream_get_output_stream(stream),
                                  raw, strlen(raw), NULL, NULL, NULL);
        g_io_stream_close(stream, NULL, NULL);
        return;
    }

    soup_server_message_set_status(message, 200, NULL);
    soup_server_message_set_response(message, odd->type, SOUP_MEMORY_COPY,
                                     odd->body, strlen(odd->body));
}

#define ODD_HELLO \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"," \
    "\"params\":{}}\n"
#define ODD_CALL \
    "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\"," \
    "\"params\":{\"name\":\"look\",\"arguments\":{}}}\n"
#define ODD_PROGRESS \
    "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"," \
    "\"params\":{\"progress\":1}}\n\n"

/*
 * A tool call is answered exactly once, whatever came back for it: a
 * progress note is not an answer, nor is a blank body or half of one,
 * and an agent holding an unanswered call hangs on it for good.  Every
 * line the client is given is a whole message.
 */
static void
test_every_call_is_answered_once(void)
{
    static const gchar whole[] =
        "data: {\"jsonrpc\":\"2.0\",\"id\":7,\"result\":{\"in\":9}}\n\n";
    static const struct {
        OddAnswer    answer;
        const gchar *says;      /* in the answer the client gets */
    } cases[] = {
        { { "text/event-stream", ODD_PROGRESS, 0 }, "without" },
        { { "text/event-stream", ODD_PROGRESS, 4000 }, "broke off" },
        { { "text/event-stream",
            ODD_PROGRESS "data: {\"jsonrpc\":\"2.0\",\"id\":7,\"resu", 0 },
          "broke off" },
        { { "text/event-stream", "", 0 }, "without" },
        { { "application/json", "", 0 }, "without" },
        { { "application/json", " \n", 0 }, "without" },
        { { "application/json", "{\"jsonrpc\":\"2.0\",\"id\":7,\"res", 0 },
          "broke off" },
        { { "application/json", "{\"jsonrpc\":\"2.0\",\"id\":7,\"res", 900 },
          "broke off" },
        { { "application/json",
            "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-1,"
            "\"message\":\"closed on Sundays\"}}", 0 },
          "closed on Sundays" },
        /* and one that did answer is not answered again */
        { { "application/json",
            "{\n  \"jsonrpc\": \"2.0\",\n  \"id\": 7,\n"
            "  \"result\": {\"in\": 9}\n}\n", 0 }, "\"in\"" },
        { { "text/event-stream", whole, 4000 }, "\"in\"" },
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree gchar *output = relay_over(
            odd_handler, (gpointer)&cases[i].answer, "http://mcp.test/mcp",
            ODD_HELLO ODD_CALL);
        g_auto(GStrv) lines = g_strsplit(output, "\n", -1);
        guint answers = 0;
        guint n;

        for (n = 0; lines[n] != NULL; n++) {
            g_autoptr(JsonNode) node = NULL;
            JsonObject *object;

            if (*lines[n] == '\0')
                continue;

            node = json_from_string(lines[n], NULL);
            if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
                g_error("case %u: not a message: %s", (guint)i, lines[n]);

            object = json_node_get_object(node);
            if (json_object_has_member(object, "method") ||
                json_object_get_null_member(object, "id") ||
                json_object_get_int_member(object, "id") != 7)
                continue;

            answers++;
            if (strstr(lines[n], cases[i].says) == NULL)
                g_error("case %u: %s", (guint)i, lines[n]);
        }

        if (answers != 1)
            g_error("case %u: %u answers in: %s", (guint)i, answers, output);
    }
}

/*
 * The client's own answer to a question from the server is owed nothing,
 * even when it could not be delivered: an error under the server's id is
 * one the client never asked for.
 */
static void
test_an_answer_is_not_answered(void)
{
    OddAnswer odd = { "application/json", "", 0 };
    g_autofree gchar *output = relay_over(
        odd_handler, &odd, "http://mcp.test/mcp",
        ODD_HELLO "{\"jsonrpc\":\"2.0\",\"id\":\"s-1\",\"result\":{}}\n");

    g_assert_cmpstr(g_strchomp(output), ==,
                    "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
}

/* First page of a tool list, then nothing at all. */
static void
half_a_list_handler(SoupServer        *server,
                    SoupServerMessage *message,
                    const char        *path,
                    GHashTable        *query,
                    gpointer           user_data)
{
    static const gchar page[] =
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{\"tools\":["
        "{\"name\":\"a\",\"inputSchema\":{\"type\":\"object\"}}],"
        "\"nextCursor\":\"more\"}}";
    guint *asked = user_data;
    gboolean first = (*asked)++ == 0;

    (void)server;
    (void)path;
    (void)query;

    soup_server_message_set_status(message, 200, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_STATIC, page,
                                     first ? strlen(page) : 0);
}

/*
 * The relay asks for the further pages of a list itself, under ids the
 * client never saw.  When one fails it is the client's own request that
 * is answered.
 */
static void
test_a_lost_page_answers_the_clients_request(void)
{
    guint asked = 0;
    g_autofree gchar *output = NULL;
    g_autoptr(JsonNode) node = NULL;
    JsonObject *object;

    relay_directory = clawt_mcp_directory_new(
        "fake", CLAWT_TOOL_DIRECTORY_ALWAYS, FALSE, 1, 1);
    output = relay_over(half_a_list_handler, &asked, "http://mcp.test/mcp",
                        "{\"jsonrpc\":\"2.0\",\"id\":5,"
                        "\"method\":\"tools/list\"}\n");
    g_clear_object(&relay_directory);

    g_assert_cmpuint(asked, ==, 2);
    g_assert_null(strstr(output, "clawtilla-directory"));
    node = json_from_string(output, NULL);
    g_assert_nonnull(node);
    object = json_node_get_object(node);
    g_assert_cmpint(json_object_get_int_member(object, "id"), ==, 5);
    g_assert_true(json_object_has_member(object, "error"));
}

/*
 * A url that cannot be dialled is said to the client, which otherwise
 * waits on its initialize until it gives up.
 */
static void
test_an_undialable_url_still_answers(void)
{
    g_autofree gchar *output = relay_over(
        forgetful_handler, NULL, "mcp.example.com/mcp",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n");
    g_autoptr(JsonNode) node = json_from_string(output, NULL);

    g_assert_nonnull(node);
    g_assert_cmpint(json_object_get_int_member(json_node_get_object(node),
                                               "id"), ==, 1);
    g_assert_nonnull(strstr(json_object_get_string_member(
        json_object_get_object_member(json_node_get_object(node), "error"),
        "message"), "cannot be dialled"));
}

/* ── A conversation with the bridge ──────────────────────────────── */

/*
 * A client that holds its end open and reads as it goes, which the ones
 * above do not: what it says next depends on what it was told.
 */
typedef struct {
    RelayRun          run;
    SoupServer       *server;
    gchar            *dir;
    GThread          *thread;
    guint             watchdog;
    GOutputStream    *say;
    GDataInputStream *hear;
    GInputStream     *relay_in;
    GOutputStream    *relay_out;
    GPtrArray        *lines;
} Talk;

/* What the next conversation is had with; talk_start() takes them. */
static ClawtMcpRelayGate talk_gate = NULL;
static ClawtConnectorPlan talk_plan = { 0 };

static gpointer
talk_thread(gpointer data)
{
    Talk *talk = data;
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(SoupSession) session = NULL;

    g_main_context_push_thread_default(context);
    session = soup_session_new_with_options(
        "remote-connectable", talk->run.address, "max-conns-per-host", 8,
        "timeout", 0, NULL);
    talk->run.status = clawt_connector_relay_run_http_on(
        talk->run.plan, talk_gate, NULL, NULL, session, talk->relay_in,
        talk->relay_out);
    g_output_stream_close(talk->relay_out, NULL, NULL);
    g_clear_object(&session);
    g_main_context_pop_thread_default(context);

    g_atomic_int_set(&talk->run.done, 1);
    g_main_context_wakeup(NULL);

    return NULL;
}

static void
on_talk_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Talk *talk = user_data;
    gchar *line = g_data_input_stream_read_line_finish(
        G_DATA_INPUT_STREAM(source), result, NULL, NULL);

    if (line == NULL)
        return;

    g_ptr_array_add(talk->lines, line);
    g_data_input_stream_read_line_async(talk->hear, G_PRIORITY_DEFAULT, NULL,
                                        on_talk_line, talk);
}

/* @handler NULL for nobody listening at all. */
static void
talk_start(Talk *talk, SoupServerCallback handler, gpointer data,
           guint reply_ms)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GInputStream) from_relay = NULL;
    gint in[2];
    gint out[2];

    memset(talk, 0, sizeof *talk);
    talk->dir = g_dir_make_tmp("clawt-relay-XXXXXX", NULL);
    path = g_build_filename(talk->dir, "mcp.sock", NULL);
    talk->run.address = g_unix_socket_address_new(path);

    if (handler != NULL) {
        talk->server = soup_server_new(NULL, NULL);
        soup_server_add_handler(talk->server, NULL, handler, data, NULL);
        g_assert_true(soup_server_listen(talk->server, talk->run.address, 0,
                                         &error));
        g_assert_no_error(error);
    }

    talk->run.plan = g_new0(ClawtConnectorPlan, 1);
    talk->run.plan->name = g_strdup("fake");
    talk->run.plan->url = g_strdup("http://mcp.test/mcp");
    talk->run.plan->reply_timeout_ms = reply_ms;
    talk->run.plan->notice_timeout_ms = talk_plan.notice_timeout_ms;
    talk->run.plan->gone_timeout_ms = talk_plan.gone_timeout_ms;
    talk->run.plan->unauthorized = talk_plan.unauthorized;

    g_assert_true(g_unix_open_pipe(in, FD_CLOEXEC, NULL));
    g_assert_true(g_unix_open_pipe(out, FD_CLOEXEC, NULL));
    talk->relay_in = g_unix_input_stream_new(in[0], TRUE);
    talk->say = g_unix_output_stream_new(in[1], TRUE);
    talk->relay_out = g_unix_output_stream_new(out[1], TRUE);
    from_relay = g_unix_input_stream_new(out[0], TRUE);
    talk->hear = g_data_input_stream_new(from_relay);
    talk->lines = g_ptr_array_new_with_free_func(g_free);

    talk->thread = g_thread_new("relay", talk_thread, talk);
    talk->watchdog = g_timeout_add_seconds(20, relay_watchdog, NULL);
    g_data_input_stream_read_line_async(talk->hear, G_PRIORITY_DEFAULT, NULL,
                                        on_talk_line, talk);
}

static void
talk_say(Talk *talk, const gchar *text)
{
    g_assert_true(g_output_stream_write_all(talk->say, text, strlen(text),
                                            NULL, NULL, NULL));
}

/* The @n-th line the client was given, waited for. */
static const gchar *
talk_hear(Talk *talk, guint n)
{
    while (talk->lines->len < n)
        g_main_context_iteration(NULL, TRUE);

    return g_ptr_array_index(talk->lines, n - 1);
}

/* The client closes; every line it was ever given is in @talk->lines. */
static void
talk_close(Talk *talk)
{
    g_output_stream_close(talk->say, NULL, NULL);

    while (!g_atomic_int_get(&talk->run.done))
        g_main_context_iteration(NULL, TRUE);

    g_thread_join(talk->thread);
    g_assert_cmpint(talk->run.status, ==, EXIT_SUCCESS);

    if (talk->server != NULL)
        soup_server_disconnect(talk->server);

    while (g_main_context_iteration(NULL, FALSE))
        ;

    g_source_remove(talk->watchdog);
}

static void
talk_clear(Talk *talk)
{
    g_clear_object(&talk->server);
    g_clear_object(&talk->say);
    g_clear_object(&talk->hear);
    g_clear_object(&talk->relay_in);
    g_clear_object(&talk->relay_out);
    g_clear_object(&talk->run.address);
    g_ptr_array_unref(talk->lines);
    clawt_connector_plan_free(talk->run.plan);
    clawt_test_remove_tree(talk->dir);
    g_free(talk->dir);
}

typedef struct {
    SoupServerMessage *open;        /* the tools/call being answered */
    guint              calls;
    guint              cancels;
    gboolean           silent;      /* never says anything to a call */
    gboolean           forever;     /* never ends its stream */
} AskingServer;

static void
say_event(SoupServerMessage *message, const gchar *json)
{
    g_autofree gchar *event = g_strdup_printf("data: %s\n\n", json);

    soup_message_body_append(soup_server_message_get_response_body(message),
                             SOUP_MEMORY_COPY, event, strlen(event));
    soup_server_message_unpause(message);
}

/*
 * A server that asks its client something in the middle of a tool call,
 * and says no more until it has been told.
 */
static void
asking_handler(SoupServer        *server,
               SoupServerMessage *message,
               const char        *path,
               GHashTable        *query,
               gpointer           user_data)
{
    AskingServer *self = user_data;
    g_autoptr(GBytes) body = soup_message_body_flatten(
        soup_server_message_get_request_body(message));
    g_autofree gchar *text = g_strndup(g_bytes_get_data(body, NULL),
                                       g_bytes_get_size(body));
    static const gchar pong[] = "{\"jsonrpc\":\"2.0\",\"id\":8,\"result\":{}}";

    (void)server;
    (void)path;
    (void)query;

    soup_server_message_set_status(message, 202, NULL);

    if (strstr(text, "notifications/cancelled") != NULL) {
        self->cancels++;
        return;
    }

    if (strstr(text, "\"ping\"") != NULL) {
        soup_server_message_set_status(message, 200, NULL);
        soup_server_message_set_response(message, "application/json",
                                         SOUP_MEMORY_STATIC, pong,
                                         strlen(pong));
        return;
    }

    if (strstr(text, "tools/call") != NULL) {
        self->calls++;

        if (self->silent) {
            g_set_object(&self->open, message);
            soup_server_message_pause(message);
            return;
        }

        soup_server_message_set_status(message, 200, NULL);
        soup_message_headers_set_encoding(
            soup_server_message_get_response_headers(message),
            SOUP_ENCODING_CHUNKED);
        soup_message_headers_replace(
            soup_server_message_get_response_headers(message),
            "Content-Type", "text/event-stream");
        g_set_object(&self->open, message);
        say_event(message, "{\"jsonrpc\":\"2.0\",\"id\":\"ask-1\","
                           "\"method\":\"elicitation/create\","
                           "\"params\":{\"message\":\"Sure?\"}}");
        return;
    }

    /* The client's answer: the call can be finished. */
    if (strstr(text, "ask-1") != NULL && self->open != NULL) {
        say_event(self->open, "{\"jsonrpc\":\"2.0\",\"id\":7,"
                              "\"result\":{\"in\":9}}");

        if (!self->forever)
            soup_message_body_complete(
                soup_server_message_get_response_body(self->open));
    }
}

/*
 * A server may ask its client something before it answers, and the
 * client's reply has to reach it while the answer is still open.  So does
 * anything else the client says.  Sent one request at a time, all of it
 * waited behind the answer that was waiting for it.  The stream is one
 * the server never ends, and that holds nothing up either.
 */
static void
test_the_bridge_answers_a_server_that_asks(void)
{
    AskingServer asking = { 0 };
    Talk talk;

    asking.forever = TRUE;
    talk_start(&talk, asking_handler, &asking, 0);
    talk_say(&talk, ODD_CALL);
    g_assert_nonnull(strstr(talk_hear(&talk, 1), "elicitation/create"));

    /* with the call still open */
    talk_say(&talk, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"ping\"}\n");
    g_assert_nonnull(strstr(talk_hear(&talk, 2), "\"id\":8"));

    talk_say(&talk, "{\"jsonrpc\":\"2.0\",\"id\":\"ask-1\","
                    "\"result\":{\"action\":\"accept\"}}\n");
    g_assert_nonnull(strstr(talk_hear(&talk, 3), "\"in\":9"));

    talk_close(&talk);
    g_assert_cmpuint(talk.lines->len, ==, 3);
    g_assert_cmpuint(asking.calls, ==, 1);
    g_clear_object(&asking.open);
    talk_clear(&talk);
}

/*
 * A call the server took and said nothing about may have been done, and
 * the agent is told that: "could not reach" is an invitation to ask for it
 * again.  A server nobody reached is still said to be that.
 */
static void
test_a_slow_answer_is_not_a_missing_server(void)
{
    AskingServer asking = { 0 };
    Talk talk;

    asking.silent = TRUE;
    talk_start(&talk, asking_handler, &asking, 300);
    talk_say(&talk, ODD_CALL);
    g_assert_nonnull(strstr(talk_hear(&talk, 1), "\"id\":7"));
    g_assert_nonnull(strstr(talk_hear(&talk, 1), "is not known"));
    g_assert_null(strstr(talk_hear(&talk, 1), "could not reach"));
    talk_close(&talk);
    g_assert_cmpuint(talk.lines->len, ==, 1);
    g_assert_cmpuint(asking.calls, ==, 1);
    g_clear_object(&asking.open);
    talk_clear(&talk);

    talk_start(&talk, NULL, NULL, 300);
    talk_say(&talk, ODD_CALL);
    g_assert_nonnull(strstr(talk_hear(&talk, 1), "could not reach"));
    talk_close(&talk);
    talk_clear(&talk);
}

/*
 * A call the client has cancelled is let go: the server is told while it
 * is still working, nothing is written for it, and the relay does not wait
 * for an answer nobody will read.
 */
static void
test_a_cancelled_call_is_let_go(void)
{
    AskingServer asking = { 0 };
    Talk talk;

    asking.silent = TRUE;
    talk_start(&talk, asking_handler, &asking, 0);
    talk_say(&talk, ODD_CALL);

    while (asking.calls == 0)
        g_main_context_iteration(NULL, TRUE);

    talk_say(&talk, "{\"jsonrpc\":\"2.0\","
                    "\"method\":\"notifications/cancelled\","
                    "\"params\":{\"requestId\":7}}\n");
    talk_close(&talk);
    g_assert_cmpuint(asking.cancels, ==, 1);
    g_assert_cmpuint(talk.lines->len, ==, 0);
    g_clear_object(&asking.open);
    talk_clear(&talk);
}

/* A person who has not made up their mind about `slow` yet. */
static gint gate_asked = 0;
static gint gate_open = 0;

/*
 * As the relay's own does, it waits with the loop turning -- which is what
 * makes everything the client says meanwhile arrive in the middle of it.
 */
static gboolean
undecided_gate(const gchar *tool, JsonObject *arguments, gchar **refusal,
               gpointer user_data)
{
    (void)arguments;
    (void)user_data;
    *refusal = NULL;

    if (g_strcmp0(tool, "slow") != 0)
        return TRUE;

    g_atomic_int_set(&gate_asked, 1);

    while (!g_atomic_int_get(&gate_open) &&
           !g_cancellable_is_cancelled(g_cancellable_get_current())) {
        g_main_context_iteration(g_main_context_get_thread_default(), FALSE);
        g_usleep(1000);
    }

    return TRUE;
}

/* What the server below was sent, and what it is holding back. */
typedef struct {
    GPtrArray         *heard;
    SoupServerMessage *held;
    SoupServerMessage *opening;
    guint              opened;
    gboolean           deaf_to_initialized;
} NotingServer;

static void
noting_init(NotingServer *self)
{
    memset(self, 0, sizeof *self);
    self->heard = g_ptr_array_new_with_free_func(g_free);
}

static void
noting_clear(NotingServer *self)
{
    g_ptr_array_unref(self->heard);
    g_clear_object(&self->held);
    g_clear_object(&self->opening);
}

/* How many of the messages sent to @self hold @text. */
static guint
noting_count(NotingServer *self, const gchar *text)
{
    guint n = 0;
    guint i;

    for (i = 0; i < self->heard->len; i++)
        n += strstr(g_ptr_array_index(self->heard, i), text) != NULL;

    return n;
}

static void
noting_wait(NotingServer *self, const gchar *text)
{
    while (noting_count(self, text) == 0)
        g_main_context_iteration(NULL, TRUE);
}

static void
noting_answer(SoupServerMessage *message, const gchar *session,
              const gchar *reply)
{
    if (session != NULL)
        soup_message_headers_replace(
            soup_server_message_get_response_headers(message),
            "Mcp-Session-Id", session);

    soup_server_message_set_status(message, 200, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_COPY, reply, strlen(reply));
}

/*
 * Writes down what it is sent, the session first.  A call is answered by
 * its name: `late` when the test says so, `lost` by forgetting the session
 * it came in, `batch` with several messages at once, `never` not at all.
 */
static void
noting_handler(SoupServer        *server,
               SoupServerMessage *message,
               const char        *path,
               GHashTable        *query,
               gpointer           user_data)
{
    NotingServer *self = user_data;
    g_autoptr(GBytes) body = soup_message_body_flatten(
        soup_server_message_get_request_body(message));
    g_autofree gchar *text = g_strndup(g_bytes_get_data(body, NULL),
                                       g_bytes_get_size(body));
    const gchar *session = soup_message_headers_get_one(
        soup_server_message_get_request_headers(message), "Mcp-Session-Id");
    g_autofree gchar *id = clawt_mcp_relay_request_id(text);
    g_autofree gchar *reply = NULL;

    (void)server;
    (void)path;
    (void)query;

    g_ptr_array_add(self->heard, g_strdup_printf(
        "[%s] %s", session != NULL ? session : "-", text));

    if (strstr(text, "\"initialize\"") != NULL) {
        self->opened++;

        /* The second waits for the test, with no session meanwhile. */
        if (self->opened > 1) {
            g_set_object(&self->opening, message);
            soup_server_message_pause(message);
            return;
        }
    }

    if (id == NULL) {
        soup_server_message_set_status(message, 202, NULL);

        if (self->deaf_to_initialized && strstr(text, "initialized") != NULL) {
            g_set_object(&self->held, message);
            soup_server_message_pause(message);
        }

        return;
    }

    if (strstr(text, "\"late\"") != NULL || strstr(text, "\"never\"") != NULL) {
        g_set_object(&self->held, message);
        soup_server_message_pause(message);
        return;
    }

    if (strstr(text, "\"locked\"") != NULL) {
        soup_server_message_set_status(message, 401, NULL);
        return;
    }

    if (strstr(text, "\"lost\"") != NULL && g_strcmp0(session, "s-1") == 0) {
        soup_server_message_set_status(message, 404, NULL);
        return;
    }

    if (strstr(text, "\"batch\"") != NULL)
        reply = g_strdup_printf(
            "[{\"jsonrpc\":\"2.0\",\"id\":99,\"result\":{\"nobody\":1}},"
            "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"},"
            "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"mine\":1}}]", id);
    else
        reply = g_strdup_printf(
            "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"ok\":1}}", id);

    noting_answer(message, self->opened > 0 ? "s-1" : NULL, reply);
}

#define CALL(id, tool) \
    "{\"jsonrpc\":\"2.0\",\"id\":" id ",\"method\":\"tools/call\"," \
    "\"params\":{\"name\":\"" tool "\",\"arguments\":{}}}\n"
#define INITIALIZE \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"," \
    "\"params\":{\"capabilities\":{}}}\n"
#define INITIALIZED \
    "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"

static void
undecided_start(Talk *talk, NotingServer *server)
{
    g_atomic_int_set(&gate_asked, 0);
    g_atomic_int_set(&gate_open, 0);
    noting_init(server);
    talk_gate = undecided_gate;
    talk_start(talk, noting_handler, server, 0);
    talk_say(talk, CALL("5", "slow"));

    while (!g_atomic_int_get(&gate_asked))
        g_usleep(1000);
}

/*
 * Withdrawn while a person was being asked about it: whatever they then
 * say it does not run, and the server is not told of a cancellation of
 * something it never saw.
 */
static void
test_a_call_cancelled_at_the_gate_is_not_made(void)
{
    NotingServer server;
    Talk talk;

    undecided_start(&talk, &server);
    talk_say(&talk, CALL("6", "queued"));
    talk_say(&talk, "{\"jsonrpc\":\"2.0\","
                    "\"method\":\"notifications/cancelled\","
                    "\"params\":{\"requestId\":5}}\n"
                    "{\"jsonrpc\":\"2.0\","
                    "\"method\":\"notifications/cancelled\","
                    "\"params\":{\"requestId\":6}}\n"
                    "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/x\"}\n");
    /* which goes past them, so they have been read */
    noting_wait(&server, "notifications/x");
    g_atomic_int_set(&gate_open, 1);

    talk_say(&talk, CALL("7", "after"));
    g_assert_nonnull(strstr(talk_hear(&talk, 1), "\"id\":7"));
    talk_close(&talk);
    talk_gate = NULL;

    g_assert_cmpuint(talk.lines->len, ==, 1);
    g_assert_cmpuint(noting_count(&server, "\"slow\""), ==, 0);
    g_assert_cmpuint(noting_count(&server, "\"queued\""), ==, 0);
    g_assert_cmpuint(noting_count(&server, "cancelled"), ==, 0);
    noting_clear(&server);
    talk_clear(&talk);
}

static gboolean
open_the_gate(gpointer user_data)
{
    (void)user_data;
    g_atomic_int_set(&gate_open, 1);

    return G_SOURCE_REMOVE;
}

/*
 * Approved after the client had gone: nobody is there for the answer, and
 * by then the agent has been told something else.  It is not made, nor is
 * what was waiting behind it, and the relay ends.
 */
static void
test_a_call_approved_too_late_is_not_made(void)
{
    NotingServer server;
    Talk talk;
    guint i;

    undecided_start(&talk, &server);
    talk_say(&talk, CALL("6", "queued"));
    g_timeout_add(3600, open_the_gate, NULL);
    talk_close(&talk);
    talk_gate = NULL;

    g_assert_cmpuint(server.heard->len, ==, 0);
    g_assert_cmpuint(talk.lines->len, ==, 2);

    for (i = 0; i < 2; i++)
        g_assert_nonnull(strstr(g_ptr_array_index(talk.lines, i), "error"));

    noting_clear(&server);
    talk_clear(&talk);
}

/*
 * A server that never answers a notification, which needs no answer.  It
 * is given a moment and not the hour a job may take, since the client's
 * whole conversation waits behind that one.
 */
static void
test_an_unanswered_notification_holds_nothing_up(void)
{
    NotingServer server;
    Talk talk;

    noting_init(&server);
    server.deaf_to_initialized = TRUE;
    talk_start(&talk, noting_handler, &server, 0);
    talk_say(&talk, INITIALIZE INITIALIZED CALL("2", "after"));
    g_assert_nonnull(strstr(talk_hear(&talk, 2), "\"id\":2"));
    talk_close(&talk);

    /* and the server had it first */
    g_assert_nonnull(strstr(g_ptr_array_index(server.heard, 1),
                            "initialized"));
    g_assert_cmpuint(talk.lines->len, ==, 2);
    noting_clear(&server);
    talk_clear(&talk);
}

/*
 * An answer from the old session, arriving while the next is being opened
 * and repeating the id it was given: the dead session stays dead.
 */
static void
test_a_late_answer_brings_no_session_back(void)
{
    NotingServer server;
    Talk talk;

    noting_init(&server);
    talk_start(&talk, noting_handler, &server, 0);
    talk_say(&talk, INITIALIZE INITIALIZED CALL("2", "late"));
    noting_wait(&server, "\"late\"");
    talk_say(&talk, CALL("3", "lost"));

    while (server.opening == NULL)
        g_main_context_iteration(NULL, TRUE);

    noting_answer(server.held, "s-1",
                  "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{}}");
    soup_server_message_unpause(server.held);
    g_assert_nonnull(strstr(talk_hear(&talk, 2), "\"id\":2"));

    noting_answer(server.opening, "s-2",
                  "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}");
    soup_server_message_unpause(server.opening);
    g_assert_nonnull(strstr(talk_hear(&talk, 3), "\"id\":3"));
    talk_close(&talk);

    g_assert_cmpuint(noting_count(&server, "[s-2] {\"jsonrpc\":\"2.0\",\"id\":3"),
                     ==, 1);
    g_assert_cmpuint(server.opened, ==, 2);
    noting_clear(&server);
    talk_clear(&talk);
}

/* Nobody decides at all: the wait for them ends, and the relay with it. */
static void
test_an_approval_nobody_gives_is_given_up(void)
{
    NotingServer server;
    Talk talk;

    talk_plan.gone_timeout_ms = 300;
    undecided_start(&talk, &server);
    talk_plan.gone_timeout_ms = 0;
    talk_close(&talk);
    talk_gate = NULL;

    g_assert_cmpuint(server.heard->len, ==, 0);
    g_assert_cmpuint(talk.lines->len, ==, 1);
    g_assert_nonnull(strstr(talk_hear(&talk, 1), "error"));
    noting_clear(&server);
    talk_clear(&talk);
}

/* The reason a call ended is the one that ended it. */
static void
test_a_client_that_closed_is_said_to_have(void)
{
    NotingServer server;
    Talk talk;

    noting_init(&server);
    talk_plan.gone_timeout_ms = 1000;
    talk_start(&talk, noting_handler, &server, 0);
    talk_plan.gone_timeout_ms = 0;
    talk_say(&talk, CALL("4", "never"));
    noting_wait(&server, "\"never\"");
    talk_close(&talk);

    g_assert_cmpuint(talk.lines->len, ==, 1);
    g_assert_nonnull(strstr(talk_hear(&talk, 1),
                            "1 seconds after the client closed"));
    g_assert_null(strstr(talk_hear(&talk, 1), "3600"));
    noting_clear(&server);
    talk_clear(&talk);
}

/*
 * Several messages in one: each is judged, and the client is not given an
 * answer to something it did not ask.
 */
static void
test_a_batched_answer_is_taken_apart(void)
{
    NotingServer server;
    Talk talk;

    noting_init(&server);
    talk_gate = undecided_gate;
    talk_start(&talk, noting_handler, &server, 0);
    talk_say(&talk, CALL("9", "batch"));
    g_assert_nonnull(strstr(talk_hear(&talk, 1), "notifications/progress"));
    g_assert_nonnull(strstr(talk_hear(&talk, 2), "\"mine\":1"));
    g_assert_cmpint(talk_hear(&talk, 2)[0], ==, '{');
    talk_close(&talk);
    talk_gate = NULL;
    g_assert_cmpuint(talk.lines->len, ==, 2);
    noting_clear(&server);
    talk_clear(&talk);
}

static gint refusals = 0;

/* Turns the loop, as telling the daemon does. */
static void
slow_to_hear(const gchar *name, const gchar *challenge, gboolean sent,
             gpointer user_data)
{
    gint64 until = g_get_monotonic_time() + 100 * G_TIME_SPAN_MILLISECOND;

    (void)name;
    (void)challenge;
    (void)sent;
    (void)user_data;
    g_atomic_int_inc(&refusals);

    while (g_get_monotonic_time() < until) {
        g_main_context_iteration(g_main_context_get_thread_default(), FALSE);
        g_usleep(1000);
    }
}

/*
 * The daemon is told of a 401 with the request it was for over and done:
 * the client closes, or its next request is refused, while it listens.
 */
static void
test_a_refusal_is_told_when_it_is_over(void)
{
    NotingServer server;
    Talk talk;

    noting_init(&server);
    talk_plan.unauthorized = slow_to_hear;
    talk_plan.gone_timeout_ms = 20;
    talk_start(&talk, noting_handler, &server, 0);
    talk_plan.unauthorized = NULL;
    talk_plan.gone_timeout_ms = 0;
    talk_say(&talk, CALL("1", "locked") CALL("2", "locked"));
    noting_wait(&server, "\"id\":2");
    (void)talk_hear(&talk, 1);
    talk_close(&talk);

    g_assert_cmpuint(talk.lines->len, ==, 2);
    g_assert_cmpint(g_atomic_int_get(&refusals), >=, 1);
    noting_clear(&server);
    talk_clear(&talk);
}

/* ── The registry import, over a socket ──────────────────────────── */

typedef struct {
    guint    status;
    gboolean endless;     /* every page names the same next one */
    guint    pages;
    gboolean done;
    GError  *error;
} FakeRegistry;

static void
registry_handler(SoupServer        *server,
                 SoupServerMessage *message,
                 const char        *path,
                 GHashTable        *query,
                 gpointer           user_data)
{
    FakeRegistry *self = user_data;
    g_autofree gchar *body = NULL;

    self->pages++;
    g_assert_cmpuint(self->pages, <, 10);

    body = g_strdup_printf(
        "{\"servers\":[{\"name\":\"com.example/s%u\","
        "\"description\":\"One.\",\"version\":\"1\",\"remotes\":"
        "[{\"type\":\"streamable-http\","
        "\"url\":\"https://s%u.example.com/mcp\"}]}]%s}",
        self->pages, self->pages,
        self->endless ? ",\"metadata\":{\"nextCursor\":\"again\"}" : "");
    soup_server_message_set_status(message, self->status, NULL);
    soup_server_message_set_response(message, "application/json",
                                     SOUP_MEMORY_COPY, body, strlen(body));
}

static void
on_registry_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    FakeRegistry *self = user_data;

    clawt_connector_registry_refresh_finish(result, NULL, &self->error);
    self->done = TRUE;
}

/* Imports from @self over the cache at @cache. */
static void
import_from(FakeRegistry *self, const gchar *dir, const gchar *cache)
{
    g_autofree gchar *path = g_build_filename(dir, "registry.sock", NULL);
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(SoupSession) session = NULL;
    g_autoptr(GError) error = NULL;
    guint watchdog;

    soup_server_add_handler(server, NULL, registry_handler, self, NULL);
    g_assert_true(soup_server_listen(server, address, 0, &error));
    g_assert_no_error(error);
    session = soup_session_new_with_options("remote-connectable", address,
                                            NULL);
    clawt_connector_registry_set_session(session);
    watchdog = g_timeout_add_seconds(20, relay_watchdog, NULL);

    clawt_connector_registry_refresh_async("http://registry.test", cache,
                                           NULL, on_registry_done, self);
    while (!self->done)
        g_main_context_iteration(NULL, TRUE);

    g_source_remove(watchdog);
    clawt_connector_registry_set_session(NULL);
    soup_server_disconnect(server);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_unlink(path);
}

/*
 * An import that fails says so and leaves the cache as it was: a failure
 * status whose body happens to be a page is not a page, and a list whose
 * next page is one already read is not followed for ever.
 */
static void
test_a_registry_that_misbehaves_is_a_failure(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-registry-XXXXXX", NULL);
    g_autofree gchar *cache = g_build_filename(dir, "registry.json", NULL);
    FakeRegistry good = { 200, FALSE, 0, FALSE, NULL };
    FakeRegistry failing = { 500, FALSE, 0, FALSE, NULL };
    FakeRegistry endless = { 200, TRUE, 0, FALSE, NULL };
    g_autoptr(GPtrArray) kept = NULL;

    import_from(&good, dir, cache);
    g_assert_no_error(good.error);

    import_from(&failing, dir, cache);
    g_assert_error(failing.error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
    g_assert_nonnull(strstr(failing.error->message, "500"));

    import_from(&endless, dir, cache);
    g_assert_error(endless.error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_assert_cmpuint(endless.pages, ==, 2);

    kept = clawt_connector_registry_cache_load(cache, NULL);
    g_assert_cmpuint(kept->len, ==, 1);

    g_clear_error(&failing.error);
    g_clear_error(&endless.error);
    clawt_test_remove_tree(dir);
}

typedef struct {
    FakeMcpServer mcp;
    GString      *credentials;   /* each request's, one a line */
    gchar        *path;          /* the credential file */
    gchar        *server;        /* who it is for */
} RenewingServer;

/*
 * Answers as mcp_handler() does, and after each request changes what the
 * daemon keeps: renewed, then moved to another server, then gone.
 */
static void
renewing_handler(SoupServer        *server,
                 SoupServerMessage *message,
                 const char        *path,
                 GHashTable        *query,
                 gpointer           user_data)
{
    RenewingServer *seen = user_data;
    const gchar *sent = soup_message_headers_get_one(
        soup_server_message_get_request_headers(message), "Authorization");
    ClawtOauthToken token = { 0 };
    g_autoptr(GError) error = NULL;

    g_string_append_printf(seen->credentials, "%s\n",
                           sent != NULL ? sent : "none");
    mcp_handler(server, message, path, query, &seen->mcp);

    if (seen->mcp.requests == 1) {
        token.access_token = (gchar *)"tk-renewed";
        token.server = seen->server;
    } else {
        token.access_token = (gchar *)"tk-elsewhere";
        token.server = (gchar *)"remote url=https://other.example instance=";
    }

    clawt_oauth_token_save(&token, seen->path, &error);
    g_assert_no_error(error);
}

/*
 * A relay lives as long as its agent and a credential does not.  Read
 * once at the start, a renewed token was never sent -- every call a 401
 * until the agent restarted -- and a withdrawn one went on being sent.
 */
static void
test_the_bridge_reads_its_credential_each_time(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-relay-XXXXXX", NULL);
    g_autofree gchar *sock = g_build_filename(dir, "mcp.sock", NULL);
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *token_dir = NULL;
    g_autoptr(SoupServer) server = soup_server_new(NULL, NULL);
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(sock);
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    g_autoptr(GError) error = NULL;
    static const gchar requests[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{}}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n";
    ClawtOauthToken token = { 0 };
    RenewingServer seen = { { 0 }, NULL, NULL, NULL };
    RelayRun run = { 0 };
    GThread *thread;
    guint watchdog;

    yaml = g_strdup_printf(
        "secrets:\n  dir: \"%s/secrets\"\n"
        "connectors:\n  dir: \"%s/connectors.d\"\n"
        "integrations:\n"
        "  - name: fake\n"
        "    type: connector\n"
        "    provider: remote\n"
        "    url: http://127.0.0.1/mcp\n", dir, dir);
    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);
    binding = clawt_integration_binding_for_instance(
        clawt_config_get_integration(config, "fake"),
        clawt_integration_find("connector"), NULL);

    seen.credentials = g_string_new(NULL);
    seen.server = clawt_connector_server_id(binding);
    {
        g_autofree gchar *secrets = g_build_filename(dir, "secrets", NULL);

        token_dir = clawt_connector_token_dir(secrets, "fake");
        seen.path = clawt_connector_token_path(secrets, "fake");
    }
    g_assert_cmpint(g_mkdir_with_parents(token_dir, 0700), ==, 0);
    token.access_token = (gchar *)"tk-first";
    token.server = seen.server;
    g_assert_true(clawt_oauth_token_save(&token, seen.path, &error));
    g_assert_no_error(error);

    plan = clawt_connector_plan_for_name(config, "fake", NULL, &error);
    g_assert_no_error(error);

    soup_server_add_handler(server, NULL, renewing_handler, &seen, NULL);
    g_assert_true(soup_server_listen(server, address, 0, &error));
    g_assert_no_error(error);

    run.plan = plan;
    run.address = address;
    run.input = g_bytes_new_static(requests, strlen(requests));
    thread = g_thread_new("relay", relay_thread, &run);
    watchdog = g_timeout_add_seconds(20, relay_watchdog, NULL);

    while (!g_atomic_int_get(&run.done))
        g_main_context_iteration(NULL, TRUE);

    g_thread_join(thread);
    g_source_remove(watchdog);

    g_assert_cmpstr(seen.credentials->str, ==,
                    "Bearer tk-first\nBearer tk-renewed\nnone\n");

    soup_server_disconnect(server);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_bytes_unref(run.input);
    g_free(run.output);
    g_free(seen.mcp.methods);
    g_free(seen.path);
    g_free(seen.server);
    g_string_free(seen.credentials, TRUE);
    clawt_test_remove_tree(dir);
}

/*
 * A request the server never answered is answered by the relay, in the
 * shape the client reads: a failed tool result for a call, a JSON-RPC
 * error otherwise, the request's own id either way -- and nothing for a
 * notification.
 */
static void
test_an_unreachable_server_still_answers_the_request(void)
{
    g_autofree gchar *call = clawt_connector_relay_failure_reply(
        "{\"jsonrpc\":\"2.0\",\"id\":\"c-1\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"ping\"}}", "refused by the gate");
    g_autofree gchar *list = clawt_connector_relay_failure_reply(
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/list\"}",
        "unreachable");
    g_autofree gchar *note = clawt_connector_relay_failure_reply(
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
        "unreachable");
    g_autofree gchar *junk = clawt_connector_relay_failure_reply(
        "not json", "unreachable");

    g_assert_nonnull(call);
    g_assert_nonnull(strstr(call, "\"id\":\"c-1\""));
    g_assert_nonnull(strstr(call, "\"isError\":true"));
    g_assert_nonnull(strstr(call, "refused by the gate"));
    g_assert_null(strstr(call, "\"error\""));

    g_assert_nonnull(list);
    g_assert_nonnull(strstr(list, "\"id\":4"));
    g_assert_nonnull(strstr(list, "\"error\""));
    g_assert_nonnull(strstr(list, "unreachable"));

    g_assert_null(note);
    g_assert_null(junk);
}

/* ── What reaches the tool server ────────────────────────────────── */

typedef struct {
    gchar       *dir;
    ClawtConfig *config;
    GPtrArray   *catalog;
} Fixture;

static ClawtIntegrationBinding *
build_binding(Fixture *fixture, const gchar *body, const gchar *overlay,
              const ClawtConnectorInfo **out_info)
{
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *overlay_dir = NULL;
    g_autoptr(GError) error = NULL;
    ClawtIntegrationConfig *instance;

    fixture->dir = g_dir_make_tmp("clawt-plan-XXXXXX", NULL);

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "integrations:\n"
        "  - name: acct\n"
        "    type: connector\n"
        "%s",
        fixture->dir, body);

    fixture->config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    overlay_dir = write_overlay(overlay);
    fixture->catalog = clawt_connector_catalog_load(overlay_dir, NULL);
    clawt_test_remove_tree(overlay_dir);

    instance = clawt_config_get_integration(fixture->config, "acct");
    g_assert_nonnull(instance);

    *out_info = clawt_connector_catalog_find(fixture->catalog, "acme");
    g_assert_nonnull(*out_info);

    return clawt_integration_binding_for_instance(
        instance, clawt_integration_find("connector"), NULL);
}

static void
fixture_teardown(Fixture *fixture)
{
    g_clear_pointer(&fixture->catalog, g_ptr_array_unref);
    g_clear_object(&fixture->config);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
}

static gboolean
argv_contains(GStrv argv, const gchar *needle)
{
    gsize i;

    if (argv == NULL)
        return FALSE;

    for (i = 0; argv[i] != NULL; i++) {
        if (strstr(argv[i], needle) != NULL)
            return TRUE;
    }

    return FALSE;
}

/*
 * The test this file exists for.
 *
 * The credential must reach the server's environment and must not reach
 * its command line, because an argv is world-readable in the process
 * table and an environment is not.
 */
static void
test_the_credential_goes_in_the_environment_not_the_argv(void)
{
    Fixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    g_autoptr(GError) error = NULL;

    binding = build_binding(&fixture,
                            "    provider: acme\n",
                            "connectors:\n"
                            "  - id: acme\n"
                            "    name: Acme\n"
                            "    category: Testing\n"
                            "    auth: api_key\n"
                            "    server_command: acme-mcp\n"
                            "    server_args: [stdio]\n"
                            "    placement: env\n"
                            "    credential_name: ACME_KEY\n",
                            &info);

    plan = clawt_connector_plan_new(info, binding, "sup3rsecret", &error);

    g_assert_no_error(error);
    g_assert_nonnull(plan);

    /* The server the catalogue named. */
    g_assert_cmpstr(plan->argv[0], ==, "acme-mcp");
    g_assert_cmpstr(plan->argv[1], ==, "stdio");

    /* The credential, where it belongs. */
    g_assert_nonnull(plan->envp);
    g_assert_cmpstr(plan->envp[0], ==, "ACME_KEY=sup3rsecret");

    /* And nowhere it does not. */
    g_assert_false(argv_contains(plan->argv, "sup3rsecret"));
    g_assert_null(plan->header_value);

    fixture_teardown(&fixture);
}

static void
test_a_header_connector_puts_it_in_a_header(void)
{
    Fixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    g_autoptr(GError) error = NULL;

    binding = build_binding(&fixture,
                            "    provider: acme\n",
                            "connectors:\n"
                            "  - id: acme\n"
                            "    name: Acme\n"
                            "    category: Testing\n"
                            "    auth: api_key\n"
                            "    server_url: https://acme.test/mcp\n"
                            "    placement: header\n"
                            "    credential_name: Authorization\n"
                            "    credential_format: \"Bearer %s\"\n",
                            &info);

    plan = clawt_connector_plan_new(info, binding, "sup3rsecret", &error);

    g_assert_no_error(error);
    g_assert_cmpstr(plan->url, ==, "https://acme.test/mcp");
    g_assert_cmpstr(plan->header_name, ==, "Authorization");
    g_assert_cmpstr(plan->header_value, ==, "Bearer sup3rsecret");
    g_assert_null(plan->argv);
    g_assert_null(plan->envp);

    fixture_teardown(&fixture);
}

/* Somebody who wrote a command into their own config meant it. */
static void
test_the_integration_overrides_the_catalogue(void)
{
    Fixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    g_autoptr(GError) error = NULL;

    binding = build_binding(&fixture,
                            "    provider: acme\n"
                            "    command: /opt/my-fork/acme-mcp\n"
                            "    credential_name: MY_KEY\n",
                            "connectors:\n"
                            "  - id: acme\n"
                            "    name: Acme\n"
                            "    category: Testing\n"
                            "    auth: api_key\n"
                            "    server_command: acme-mcp\n"
                            "    placement: env\n"
                            "    credential_name: ACME_KEY\n",
                            &info);

    plan = clawt_connector_plan_new(info, binding, "k", &error);

    g_assert_no_error(error);
    g_assert_cmpstr(plan->argv[0], ==, "/opt/my-fork/acme-mcp");
    g_assert_cmpstr(plan->envp[0], ==, "MY_KEY=k");

    fixture_teardown(&fixture);
}

/*
 * No list means every tool; an empty list would mean none.  Getting this
 * backwards hands the agent an empty tool list, which looks exactly like
 * a server that failed to start.
 */
static void
test_no_tool_list_is_not_an_empty_tool_list(void)
{
    Fixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    const gchar *overlay =
        "connectors:\n"
        "  - id: acme\n"
        "    name: Acme\n"
        "    category: Testing\n"
        "    auth: api_key\n"
        "    server_command: acme-mcp\n"
        "    placement: env\n"
        "    credential_name: ACME_KEY\n";

    binding = build_binding(&fixture, "    provider: acme\n", overlay, &info);

    plan = clawt_connector_plan_new(info, binding, "k", NULL);

    /* NULL here is read by the relay as "do not filter at all". */
    g_assert_null(plan->permitted);

    fixture_teardown(&fixture);
}

static void
test_a_tool_list_is_carried_through(void)
{
    Fixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;

    binding = build_binding(&fixture,
                            "    provider: acme\n"
                            "    tools: [read_thing]\n",
                            "connectors:\n"
                            "  - id: acme\n"
                            "    name: Acme\n"
                            "    category: Testing\n"
                            "    auth: api_key\n"
                            "    server_command: acme-mcp\n"
                            "    placement: env\n"
                            "    credential_name: ACME_KEY\n",
                            &info);

    plan = clawt_connector_plan_new(info, binding, "k", NULL);

    g_assert_nonnull(plan->permitted);
    g_assert_cmpstr(plan->permitted[0], ==, "read_thing");
    g_assert_null(plan->permitted[1]);

    fixture_teardown(&fixture);
}

/*
 * A connector that authenticates perfectly and has no server hands the
 * agent nothing, so it is refused with the field that would fix it.
 */
static void
test_a_connector_with_no_server_is_refused(void)
{
    Fixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(GError) error = NULL;
    ClawtConnectorPlan *plan;

    binding = build_binding(&fixture,
                            "    provider: acme\n",
                            "connectors:\n"
                            "  - id: acme\n"
                            "    name: Acme\n"
                            "    category: Testing\n"
                            "    auth: api_key\n"
                            "    placement: env\n"
                            "    credential_name: ACME_KEY\n",
                            &info);

    plan = clawt_connector_plan_new(info, binding, "k", &error);

    g_assert_null(plan);
    g_assert_nonnull(error);
    g_assert_nonnull(g_strstr_len(error->message, -1, "command or url"));

    fixture_teardown(&fixture);
}

/* ── The type itself ─────────────────────────────────────────────── */

static void
test_connector_is_a_tools_integration(void)
{
    const ClawtIntegrationInfo *info = clawt_integration_find("connector");

    g_assert_nonnull(info);
    g_assert_cmpint(info->kind, ==, CLAWT_INTEGRATION_KIND_TOOLS);

    /*
     * Several connectors on one agent is ordinary -- a repository host
     * and a calendar -- and sharing one across the fleet is the point of
     * it, so neither restriction applies.
     */
    g_assert_false(info->one_per_agent);
    g_assert_false(info->one_per_fleet);
}

/* ── The MCP registry importer ───────────────────────────────────── */

static JsonParser *
load_fixture_json(const gchar *name)
{
    g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES, name, NULL);
    JsonParser *parser = json_parser_new();
    g_autoptr(GError) error = NULL;

    if (!json_parser_load_from_file(parser, path, &error))
        g_error("fixture %s did not parse: %s", name, error->message);

    return parser;
}

/*
 * A page shaped the way the real registry answers on 2026-08-29: one
 * server naming an npm package with a secret environment variable, one
 * naming an HTTP remote directly, and a `metadata.nextCursor` to follow.
 */
static void
test_a_page_parses_into_catalog_entries(void)
{
    g_autoptr(JsonParser) parser = load_fixture_json("mcp-registry-page.json");
    g_autoptr(GPtrArray) entries =
        g_ptr_array_new_with_free_func((GDestroyNotify)
                                       clawt_connector_info_free);
    g_autofree gchar *next_cursor = NULL;
    g_autoptr(GError) error = NULL;
    const ClawtConnectorInfo *package_entry;
    const ClawtConnectorInfo *remote_entry;
    gboolean ok;

    ok = clawt_connector_registry_parse_page(json_parser_get_root(parser),
                                             entries, &next_cursor, &error);

    g_assert_true(ok);
    g_assert_no_error(error);
    g_assert_cmpuint(entries->len, ==, 2);
    g_assert_cmpstr(next_cursor, ==, "io.github.acme/widget-remote:1.0.0");

    /* Prefixed so it can never collide with a curated id. */
    package_entry = clawt_connector_catalog_find(
        entries, "registry:io.github.acme/widget-tools");
    g_assert_nonnull(package_entry);
    g_assert_cmpstr(package_entry->name, ==, "Widget Tools");
    g_assert_cmpstr(package_entry->summary, ==,
                    "Manage widgets from an agent session.");
    g_assert_cmpstr(package_entry->category, ==, "MCP Registry");

    /* The secret environment variable decided the auth kind and the
     * credential name; the runtime hint decided the command. */
    g_assert_cmpint(package_entry->auth, ==, CLAWT_CONNECTOR_AUTH_API_KEY);
    g_assert_cmpstr(package_entry->credential_name, ==, "ACME_API_TOKEN");
    g_assert_cmpstr(package_entry->server_command, ==, "npx");
    g_assert_cmpstr(package_entry->server_args[0], ==, "-y");
    g_assert_cmpstr(package_entry->server_args[1], ==, "@acme/widget-mcp");
    g_assert_cmpstr(package_entry->server_args[2], ==, "--read-only");
    g_assert_null(package_entry->server_args[3]);

    remote_entry = clawt_connector_catalog_find(
        entries, "registry:io.github.acme/widget-remote");
    g_assert_nonnull(remote_entry);
    /* No `title`, so the full name is what is shown. */
    g_assert_cmpstr(remote_entry->name, ==, "io.github.acme/widget-remote");
    g_assert_cmpstr(remote_entry->server_url, ==,
                    "https://widgets.example/mcp");
    g_assert_null(remote_entry->server_command);
    g_assert_cmpint(remote_entry->auth, ==, CLAWT_CONNECTOR_AUTH_NONE);
}

/*
 * A sign-in the provider refuses is worse than none offered: Google's
 * device flow does not grant these scopes, Slack redirects a bot's
 * sign-in to https only, and Notion's token endpoint takes neither our
 * body nor our client authentication.
 */
static void
test_builtins_sign_in_a_way_their_provider_takes(void)
{
    const gchar *keyed[] = { "slack", "notion", NULL };
    gsize n = 0;
    const ClawtConnectorInfo *builtin = clawt_connector_catalog_builtin(&n);
    guint seen = 0;
    gsize i;

    for (i = 0; i < n; i++) {
        if (g_strcmp0(builtin[i].id, "google") == 0) {
            g_assert_cmpint(builtin[i].auth, ==, CLAWT_CONNECTOR_AUTH_PKCE);
            g_assert_cmpstr(builtin[i].auth_url, ==,
                            "https://accounts.google.com/o/oauth2/v2/auth");
            seen++;
        } else if (g_strv_contains(keyed, builtin[i].id)) {
            g_assert_cmpint(builtin[i].auth, ==,
                            CLAWT_CONNECTOR_AUTH_API_KEY);
            g_assert_null(builtin[i].auth_url);
            g_assert_null(builtin[i].token_url);
            g_assert_nonnull(builtin[i].client_id_help);
            seen++;
        }
    }

    g_assert_cmpuint(seen, ==, 3);
}

/*
 * The registry may wrap each server, with its own word on it beside it.
 * Read as the server itself, every entry had no name, each was skipped,
 * and an empty catalogue was saved as a success.
 */
static void
test_a_wrapped_page_parses_the_same(void)
{
    g_autoptr(JsonParser) parser =
        load_fixture_json("mcp-registry-page-wrapped.json");
    g_autoptr(GPtrArray) entries =
        g_ptr_array_new_with_free_func((GDestroyNotify)
                                       clawt_connector_info_free);
    g_autofree gchar *next_cursor = NULL;
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_connector_registry_parse_page(
        json_parser_get_root(parser), entries, &next_cursor, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(entries->len, ==, 2);
    g_assert_nonnull(clawt_connector_catalog_find(
        entries, "registry:io.github.acme/widget-tools"));
    /* The current version, not the one it replaced, listed after it. */
    g_assert_cmpstr(clawt_connector_catalog_find(
        entries, "registry:io.github.acme/widget-remote")->server_url, ==,
        "https://widgets.example/mcp");
    g_assert_cmpstr(next_cursor, ==, "io.github.acme/widget-remote:1.0.0");
}

/*
 * One entry with no name and one naming neither a package nor a remote,
 * either side of a usable one -- proving a bad listing costs only
 * itself, the same rule an overlay file's own broken entry follows.
 */
static void
test_a_malformed_entry_is_skipped_with_a_warning(void)
{
    g_autoptr(JsonParser) parser =
        load_fixture_json("mcp-registry-page-malformed.json");
    g_autoptr(GPtrArray) entries =
        g_ptr_array_new_with_free_func((GDestroyNotify)
                                       clawt_connector_info_free);
    g_autofree gchar *next_cursor = NULL;
    gboolean ok;

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*entry 0 skipped*needs a name*");
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*entry 2 skipped*neither a package nor a "
                          "remote*");

    ok = clawt_connector_registry_parse_page(json_parser_get_root(parser),
                                             entries, &next_cursor, NULL);

    g_test_assert_expected_messages();

    g_assert_true(ok);
    g_assert_cmpuint(entries->len, ==, 1);
    g_assert_cmpstr(
        ((ClawtConnectorInfo *)g_ptr_array_index(entries, 0))->id, ==,
        "registry:io.github.acme/fine");
    g_assert_null(next_cursor);
}

/*
 * A response that is not shaped like a response at all -- as opposed to
 * one bad entry inside an otherwise usable page -- is the one failure
 * that takes the whole page down.
 */
static void
test_a_page_with_no_servers_list_fails(void)
{
    g_autoptr(JsonParser) parser =
        load_fixture_json("mcp-registry-page-no-servers.json");
    g_autoptr(GPtrArray) entries =
        g_ptr_array_new_with_free_func((GDestroyNotify)
                                       clawt_connector_info_free);
    g_autoptr(GError) error = NULL;
    gboolean ok;

    ok = clawt_connector_registry_parse_page(json_parser_get_root(parser),
                                             entries, NULL, &error);

    g_assert_false(ok);
    g_assert_nonnull(error);
    g_assert_cmpuint(entries->len, ==, 0);
}

static void
test_updated_since_is_null_for_a_fresh_cache(void)
{
    g_autofree gchar *since = clawt_connector_registry_updated_since_for(0);

    g_assert_null(since);
}

/*
 * The registry takes RFC 3339, the cache keeps Unix seconds -- this is
 * the one conversion that makes the second refresh incremental instead
 * of a second full walk.
 */
static void
test_updated_since_formats_rfc3339(void)
{
    g_autofree gchar *since =
        clawt_connector_registry_updated_since_for(1700000000);
    g_autoptr(GDateTime) parsed = NULL;

    g_assert_nonnull(since);
    g_assert_nonnull(strchr(since, 'T'));

    parsed = g_date_time_new_from_iso8601(since, NULL);
    g_assert_nonnull(parsed);
    g_assert_cmpint(g_date_time_to_unix(parsed), ==, 1700000000);
}

static void
test_a_missing_cache_is_empty_not_an_error(void)
{
    gint64 fetched_at = -1;
    g_autoptr(GPtrArray) loaded = clawt_connector_registry_cache_load(
        "/no/such/path/clawtilla-test-never-writes-here.json", &fetched_at);

    g_assert_cmpuint(loaded->len, ==, 0);
    g_assert_cmpint(fetched_at, ==, 0);
}

static void
test_the_cache_round_trips(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-registry-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "cache.json", NULL);
    g_autoptr(GPtrArray) entries =
        g_ptr_array_new_with_free_func((GDestroyNotify)
                                       clawt_connector_info_free);
    ClawtConnectorInfo *entry = g_new0(ClawtConnectorInfo, 1);
    static const gchar *const args[] = { "-y", "@acme/widget-mcp", NULL };
    static const gchar *const tools[] = { "list_widgets", NULL };
    g_autoptr(GPtrArray) loaded = NULL;
    gint64 fetched_at = 0;
    const ClawtConnectorInfo *round_tripped;
    g_autoptr(GError) error = NULL;

    entry->id = g_strdup("registry:io.github.acme/widget-tools");
    entry->name = g_strdup("Widget Tools");
    entry->category = g_strdup("MCP Registry");
    entry->auth = CLAWT_CONNECTOR_AUTH_API_KEY;
    entry->server_command = g_strdup("npx");
    entry->server_args = (const gchar *const *)g_strdupv((GStrv)args);
    entry->placement = CLAWT_CREDENTIAL_PLACEMENT_ENV;
    entry->credential_name = g_strdup("ACME_API_TOKEN");
    entry->known_tools = (const gchar *const *)g_strdupv((GStrv)tools);
    g_ptr_array_add(entries, entry);

    g_assert_true(clawt_connector_registry_cache_save(path, entries,
                                                       1700000000, &error));
    g_assert_no_error(error);

    loaded = clawt_connector_registry_cache_load(path, &fetched_at);

    g_assert_cmpint(fetched_at, ==, 1700000000);
    g_assert_cmpuint(loaded->len, ==, 1);

    round_tripped = g_ptr_array_index(loaded, 0);
    g_assert_cmpstr(round_tripped->id, ==, entry->id);
    g_assert_cmpstr(round_tripped->name, ==, entry->name);
    g_assert_cmpint(round_tripped->auth, ==, CLAWT_CONNECTOR_AUTH_API_KEY);
    g_assert_cmpstr(round_tripped->server_command, ==, "npx");
    g_assert_cmpstr(round_tripped->server_args[0], ==, "-y");
    g_assert_cmpstr(round_tripped->server_args[1], ==, "@acme/widget-mcp");
    g_assert_null(round_tripped->server_args[2]);
    g_assert_cmpstr(round_tripped->credential_name, ==, "ACME_API_TOKEN");
    g_assert_cmpstr(round_tripped->known_tools[0], ==, "list_widgets");

    clawt_test_remove_tree(dir);
}

/*
 * The built-in table and a person's own overlay are both a choice
 * somebody already made; an imported id must fill a gap and never touch
 * either -- even when it happens to collide, which a reverse-DNS name
 * should never do but this proves the rule rather than trusting the
 * naming convention alone.
 */
static void
test_merge_only_fills_gaps(void)
{
    g_autoptr(GPtrArray) catalog = clawt_connector_catalog_load(NULL, NULL);
    g_autoptr(GPtrArray) imported =
        g_ptr_array_new_with_free_func((GDestroyNotify)
                                       clawt_connector_info_free);
    ClawtConnectorInfo *collision = g_new0(ClawtConnectorInfo, 1);
    ClawtConnectorInfo *fresh = g_new0(ClawtConnectorInfo, 1);
    const ClawtConnectorInfo *github_before;
    const ClawtConnectorInfo *github_after;
    const ClawtConnectorInfo *added;
    guint github_count = 0;
    guint i;

    github_before = clawt_connector_catalog_find(catalog, "github");
    g_assert_nonnull(github_before);

    collision->id = g_strdup("github");
    collision->name = g_strdup("Somebody Else's GitHub Entirely");
    collision->category = g_strdup("MCP Registry");
    g_ptr_array_add(imported, collision);

    fresh->id = g_strdup("registry:io.github.acme/widget-tools");
    fresh->name = g_strdup("Widget Tools");
    fresh->category = g_strdup("MCP Registry");
    g_ptr_array_add(imported, fresh);

    clawt_connector_catalog_merge_registry(catalog, imported);

    github_after = clawt_connector_catalog_find(catalog, "github");
    g_assert_cmpstr(github_after->name, ==, github_before->name);

    /*
     * clawt_connector_catalog_find() answers the first match, so a
     * collision appended after the original would pass the check above
     * by accident -- counting every "github" is what actually proves
     * the entry was skipped rather than merely shadowed.
     */
    for (i = 0; i < catalog->len; i++) {
        const ClawtConnectorInfo *entry = g_ptr_array_index(catalog, i);

        if (g_strcmp0(entry->id, "github") == 0)
            github_count++;
    }

    g_assert_cmpuint(github_count, ==, 1);

    added = clawt_connector_catalog_find(
        catalog, "registry:io.github.acme/widget-tools");
    g_assert_nonnull(added);
    g_assert_cmpstr(added->name, ==, "Widget Tools");
}

/* ── An unknown value in a hand-written entry ────────────────────── */

/*
 * An absent `auth:` is CLAWT_CONNECTOR_AUTH_NONE, which is legitimate --
 * plenty of servers want no credential at all.  A *present* one that
 * fails to parse must not fall back to the same value: that would tell
 * an operator their typo'd "device" connector needs no authorization,
 * which is worse than the typo.
 */
static void
test_an_unknown_auth_kind_is_refused(void)
{
    g_autofree gchar *dir = write_overlay(
        "connectors:\n"
        "  - id: bogus-auth\n"
        "    name: Bogus\n"
        "    category: Testing\n"
        "    auth: telepathy\n"
        "    credential_name: X\n");
    g_autoptr(GPtrArray) catalog = NULL;

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*telepathy*not a known auth kind*");

    catalog = clawt_connector_catalog_load(dir, NULL);

    g_test_assert_expected_messages();
    g_assert_null(clawt_connector_catalog_find(catalog, "bogus-auth"));

    clawt_test_remove_tree(dir);
}

/*
 * A pack that declares what its server offers lets a typo in an
 * integration's own `tools:` be caught here instead of narrowing an
 * agent down to nothing with no way to say why.
 */
static void
test_a_tool_the_server_does_not_offer_is_warned_about(void)
{
    Fixture fixture = { 0 };
    const ClawtConnectorInfo *info = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;

    binding = build_binding(&fixture,
                            "    provider: acme\n"
                            "    tools: [list_widgets, delete_everything]\n",
                            "connectors:\n"
                            "  - id: acme\n"
                            "    name: Acme\n"
                            "    category: Testing\n"
                            "    auth: api_key\n"
                            "    server_command: acme-mcp\n"
                            "    placement: env\n"
                            "    credential_name: ACME_KEY\n"
                            "    known_tools: [list_widgets, rename_widget]\n",
                            &info);

    g_assert_nonnull(info->known_tools);

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*delete_everything*not known to offer*");

    plan = clawt_connector_plan_new(info, binding, "k", NULL);

    g_test_assert_expected_messages();
    g_assert_nonnull(plan->permitted);

    fixture_teardown(&fixture);
}

/*
 * A missing binary should say where it looked, not fail later as a bare
 * "No such file or directory" from a subprocess that names nothing an
 * operator can act on.
 */
static void
test_a_command_that_resolves_nowhere_names_all_three_locations(void)
{
    g_autoptr(GError) error = NULL;
    gchar *resolved = clawt_connector_resolve_command(
        "this-binary-does-not-exist-anywhere-clawtilla-2026", &error);

    g_assert_null(resolved);
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "beside clawtillad"));
    g_assert_nonnull(strstr(error->message, "mcp-servers"));
    g_assert_nonnull(strstr(error->message, "PATH"));
}

/* ── The shipped FOSS packs ───────────────────────────────────────── */

static gboolean
looks_absolute(const gchar *value)
{
    return value != NULL &&
           (g_str_has_prefix(value, "http://") ||
            g_str_has_prefix(value, "https://"));
}

/*
 * A self-hostable pack's fields are paths, joined onto whichever
 * instance the operator configures -- never a mixture, because a mixture
 * is how a connector quietly authorises against somebody else's server.
 * Walks every shipped pack rather than naming one, so a future addition
 * is covered the moment it exists.
 */
static void
test_shipped_self_hosted_packs_leave_no_url_field_absolute(void)
{
    g_autofree gchar *dir = g_build_filename(CLAWT_TEST_SRCDIR, "data",
                                             "connectors.d", NULL);
    g_autoptr(GPtrArray) catalog = clawt_connector_catalog_load(dir, NULL);
    guint i;
    guint checked = 0;

    for (i = 0; i < catalog->len; i++) {
        const ClawtConnectorInfo *info = g_ptr_array_index(catalog, i);

        if (info->default_instance == NULL)
            continue;

        checked++;

        g_assert_false(looks_absolute(info->auth_url));
        g_assert_false(looks_absolute(info->token_url));
        g_assert_false(looks_absolute(info->revoke_url));
        g_assert_false(looks_absolute(info->server_url));
    }

    /* Reaches the rule: if nothing shipped were self-hostable this would
     * pass by finding nothing to check. */
    g_assert_cmpuint(checked, >, 0);
}

/*
 * The one shipped pack that both overrides a built-in entry *and* adds a
 * server -- proving the override replicates every field the built-in
 * table sets (auth_url, token_url, revoke_url) and that the new
 * server_url joins the same way.
 */
static void
test_the_gitlab_pack_joins_every_field_onto_the_instance(void)
{
    g_autofree gchar *dir = g_build_filename(CLAWT_TEST_SRCDIR, "data",
                                             "connectors.d", NULL);
    g_autoptr(GPtrArray) catalog = clawt_connector_catalog_load(dir, NULL);
    const ClawtConnectorInfo *gitlab =
        clawt_connector_catalog_find(catalog, "gitlab");
    g_autofree gchar *auth = NULL;
    g_autofree gchar *token = NULL;
    g_autofree gchar *revoke = NULL;
    g_autofree gchar *server = NULL;

    g_assert_nonnull(gitlab);
    g_assert_nonnull(gitlab->server_url);

    auth = clawt_connector_resolve_url(gitlab, gitlab->auth_url,
                                       "https://gitlab.example.com");
    token = clawt_connector_resolve_url(gitlab, gitlab->token_url,
                                        "https://gitlab.example.com");
    revoke = clawt_connector_resolve_url(gitlab, gitlab->revoke_url,
                                         "https://gitlab.example.com");
    server = clawt_connector_resolve_url(gitlab, gitlab->server_url,
                                         "https://gitlab.example.com");

    g_assert_cmpstr(auth, ==,
                    "https://gitlab.example.com/oauth/authorize_device");
    g_assert_cmpstr(token, ==, "https://gitlab.example.com/oauth/token");
    g_assert_cmpstr(revoke, ==, "https://gitlab.example.com/oauth/revoke");
    g_assert_cmpstr(server, ==, "https://gitlab.example.com/api/v4/mcp");
}

/*
 * The credential test this file exists for, run against a real shipped
 * pack rather than only the synthetic "acme" fixture: GitLab's own MCP
 * server is HTTP, so the credential belongs in a header, and it must
 * reach exactly that header and nothing else -- no argv, since there is
 * none for a URL-based server, and no envp either.
 */
static void
test_the_gitlab_pack_puts_its_credential_in_a_header_not_argv(void)
{
    g_autofree gchar *packs_dir = g_build_filename(CLAWT_TEST_SRCDIR, "data",
                                                   "connectors.d", NULL);
    g_autoptr(GPtrArray) catalog = clawt_connector_catalog_load(packs_dir,
                                                                NULL);
    const ClawtConnectorInfo *gitlab =
        clawt_connector_catalog_find(catalog, "gitlab");
    g_autofree gchar *dir = g_dir_make_tmp("clawt-gitlab-XXXXXX", NULL);
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    ClawtIntegrationConfig *instance;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;

    g_assert_nonnull(gitlab);

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "integrations:\n"
        "  - name: work\n"
        "    type: connector\n"
        "    provider: gitlab\n"
        "    instance: https://gitlab.example.com\n",
        dir);

    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    instance = clawt_config_get_integration(config, "work");
    g_assert_nonnull(instance);

    binding = clawt_integration_binding_for_instance(
        instance, clawt_integration_find("connector"), NULL);

    plan = clawt_connector_plan_new(gitlab, binding, "sup3rsecret", &error);

    g_assert_no_error(error);
    g_assert_null(plan->argv);
    g_assert_cmpstr(plan->url, ==, "https://gitlab.example.com/api/v4/mcp");
    g_assert_cmpstr(plan->header_name, ==, "Authorization");
    g_assert_cmpstr(plan->header_value, ==, "Bearer sup3rsecret");
    g_assert_false(argv_contains(plan->argv, "sup3rsecret"));
    g_assert_null(plan->envp);

    clawt_test_remove_tree(dir);
}

/*
 * Higgsfield is compiled in and names only its server: the sign-in is
 * discovered, so it must carry no endpoints (a copy would go stale the
 * day Higgsfield moves its authorization server), and its token, like
 * every HTTP connector's, must reach the Authorization header and
 * nothing else.  A connector added with no `url` reaches the catalogue's
 * own server -- the integration does not have to know it.
 */
static void
test_higgsfield_is_discovered_and_kept_in_a_header(void)
{
    gsize n = 0;
    const ClawtConnectorInfo *builtin = clawt_connector_catalog_builtin(&n);
    const ClawtConnectorInfo *higgsfield = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-higgsfield-XXXXXX", NULL);
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    ClawtIntegrationConfig *instance;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    gsize i;

    for (i = 0; i < n; i++)
        if (g_strcmp0(builtin[i].id, "higgsfield") == 0)
            higgsfield = &builtin[i];

    g_assert_nonnull(higgsfield);
    g_assert_cmpint(higgsfield->auth, ==, CLAWT_CONNECTOR_AUTH_PKCE);
    g_assert_null(higgsfield->auth_url);
    g_assert_null(higgsfield->token_url);
    g_assert_null(higgsfield->server_command);
    g_assert_cmpstr(higgsfield->server_url, ==, CLAWT_HIGGSFIELD_MCP_URL);

    /* the name a pasted URL resolves to is this entry's id */
    {
        g_autofree gchar *named =
            clawt_connector_name_for_url(CLAWT_HIGGSFIELD_MCP_URL);

        g_assert_cmpstr(named, ==, "higgsfield");
    }

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "integrations:\n"
        "  - name: hf\n"
        "    type: connector\n"
        "    provider: higgsfield\n",
        dir);

    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    instance = clawt_config_get_integration(config, "hf");
    g_assert_nonnull(instance);

    binding = clawt_integration_binding_for_instance(
        instance, clawt_integration_find("connector"), NULL);

    plan = clawt_connector_plan_new(higgsfield, binding, "sup3rsecret",
                                    &error);

    g_assert_no_error(error);
    g_assert_cmpstr(plan->url, ==, CLAWT_HIGGSFIELD_MCP_URL);
    g_assert_cmpstr(plan->header_name, ==, "Authorization");
    g_assert_cmpstr(plan->header_value, ==, "Bearer sup3rsecret");
    g_assert_null(plan->argv);
    g_assert_false(argv_contains(plan->argv, "sup3rsecret"));
    g_assert_null(plan->envp);

    clawt_test_remove_tree(dir);
}

/*
 * TubeAlfred (VENTURE #425) is compiled in the way higgsfield is: it
 * names its server and no endpoints, so the sign-in is discovered and
 * nothing copied here can go stale.  It names its scopes as well, and
 * must keep offline_access among them -- the server publishes
 * youtube.read alone, its access tokens last an hour, and a refresh
 * token comes only with offline_access.  Its credential, signed in or a
 * pasted team API key alike, reaches the Authorization header and
 * nothing else.
 */
static void
test_tubealfred_is_discovered_and_kept_in_a_header(void)
{
    gsize n = 0;
    const ClawtConnectorInfo *builtin = clawt_connector_catalog_builtin(&n);
    const ClawtConnectorInfo *tubealfred = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-tubealfred-XXXXXX", NULL);
    g_autofree gchar *yaml = NULL;
    g_auto(GStrv) scopes = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = NULL;
    ClawtIntegrationConfig *instance;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtConnectorPlan) plan = NULL;
    gsize i;

    for (i = 0; i < n; i++)
        if (g_strcmp0(builtin[i].id, "tubealfred") == 0)
            tubealfred = &builtin[i];

    g_assert_nonnull(tubealfred);
    g_assert_cmpint(tubealfred->auth, ==, CLAWT_CONNECTOR_AUTH_PKCE);
    g_assert_null(tubealfred->auth_url);
    g_assert_null(tubealfred->token_url);
    g_assert_null(tubealfred->server_command);
    g_assert_cmpstr(tubealfred->server_url, ==, CLAWT_TUBEALFRED_MCP_URL);
    g_assert_cmpstr(tubealfred->category, ==, "Research");

    g_assert_nonnull(tubealfred->scopes);
    scopes = g_strsplit(tubealfred->scopes, " ", -1);
    g_assert_true(g_strv_contains((const gchar *const *)scopes,
                                  "youtube.read"));
    g_assert_true(g_strv_contains((const gchar *const *)scopes,
                                  "offline_access"));

    {
        g_autofree gchar *named =
            clawt_connector_name_for_url(CLAWT_TUBEALFRED_MCP_URL);

        g_assert_cmpstr(named, ==, "tubealfred");
    }

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "integrations:\n"
        "  - name: yt\n"
        "    type: connector\n"
        "    provider: tubealfred\n",
        dir);

    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    instance = clawt_config_get_integration(config, "yt");
    g_assert_nonnull(instance);

    binding = clawt_integration_binding_for_instance(
        instance, clawt_integration_find("connector"), NULL);

    plan = clawt_connector_plan_new(tubealfred, binding, "ta_k3ysecret",
                                    &error);

    g_assert_no_error(error);
    g_assert_cmpstr(plan->url, ==, CLAWT_TUBEALFRED_MCP_URL);
    g_assert_cmpstr(plan->header_name, ==, "Authorization");
    g_assert_cmpstr(plan->header_value, ==, "Bearer ta_k3ysecret");
    g_assert_null(plan->argv);
    g_assert_false(argv_contains(plan->argv, "ta_k3ysecret"));
    g_assert_null(plan->envp);

    clawt_test_remove_tree(dir);
}

/*
 * The order a discovered sign-in's scopes come in: the instance's own,
 * then the catalogue entry's, then nothing -- which leaves them to the
 * server.  The entry's were once skipped on that path, so TubeAlfred's
 * offline_access was never asked for.
 */
static void
test_sign_in_scopes_come_from_the_instance_then_the_entry(void)
{
    gsize n = 0;
    const ClawtConnectorInfo *builtin = clawt_connector_catalog_builtin(&n);
    const ClawtConnectorInfo *tubealfred = NULL;
    const ClawtConnectorInfo *higgsfield = NULL;
    gsize i;

    for (i = 0; i < n; i++) {
        if (g_strcmp0(builtin[i].id, "tubealfred") == 0)
            tubealfred = &builtin[i];
        if (g_strcmp0(builtin[i].id, "higgsfield") == 0)
            higgsfield = &builtin[i];
    }

    g_assert_nonnull(tubealfred);
    g_assert_nonnull(higgsfield);

    g_assert_cmpstr(clawt_connector_sign_in_scopes(tubealfred, "mine"), ==,
                    "mine");
    g_assert_cmpstr(clawt_connector_sign_in_scopes(tubealfred, NULL), ==,
                    "youtube.read offline_access");
    g_assert_cmpstr(clawt_connector_sign_in_scopes(tubealfred, ""), ==,
                    "youtube.read offline_access");
    g_assert_null(clawt_connector_sign_in_scopes(higgsfield, NULL));
    g_assert_null(clawt_connector_sign_in_scopes(NULL, NULL));
}

/* ── What a connector's credential is doing ──────────────────────── */

/*
 * Three states, and the web client had one.
 *
 * `connector.list` sends `connected`, `expires_at` (an int), `renewable`
 * and `granted_scopes`.  The web page read `status` -- a member the
 * daemon has never sent -- so its fallback, the literal "not
 * authorised", was the status of every connector including one
 * authorised a second ago.  It read `scopes` for `granted_scopes` and
 * read the integer expiry with the string reader, so both of those rows
 * were suppressed too.  The GTK client had the rule right the whole
 * time, which is exactly why nobody found this: the two clients
 * disagreed and only one of them was on screen.
 */
static void
test_a_connector_has_three_states(void)
{
    const gint64 now = 1000000;

    /* No token at all. */
    g_assert_cmpint(clawt_connector_state(FALSE, 0, FALSE, now), ==,
                    CLAWT_CONNECTOR_UNAUTHORISED);

    /* A live token. */
    g_assert_cmpint(clawt_connector_state(TRUE, now + 3600, FALSE, now), ==,
                    CLAWT_CONNECTOR_READY);

    /* Run out, and cannot renew itself. */
    g_assert_cmpint(clawt_connector_state(TRUE, now - 1, FALSE, now), ==,
                    CLAWT_CONNECTOR_EXPIRED);

    /*
     * Run out and holds a refresh token, which is a connector working
     * normally.  Drawing this one as broken lights the list up every
     * hour and teaches somebody to ignore the one that genuinely is.
     */
    g_assert_cmpint(clawt_connector_state(TRUE, now - 1, TRUE, now), ==,
                    CLAWT_CONNECTOR_READY);

    /*
     * And zero is the daemon's spelling of "it did not say", not an
     * instant in 1970 -- a token with no expiry does not expire.
     */
    g_assert_cmpint(clawt_connector_state(TRUE, 0, FALSE, now), ==,
                    CLAWT_CONNECTOR_READY);
}

/*
 * Every state has a label and a tone, walked from the enum rather than
 * from a list somebody keeps: a state added to the enum has to be
 * classified here, and -Wswitch catches it in the library.
 */
static void
test_every_connector_state_has_a_label_and_a_tone(void)
{
    ClawtConnectorState states[] = { CLAWT_CONNECTOR_UNAUTHORISED,
                                     CLAWT_CONNECTOR_READY,
                                     CLAWT_CONNECTOR_EXPIRED };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(states); i++) {
        const gchar *label = clawt_connector_state_label(states[i]);
        const gchar *tone = clawt_connector_state_tone(states[i]);

        g_assert_nonnull(label);
        g_assert_cmpuint(strlen(label), >, 0);

        /* One of the tones both stylesheets actually paint. */
        g_assert_true(g_strcmp0(tone, "neutral") == 0 ||
                      g_strcmp0(tone, "good") == 0 ||
                      g_strcmp0(tone, "warn") == 0);
    }

    /* And they are not all the same sentence. */
    g_assert_cmpstr(clawt_connector_state_label(CLAWT_CONNECTOR_READY), !=,
                    clawt_connector_state_label(CLAWT_CONNECTOR_EXPIRED));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/connector/builtin-catalogue",
                    test_the_builtin_catalogue_is_whole);
    g_test_add_func("/connector/overlay-adds", test_an_overlay_adds_a_connector);
    g_test_add_func("/connector/overlay-replaces",
                    test_an_overlay_replaces_rather_than_merges);
    g_test_add_func("/connector/overlay-broken-entry",
                    test_a_broken_entry_does_not_take_the_file_with_it);
    g_test_add_func("/connector/format-string-safety",
                    test_a_format_string_must_be_one_placeholder);
    g_test_add_func("/connector/credential-format",
                    test_a_credential_is_formatted);
    g_test_add_func("/connector/self-hosted-endpoints",
                    test_a_hosted_service_joins_its_endpoints);
    g_test_add_func("/connector/token-path",
                    test_a_token_path_stays_in_the_secrets_directory);
    g_test_add_func("/connector/token-dir",
                    test_a_token_dir_is_one_connector_and_nothing_more);
    g_test_add_func("/connector/token-file-found",
                    test_the_current_token_file_is_found);
    g_test_add_func("/connector/relay-body-whole",
                    test_a_reply_body_is_copied_whole);
    g_test_add_func("/connector/relay/http-bridge-success",
                    test_the_http_bridge_relays_a_successful_reply);
    g_test_add_func("/connector/relay/http-reads-its-credential-each-time",
                    test_the_bridge_reads_its_credential_each_time);
    g_test_add_func("/connector/relay-failure-reply",
                    test_an_unreachable_server_still_answers_the_request);

    g_test_add_func("/connector/credential-not-in-argv",
                    test_the_credential_goes_in_the_environment_not_the_argv);
    g_test_add_func("/connector/higgsfield",
                    test_higgsfield_is_discovered_and_kept_in_a_header);
    g_test_add_func("/connector/tubealfred",
                    test_tubealfred_is_discovered_and_kept_in_a_header);
    g_test_add_func("/connector/sign-in-scopes",
                    test_sign_in_scopes_come_from_the_instance_then_the_entry);
    g_test_add_func("/connector/credential-in-header",
                    test_a_header_connector_puts_it_in_a_header);
    g_test_add_func("/connector/integration-overrides-catalogue",
                    test_the_integration_overrides_the_catalogue);
    g_test_add_func("/connector/no-tool-list",
                    test_no_tool_list_is_not_an_empty_tool_list);
    g_test_add_func("/connector/tool-list",
                    test_a_tool_list_is_carried_through);
    g_test_add_func("/connector/no-server",
                    test_a_connector_with_no_server_is_refused);
    g_test_add_func("/connector/is-a-tools-integration",
                    test_connector_is_a_tools_integration);

    g_test_add_func("/connector/sign-in-the-provider-takes",
                    test_builtins_sign_in_a_way_their_provider_takes);
    g_test_add_func("/connector/registry-page-wrapped",
                    test_a_wrapped_page_parses_the_same);
    g_test_add_func("/connector/registry-page-parses",
                    test_a_page_parses_into_catalog_entries);
    g_test_add_func("/connector/relay/every-call-is-answered-once",
                    test_every_call_is_answered_once);
    g_test_add_func("/connector/relay/an-answer-is-not-answered",
                    test_an_answer_is_not_answered);
    g_test_add_func("/connector/relay/a-lost-page-answers-the-client",
                    test_a_lost_page_answers_the_clients_request);
    g_test_add_func("/connector/http-bridge-opens-a-new-session",
                    test_the_bridge_opens_a_new_session);
    g_test_add_func("/connector/undialable-url-still-answers",
                    test_an_undialable_url_still_answers);
    g_test_add_func("/connector/http-relay/answers-a-server-that-asks",
                    test_the_bridge_answers_a_server_that_asks);
    g_test_add_func("/connector/http-relay/slow-is-not-missing",
                    test_a_slow_answer_is_not_a_missing_server);
    g_test_add_func("/connector/http-relay/cancelled-is-let-go",
                    test_a_cancelled_call_is_let_go);
    g_test_add_func("/connector/registry-that-misbehaves-is-a-failure",
                    test_a_registry_that_misbehaves_is_a_failure);
    g_test_add_func("/connector/registry-malformed-entry-warned",
                    test_a_malformed_entry_is_skipped_with_a_warning);
    g_test_add_func("/connector/registry-no-servers-list-fails",
                    test_a_page_with_no_servers_list_fails);
    g_test_add_func("/connector/registry-updated-since-null-when-fresh",
                    test_updated_since_is_null_for_a_fresh_cache);
    g_test_add_func("/connector/registry-updated-since-rfc3339",
                    test_updated_since_formats_rfc3339);
    g_test_add_func("/connector/registry-missing-cache-is-empty",
                    test_a_missing_cache_is_empty_not_an_error);
    g_test_add_func("/connector/registry-cache-round-trips",
                    test_the_cache_round_trips);
    g_test_add_func("/connector/registry-merge-fills-gaps-only",
                    test_merge_only_fills_gaps);

    g_test_add_func("/connector/unknown-auth-kind-refused",
                    test_an_unknown_auth_kind_is_refused);
    g_test_add_func("/connector/unknown-tool-warned-about",
                    test_a_tool_the_server_does_not_offer_is_warned_about);
    g_test_add_func("/connector/command-resolves-nowhere",
                    test_a_command_that_resolves_nowhere_names_all_three_locations);

    g_test_add_func("/connector/shipped-packs-no-absolute-fields",
                    test_shipped_self_hosted_packs_leave_no_url_field_absolute);
    g_test_add_func("/connector/shipped-gitlab-pack-joins-fields",
                    test_the_gitlab_pack_joins_every_field_onto_the_instance);
    g_test_add_func("/connector/shipped-gitlab-pack-credential-in-header",
                    test_the_gitlab_pack_puts_its_credential_in_a_header_not_argv);

    g_test_add_func("/connector/http-bridge-drops-a-call-cancelled-at-the-gate",
                    test_a_call_cancelled_at_the_gate_is_not_made);
    g_test_add_func("/connector/http-bridge-drops-a-call-approved-too-late",
                    test_a_call_approved_too_late_is_not_made);
    g_test_add_func("/connector/http-bridge-gives-an-approval-up",
                    test_an_approval_nobody_gives_is_given_up);
    g_test_add_func("/connector/http-bridge-does-not-wait-on-a-notification",
                    test_an_unanswered_notification_holds_nothing_up);
    g_test_add_func("/connector/http-bridge-keeps-a-dead-session-dead",
                    test_a_late_answer_brings_no_session_back);
    g_test_add_func("/connector/http-bridge-says-the-client-closed",
                    test_a_client_that_closed_is_said_to_have);
    g_test_add_func("/connector/http-bridge-takes-a-batch-apart",
                    test_a_batched_answer_is_taken_apart);
    g_test_add_func("/connector/http-bridge-tells-of-a-refusal-last",
                    test_a_refusal_is_told_when_it_is_over);
    g_test_add_func("/connector/three-states",
                    test_a_connector_has_three_states);
    g_test_add_func("/connector/every-state-has-a-label",
                    test_every_connector_state_has_a_label_and_a_tone);

    return g_test_run();
}
