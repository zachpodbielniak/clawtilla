/*
 * test-event-epoch.c - A cursor means something only on the bus it came from
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #749.  Event cursors count from 1 in every daemon.  A client
 * that held cursor 5000 and reconnected to a daemon that had restarted
 * and published ten events was "at or beyond the newest event", which the
 * replay read as having missed nothing: `resumed: true`, an empty replay,
 * and a window that never heard of whatever happened during the restart.
 * Now a cursor past the newest is not a resume, and the bus has an epoch
 * the client sends back, so a restart is seen even where the numbers
 * happen to line up.
 */

#include <clawtilla.h>

#include "clawt-test-util.h"

#include <string.h>

/* The bus alone: a cursor from the future is not complete. */
static void
test_a_cursor_past_the_newest_is_not_a_resume(void)
{
    g_autoptr(ClawtEventBus) bus = clawt_event_bus_new(16);
    g_autoptr(ClawtEventBus) other = clawt_event_bus_new(16);
    g_autoptr(GPtrArray) newest = NULL;
    g_autoptr(GPtrArray) future = NULL;
    g_autoptr(GPtrArray) everything = NULL;
    gboolean complete = FALSE;

    clawt_event_bus_emit(bus, "test.one", NULL);
    clawt_event_bus_emit(bus, "test.two", NULL);

    newest = clawt_event_bus_replay(bus, 2, &complete);
    g_assert_true(complete);
    g_assert_cmpuint(newest->len, ==, 0);

    future = clawt_event_bus_replay(bus, 5000, &complete);
    g_assert_false(complete);
    g_assert_cmpuint(future->len, ==, 0);

    everything = clawt_event_bus_replay(bus, 0, &complete);
    g_assert_true(complete);
    g_assert_cmpuint(everything->len, ==, 2);

    /* Two buses -- two daemon runs -- never share an epoch. */
    g_assert_nonnull(clawt_event_bus_get_epoch(bus));
    g_assert_cmpstr(clawt_event_bus_get_epoch(bus), !=,
                    clawt_event_bus_get_epoch(other));
}

static JsonNode *
answer_nothing(JsonNode *request, gpointer user_data)
{
    (void)user_data;

    return clawt_ipc_response_new(request, NULL);
}

static ClawtIpcServer *
serve(const gchar *socket_path, ClawtEventBus *bus)
{
    g_autoptr(GError) error = NULL;
    ClawtIpcServer *server = clawt_ipc_server_new(socket_path);

    clawt_ipc_server_set_handler(server, answer_nothing, NULL, NULL);
    clawt_ipc_server_attach_bus(server, bus);
    g_assert_true(clawt_ipc_server_start(server, &error));
    g_assert_no_error(error);

    return server;
}

static void
stop(ClawtIpcServer *server)
{
    clawt_ipc_server_stop(server);
    g_object_unref(server);

    while (g_main_context_iteration(NULL, FALSE))
        ;
}

/*
 * Through the daemon's own door: a client whose cursor came from one
 * daemon run, subscribing to the next, is told it did not resume --
 * though the new run's cursor is past nothing the old one numbered.
 */
static void
test_a_restarted_daemon_is_not_resumed(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-epoch-XXXXXX", NULL);
    g_autofree gchar *socket_path = g_build_filename(dir, "d.sock", NULL);
    g_autoptr(ClawtEventBus) first_bus = clawt_event_bus_new(16);
    g_autoptr(ClawtEventBus) second_bus = clawt_event_bus_new(16);
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    ClawtIpcServer *server;
    gboolean resumed = FALSE;

    clawt_event_bus_emit(first_bus, "test.one", NULL);
    clawt_event_bus_emit(first_bus, "test.two", NULL);
    clawt_event_bus_emit(first_bus, "test.three", NULL);

    server = serve(socket_path, first_bus);
    client = clawt_client_new(socket_path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);
    g_assert_true(clawt_client_subscribe(client, 0, &resumed, &error));
    g_assert_no_error(error);
    g_assert_true(resumed);

    /* Same daemon, the newest cursor: resumed, as before. */
    g_assert_true(clawt_client_subscribe(client, 3, &resumed, &error));
    g_assert_true(resumed);

    clawt_client_disconnect(client);
    stop(server);

    /* The daemon restarts, and its new bus has published once. */
    clawt_event_bus_emit(second_bus, "daemon.started", NULL);
    server = serve(socket_path, second_bus);

    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);
    g_assert_true(clawt_client_subscribe(client, 3, &resumed, &error));
    g_assert_no_error(error);
    g_assert_false(resumed);

    /*
     * And the client's cursor is the new daemon's now, so the next
     * subscribe -- with what it holds -- resumes cleanly.
     */
    g_assert_cmpuint(clawt_client_get_cursor(client), ==, 1);
    g_assert_true(clawt_client_subscribe(client,
                                         clawt_client_get_cursor(client),
                                         &resumed, &error));
    g_assert_true(resumed);

    clawt_client_disconnect(client);
    stop(server);
    clawt_test_remove_tree(dir);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/event-epoch/cursor-past-newest",
                    test_a_cursor_past_the_newest_is_not_a_resume);
    g_test_add_func("/event-epoch/restarted-daemon-not-resumed",
                    test_a_restarted_daemon_is_not_resumed);

    return g_test_run();
}
