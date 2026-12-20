/*
 * test-ipc-admission.c - Who may wait at the IPC door, and where its I/O runs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #767: a connection's writes and its write timer were started
 * on whatever context was thread-default at the call, so a frame pushed
 * from a stack that pushed nothing -- an event published from a
 * clawt_timeout_add_seconds() source -- completed on the global default.
 * In an embedded daemon nobody iterates that, so the first write never
 * finished and every later frame queued behind it.  Checked over a unix
 * socket, with the server on a context of its own.
 *
 * VENTURE #766: a network connection that has not said who it is was
 * allowed to stay for ever, and any number of them could.  Network
 * connections need a TCP listener, so those two are behind
 * CLAWT_TEST_INTEGRATION (`make test` opens no network socket).
 */

#include <clawtilla.h>

#include "clawt-test-util.h"

#include <gio/gunixsocketaddress.h>
#include <string.h>

#define TOKEN "test-token-0123456789abcdef0123456789abcdef"

/* A bound on iterations, so a test that would hang fails instead. */
#define MAX_TURNS (20000)

static gboolean saw_crowd_warning = FALSE;

/*
 * The listener warns that it has no certificate, and the waiting room
 * warns when it is full: both by design.  Counted here rather than fatal;
 * any other warning fails the test.
 */
static void
expected_warning(const gchar    *domain,
                 GLogLevelFlags  level,
                 const gchar    *message,
                 gpointer        user_data)
{
    (void)domain;
    (void)level;
    (void)user_data;

    if (strstr(message, "have not said who they are") != NULL)
        saw_crowd_warning = TRUE;
    else if (strstr(message, "no TLS certificate") == NULL)
        g_test_fail_printf("unexpected warning: %s", message);
}

typedef struct {
    guint          handler;
    GLogLevelFlags fatal;
} Swallow;

static void
swallow_begin(Swallow *swallow)
{
    swallow->fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR |
                                            G_LOG_LEVEL_CRITICAL);
    swallow->handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                                         expected_warning, NULL);
}

static void
swallow_end(Swallow *swallow)
{
    g_log_remove_handler(G_LOG_DOMAIN, swallow->handler);
    g_log_set_always_fatal(swallow->fatal);
}

static gboolean
integration(void)
{
    return g_getenv("CLAWT_TEST_INTEGRATION") != NULL;
}

static JsonNode *
answer_nothing(JsonNode *request, gpointer user_data)
{
    (void)user_data;

    return clawt_ipc_response_new(request, NULL);
}

static JsonNode *
small_frame(const gchar *kind)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "kind");
    json_builder_add_string_value(builder, kind);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/* How many newlines @socket has to read, without blocking. */
static guint
read_newlines(GSocket *socket)
{
    gchar buffer[4096];
    guint count = 0;
    gssize got;
    gssize i;

    while ((got = g_socket_receive(socket, buffer, sizeof buffer, NULL,
                                   NULL)) > 0) {
        for (i = 0; i < got; i++) {
            if (buffer[i] == '\n')
                count++;
        }
    }

    return count;
}

/*
 * Two frames pushed from the default context reach a client of a server
 * that runs on another one, with only the server's context iterated.
 */
