/*
 * test-ipc-overlap.c - One request inside another, and one nobody can read
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What the IPC server knows about the request it is serving has to
 * survive a handler that iterates the loop; an agent's own socket holds a
 * small number of connections; and text that is not UTF-8 is an error at
 * once rather than a wait (VENTURE #1023).
 */

#include <clawtilla.h>

#include <gio/gunixsocketaddress.h>
#include <string.h>

#include "clawt-test-util.h"

typedef struct {
    gchar          *dir;
    gchar          *path;
    GMainContext   *context;
    ClawtIpcServer *server;
    gboolean        inner_seen;
    gboolean        could_defer;
    guint64         outer_client;
    guint64         outer_after;
    guint64         inner_client;
    ClawtIpcPending *held;
} Fixture;

static JsonNode *
serve(JsonNode *request, gpointer user_data)
{
    Fixture *fixture = user_data;
    const gchar *kind = clawt_ipc_frame_get_kind(request);

    if (g_strcmp0(kind, "test.inner") == 0) {
        fixture->inner_client =
            clawt_ipc_server_get_current_client(fixture->server);
        fixture->inner_seen = TRUE;
        return clawt_ipc_response_new(request, NULL);
    }

    if (g_strcmp0(kind, "test.outer") == 0) {
        gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

        fixture->outer_client =
            clawt_ipc_server_get_current_client(fixture->server);
        while (!fixture->inner_seen) {
            g_assert_cmpint(g_get_monotonic_time(), <, deadline);
            g_main_context_iteration(fixture->context, FALSE);
        }
        fixture->outer_after =
            clawt_ipc_server_get_current_client(fixture->server);
        fixture->could_defer = clawt_ipc_server_can_defer(fixture->server);
        if (!fixture->could_defer)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "no connection to answer");
        fixture->held = clawt_ipc_server_defer(fixture->server, request);
        return NULL;
    }

    /* A tool call that waits for something, as an approval. */
    if (g_strcmp0(kind, "test.hold") == 0) {
        fixture->held = clawt_ipc_server_defer(fixture->server, request);
        return NULL;
    }

    /* As for a frame that could not be parsed: whose it was is unknown. */
    if (g_strcmp0(kind, "test.nameless") == 0)
        return clawt_ipc_error_new(NULL, CLAWT_ERROR_PROTOCOL, "not JSON");

    if (g_strcmp0(kind, "test.bytes") == 0) {
        g_autoptr(JsonBuilder) builder = json_builder_new();

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "text");
        json_builder_add_string_value(builder, "caf\351");
        json_builder_end_object(builder);
        return clawt_ipc_response_new(request,
                                      json_builder_get_root(builder));
    }

    return clawt_ipc_response_new(request, NULL);
}

static gboolean
serve_agent(ClawtIpcServer *server, const gchar *agent_id, JsonNode *request,
            GError **error, gpointer user_data)
{
    (void)server;
    (void)agent_id;
    (void)request;
    (void)error;
    (void)user_data;

    return TRUE;
}

static void
fixture_setup(Fixture *fixture)
{
    g_autoptr(GError) error = NULL;

    memset(fixture, 0, sizeof *fixture);
    fixture->dir = g_dir_make_tmp("clawt-overlap-XXXXXX", NULL);
    fixture->path = g_build_filename(fixture->dir, "d.sock", NULL);
    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);
    fixture->server = clawt_ipc_server_new(fixture->path);
    clawt_ipc_server_set_handler(fixture->server, serve, fixture, NULL);
    clawt_ipc_server_set_agent_filter(fixture->server, serve_agent, NULL,
                                      NULL);
    g_assert_true(clawt_ipc_server_start(fixture->server, &error));
    g_assert_no_error(error);
}

static void
settle(Fixture *fixture)
{
    guint i;

    for (i = 0; i < 50; i++) {
        while (g_main_context_iteration(fixture->context, FALSE))
            ;
        g_usleep(1000);
    }
}

static void
fixture_teardown(Fixture *fixture)
{
    clawt_ipc_server_stop(fixture->server);
    settle(fixture);
    g_clear_object(&fixture->server);
    g_main_context_pop_thread_default(fixture->context);
    g_main_context_unref(fixture->context);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
    g_free(fixture->path);
}

typedef struct {
    gboolean  done;
    JsonNode *reply;
    GError   *error;
} Ask;

static void
on_answered(GObject *source, GAsyncResult *result, gpointer data)
{
    Ask *ask = data;

    ask->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
                                             &ask->error);
    ask->done = TRUE;
}