static void
test_writes_run_on_the_servers_context(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtIpcServer) server = NULL;
    g_autoptr(GSocketClient) socket_client = g_socket_client_new();
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) first = small_frame("test.first");
    g_autoptr(JsonNode) second = small_frame("test.second");
    g_autofree gchar *dir = NULL;
    g_autofree gchar *socket_path = NULL;
    GSocket *socket;
    guint lines = 0;
    guint turn;

    dir = g_dir_make_tmp("clawt-admit-XXXXXX", &error);
    g_assert_no_error(error);
    socket_path = g_build_filename(dir, "d.sock", NULL);

    g_main_context_push_thread_default(context);
    server = clawt_ipc_server_new(socket_path);
    clawt_ipc_server_set_handler(server, answer_nothing, NULL, NULL);
    g_assert_true(clawt_ipc_server_start(server, &error));
    g_main_context_pop_thread_default(context);
    g_assert_no_error(error);

    address = g_unix_socket_address_new(socket_path);
    connection = g_socket_client_connect(socket_client,
                                         G_SOCKET_CONNECTABLE(address),
                                         NULL, &error);
    g_assert_no_error(error);

    for (turn = 0; turn < MAX_TURNS &&
         clawt_ipc_server_count_clients(server) == 0; turn++) {
        g_main_context_iteration(context, FALSE);
        g_usleep(100);
    }

    g_assert_cmpuint(clawt_ipc_server_count_clients(server), ==, 1);

    /*
     * From here, on the default context with nothing pushed -- as a
     * publisher reached from a clawt_timeout_add_seconds() source is.
     */
    g_assert_true(clawt_ipc_server_push_to(server, 1, first));
    g_assert_true(clawt_ipc_server_push_to(server, 1, second));

    socket = g_socket_connection_get_socket(connection);
    g_socket_set_blocking(socket, FALSE);

    for (turn = 0; turn < MAX_TURNS && lines < 2; turn++) {
        g_main_context_iteration(context, FALSE);
        lines += read_newlines(socket);
        g_usleep(100);
    }

    g_assert_cmpuint(lines, ==, 2);

    g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);

    g_main_context_push_thread_default(context);
    clawt_ipc_server_stop(server);
    g_clear_object(&server);

    while (g_main_context_iteration(context, FALSE))
        ;

    g_main_context_pop_thread_default(context);

    while (g_main_context_iteration(NULL, FALSE))
        ;

    clawt_test_remove_tree(dir);
}

typedef struct {
    gchar          *dir;
    ClawtIpcServer *server;
    guint16         port;
    Swallow         swallow;
} Listener;

static gboolean
listener_up(Listener *listener, guint hello_ms, guint max_waiting)
{
    g_autofree gchar *socket_path = NULL;
    g_autoptr(GError) error = NULL;

    swallow_begin(&listener->swallow);
    listener->dir = g_dir_make_tmp("clawt-admit-tcp-XXXXXX", NULL);
    socket_path = g_build_filename(listener->dir, "d.sock", NULL);
    listener->port = (guint16)g_random_int_range(42000, 52000);
    listener->server = clawt_ipc_server_new(socket_path);
    clawt_ipc_server_set_handler(listener->server, answer_nothing, NULL,
                                 NULL);
    clawt_ipc_server_set_token(listener->server, TOKEN);
    clawt_ipc_server_set_admission(listener->server, hello_ms, max_waiting);
    clawt_ipc_server_add_listener(listener->server, "127.0.0.1",
                                  listener->port, FALSE);

    if (!clawt_ipc_server_start(listener->server, &error)) {
        g_test_skip(error->message);
        g_clear_object(&listener->server);
        clawt_test_remove_tree(listener->dir);
        g_free(listener->dir);
        swallow_end(&listener->swallow);
        return FALSE;
    }

    return TRUE;
}

static void
listener_down(Listener *listener)
{
    clawt_ipc_server_stop(listener->server);
    g_clear_object(&listener->server);

    while (g_main_context_iteration(NULL, FALSE))
        ;

    clawt_test_remove_tree(listener->dir);
    g_free(listener->dir);
    swallow_end(&listener->swallow);
}

static GSocketConnection *
dial(Listener *listener)
{
    g_autoptr(GSocketClient) socket_client = g_socket_client_new();
    g_autoptr(GError) error = NULL;
    GSocketConnection *connection;

    connection = g_socket_client_connect_to_host(socket_client, "127.0.0.1",
                                                 listener->port, NULL,
                                                 &error);
    g_assert_no_error(error);

    return connection;
}

/* Turns the loop until the server holds @want connections, or gives up. */
static gboolean
settle_at(ClawtIpcServer *server, guint want)
{
    guint turn;

    for (turn = 0; turn < MAX_TURNS; turn++) {
        if (clawt_ipc_server_count_clients(server) == want)
            return TRUE;

        g_main_context_iteration(NULL, FALSE);
        g_usleep(200);
    }

    return clawt_ipc_server_count_clients(server) == want;
}