static void
ask_wait(Fixture *fixture, Ask *ask)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    while (!ask->done) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture->context, FALSE);
    }
}

static ClawtClient *
client_of(Fixture *fixture)
{
    ClawtClient *client = clawt_client_new(fixture->path);
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);
    return client;
}

/*
 * The outer handler is still serving its own connection once one from
 * another has been served inside it, and can still answer it later.
 */
static void
test_the_outer_request_keeps_its_connection(void)
{
    Fixture fixture;
    g_autoptr(ClawtClient) first = NULL;
    g_autoptr(ClawtClient) second = NULL;
    Ask outer = { FALSE, NULL, NULL };
    Ask inner = { FALSE, NULL, NULL };

    fixture_setup(&fixture);
    first = client_of(&fixture);
    second = client_of(&fixture);

    clawt_client_request_async(first, "test.outer", NULL, NULL, on_answered,
                               &outer);
    clawt_client_request_async(second, "test.inner", NULL, NULL, on_answered,
                               &inner);
    ask_wait(&fixture, &inner);

    while (fixture.held == NULL && !outer.done)
        g_main_context_iteration(fixture.context, FALSE);

    g_assert_true(fixture.could_defer);
    g_assert_cmpuint(fixture.outer_client, !=, 0);
    g_assert_cmpuint(fixture.outer_after, ==, fixture.outer_client);
    g_assert_cmpuint(fixture.inner_client, !=, fixture.outer_client);
    g_assert_false(clawt_ipc_server_can_defer(fixture.server));

    clawt_ipc_pending_respond(fixture.held, clawt_ipc_response_new(
        clawt_ipc_pending_get_request(fixture.held), NULL));
    ask_wait(&fixture, &outer);
    g_assert_no_error(outer.error);
    g_assert_no_error(inner.error);
    json_node_unref(outer.reply);
    json_node_unref(inner.reply);

    g_clear_object(&first);
    g_clear_object(&second);
    fixture_teardown(&fixture);
}

/* ── How many ────────────────────────────────────────────────────── */

static GSocketConnection *
dial(const gchar *path)
{
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(GError) error = NULL;
    GSocketConnection *connection = g_socket_client_connect(
        client, G_SOCKET_CONNECTABLE(address), NULL, &error);

    g_assert_no_error(error);
    return connection;
}

static gboolean
is_open(GSocketConnection *connection)
{
    GSocket *socket = g_socket_connection_get_socket(connection);
    g_autoptr(GError) error = NULL;
    gchar byte;
    gssize got;

    g_socket_set_blocking(socket, FALSE);
    got = g_socket_receive(socket, &byte, 1, NULL, &error);
    return got > 0 ||
           g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
}

/* The quietest goes; the operator's socket has no such number. */
static void
test_an_agents_connections_are_few(void)
{
    Fixture fixture;
    g_autofree gchar *agent_path = NULL;
    GSocketConnection *agent[6];
    GSocketConnection *owner[8];
    GLogLevelFlags fatal;
    guint i;

    fixture_setup(&fixture);
    agent_path = g_build_filename(fixture.dir, "a.sock", NULL);
    clawt_ipc_server_set_agent_connections(fixture.server, 4);
    g_assert_true(clawt_ipc_server_add_agent_socket(fixture.server, "a",
                                                    agent_path, NULL));

    for (i = 0; i < 4; i++) {
        agent[i] = dial(agent_path);
        settle(&fixture);
    }
    /* The first speaks, so the second is the quietest. */
    g_assert_true(g_output_stream_write_all(
        g_io_stream_get_output_stream(G_IO_STREAM(agent[0])), "\n", 1, NULL,
        NULL, NULL));
    settle(&fixture);
    for (i = 0; i < 4; i++)
        g_assert_true(is_open(agent[i]));

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);
    for (i = 4; i < 6; i++) {
        agent[i] = dial(agent_path);
        settle(&fixture);
    }
    g_log_set_always_fatal(fatal);

    g_assert_true(is_open(agent[0]));
    g_assert_false(is_open(agent[1]));
    g_assert_false(is_open(agent[2]));
    g_assert_true(is_open(agent[3]));
    g_assert_true(is_open(agent[4]));
    g_assert_true(is_open(agent[5]));
    g_assert_cmpuint(clawt_ipc_server_count_clients(fixture.server), ==, 4);

    for (i = 0; i < 8; i++) {
        owner[i] = dial(fixture.path);
        settle(&fixture);
    }
    for (i = 0; i < 8; i++)
        g_assert_true(is_open(owner[i]));

    for (i = 0; i < 6; i++)
        g_object_unref(agent[i]);
    for (i = 0; i < 8; i++)
        g_object_unref(owner[i]);
    settle(&fixture);
    fixture_teardown(&fixture);
}

/* One that waits for its answer is quiet, and is not the one to go. */
static void
test_one_that_waits_is_kept(void)
{
    static const gchar *const frame =
        "{\"v\":1,\"id\":\"q\",\"kind\":\"test.hold\"}\n";
    Fixture fixture;
    g_autofree gchar *agent_path = NULL;
    GSocketConnection *agent[5];
    GLogLevelFlags fatal;
    guint i;

    fixture_setup(&fixture);
    agent_path = g_build_filename(fixture.dir, "a.sock", NULL);
    clawt_ipc_server_set_agent_connections(fixture.server, 2);
    g_assert_true(clawt_ipc_server_add_agent_socket(fixture.server, "a",
                                                    agent_path, NULL));

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);
    agent[0] = dial(agent_path);
    settle(&fixture);
    g_assert_true(g_output_stream_write_all(
        g_io_stream_get_output_stream(G_IO_STREAM(agent[0])), frame,
        strlen(frame), NULL, NULL, NULL));
    settle(&fixture);
    g_assert_nonnull(fixture.held);

    for (i = 1; i < 4; i++) {
        agent[i] = dial(agent_path);
        settle(&fixture);
    }
    g_assert_true(is_open(agent[0]));
    g_assert_false(is_open(agent[1]));
    g_assert_false(is_open(agent[2]));
    g_assert_true(is_open(agent[3]));

    /* Answered, it is as any other: the quietest. */
    clawt_ipc_pending_respond(fixture.held, clawt_ipc_response_new(
        clawt_ipc_pending_get_request(fixture.held), NULL));
    settle(&fixture);
    agent[4] = dial(agent_path);
    settle(&fixture);
    g_log_set_always_fatal(fatal);
    g_assert_true(is_open(agent[3]));
    g_assert_true(is_open(agent[4]));
    g_assert_cmpuint(clawt_ipc_server_count_clients(fixture.server), ==, 2);

    for (i = 0; i < 5; i++)
        g_object_unref(agent[i]);
    settle(&fixture);
    fixture_teardown(&fixture);
}

/* ── Text that is not text ───────────────────────────────────────── */

static JsonNode *
payload_of(const gchar *text)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "body");
    json_builder_add_string_value(builder, text);
    json_builder_end_object(builder);
    return json_builder_get_root(builder);
}

/* Refused before it is sent, and the connection is as good as before. */
static void
test_a_request_not_in_utf8_is_refused(void)
{
    Fixture fixture;
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonNode) mended = NULL;

    fixture_setup(&fixture);
    client = client_of(&fixture);

    reply = clawt_client_request_full(client, "test.any",
                                      payload_of("caf\351"), 5, &error);
    g_assert_null(reply);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "UTF-8"));
    g_clear_error(&error);

    reply = clawt_client_request_full(client, "test.any",
                                      payload_of("caf\303\251"), 5, &error);
    g_assert_no_error(error);
    g_assert_nonnull(reply);

    /* And what the daemon sends is mended rather than dropped whole. */
    mended = clawt_client_request_full(client, "test.bytes", NULL, 5, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(json_object_get_string_member(
                        json_node_get_object(mended), "text"), ==,
                    "caf\357\277\275");

    g_clear_object(&client);
    fixture_teardown(&fixture);
}

/* A refusal that names no request ends what is waiting. */
static void
test_a_nameless_refusal_is_somebodys(void)
{
    Fixture fixture;
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;

    fixture_setup(&fixture);
    client = client_of(&fixture);

    reply = clawt_client_request_full(client, "test.nameless", NULL, 5,
                                      &error);
    g_assert_null(reply);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL);
    g_assert_nonnull(strstr(error->message, "not JSON"));

    g_clear_object(&client);
    fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/ipc-overlap/the-outer-keeps-its-connection",
                    test_the_outer_request_keeps_its_connection);
    g_test_add_func("/ipc-overlap/an-agents-connections-are-few",
                    test_an_agents_connections_are_few);
    g_test_add_func("/ipc-overlap/one-that-waits-is-kept",
                    test_one_that_waits_is_kept);
    g_test_add_func("/ipc-overlap/not-utf8-is-refused",
                    test_a_request_not_in_utf8_is_refused);
    g_test_add_func("/ipc-overlap/a-nameless-refusal",
                    test_a_nameless_refusal_is_somebodys);

    return g_test_run();
}