/* Whether the peer has hung up on @connection. */
static gboolean
hung_up(GSocketConnection *connection)
{
    GSocket *socket = g_socket_connection_get_socket(connection);
    gchar byte;
    guint turn;

    g_socket_set_blocking(socket, FALSE);

    for (turn = 0; turn < MAX_TURNS; turn++) {
        g_autoptr(GError) error = NULL;
        gssize got = g_socket_receive(socket, &byte, 1, NULL, &error);

        if (got == 0)
            return TRUE;

        if (got < 0 &&
            !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
            return TRUE;

        g_main_context_iteration(NULL, FALSE);
        g_usleep(200);
    }

    return FALSE;
}

/* A network connection that never says hello is dropped at the deadline. */
static void
test_a_silent_network_connection_is_dropped(void)
{
    Listener listener = { 0 };
    g_autoptr(GSocketConnection) silent = NULL;

    if (!integration()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    if (!listener_up(&listener, 150, 0))
        return;

    silent = dial(&listener);
    g_assert_true(settle_at(listener.server, 1));
    g_assert_true(settle_at(listener.server, 0));
    g_assert_true(hung_up(silent));

    g_io_stream_close(G_IO_STREAM(silent), NULL, NULL);
    listener_down(&listener);
}

typedef struct {
    gboolean done;
    gboolean ok;
} Outcome;

static void
on_connected(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Outcome *outcome = user_data;

    outcome->ok = clawt_client_connect_finish(CLAWT_CLIENT(source), result,
                                              NULL);
    outcome->done = TRUE;
}

/*
 * Past the number allowed to wait, the one that has waited longest makes
 * room -- and a real client, which says hello at once, still gets in.
 */
static void
test_the_waiting_room_is_bounded(void)
{
    Listener listener = { 0 };
    g_autoptr(GSocketConnection) first = NULL;
    g_autoptr(GSocketConnection) second = NULL;
    g_autoptr(GSocketConnection) third = NULL;
    g_autoptr(ClawtClient) client = NULL;
    Outcome outcome = { FALSE, FALSE };
    guint turn;

    if (!integration()) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    if (!listener_up(&listener, 60 * 1000, 2))
        return;

    first = dial(&listener);
    g_assert_true(settle_at(listener.server, 1));
    second = dial(&listener);
    g_assert_true(settle_at(listener.server, 2));

    saw_crowd_warning = FALSE;
    third = dial(&listener);

    for (turn = 0; turn < MAX_TURNS && !saw_crowd_warning; turn++) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(200);
    }

    g_assert_true(saw_crowd_warning);
    g_assert_true(settle_at(listener.server, 2));
    g_assert_cmpuint(clawt_ipc_server_count_clients(listener.server), ==, 2);
    g_assert_true(hung_up(first));

    client = clawt_client_new_tcp("127.0.0.1", listener.port, TOKEN);
    clawt_client_connect_async(client, NULL, on_connected, &outcome);

    for (turn = 0; turn < MAX_TURNS && !outcome.done; turn++) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(200);
    }

    g_assert_true(outcome.done);
    g_assert_true(outcome.ok);

    clawt_client_disconnect(client);
    g_io_stream_close(G_IO_STREAM(first), NULL, NULL);
    g_io_stream_close(G_IO_STREAM(second), NULL, NULL);
    g_io_stream_close(G_IO_STREAM(third), NULL, NULL);
    listener_down(&listener);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/ipc-admission/writes-on-the-servers-context",
                    test_writes_run_on_the_servers_context);
    g_test_add_func("/ipc-admission/silent-connection-dropped",
                    test_a_silent_network_connection_is_dropped);
    g_test_add_func("/ipc-admission/waiting-room-bounded",
                    test_the_waiting_room_is_bounded);

    return g_test_run();
}
