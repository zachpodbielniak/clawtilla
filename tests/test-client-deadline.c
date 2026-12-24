/*
 * test-client-deadline.c - A synchronous request ends at its deadline
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clawt_client_request_full() waits by iterating its context, blocking,
 * until the reply arrives or the deadline passes.  It used to look at the
 * clock only after something on that context woke it -- and on a context
 * that holds nothing but the client's own reader (the CLI, the policy
 * hook, the MCP bridge) nothing did, so a daemon that took the request
 * and never answered held the caller for ever, whatever timeout it asked
 * for.  These tests run the client against a fake daemon on a unix socket
 * that answers the hello and then sits on the request.
 *
 * Every test arms alarm() as its own outer bound: the default action
 * ends the process, which fails the test, instead of hanging the suite.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <unistd.h>

/* ── A daemon that takes the request and does not answer ──────────── */

typedef enum {
    FAKE_SILENT,    /* answers the hello, never the request */
    FAKE_LATE       /* answers the request after FAKE_LATE_MS */
} FakeMode;

#define FAKE_LATE_MS (300)

typedef struct {
    FakeMode  mode;
    gchar    *dir;
    gchar    *path;
    GSocket  *listener;
    GThread  *thread;
    GMutex    lock;
    GCond     cond;
    gboolean  saw_request;
    gboolean  stop;
} FakeDaemon;

/* Writes one frame as a line; a peer that has gone is not an error here. */
static void
fake_send(GOutputStream *out, JsonNode *frame)
{
    g_autofree gchar *line = clawt_ipc_frame_to_line(frame);

    g_output_stream_write_all(out, line, strlen(line), NULL, NULL, NULL);
}

/* Whether the fake has read the request, under its lock. */
static gboolean
fake_saw_request(FakeDaemon *fake)
{
    gboolean value;

    g_mutex_lock(&fake->lock);
    value = fake->saw_request;
    g_mutex_unlock(&fake->lock);

    return value;
}

/* Blocks the fake's thread until the test is done with it. */
static void
fake_hold(FakeDaemon *fake)
{
    g_mutex_lock(&fake->lock);
    while (!fake->stop)
        g_cond_wait(&fake->cond, &fake->lock);
    g_mutex_unlock(&fake->lock);
}

/*
 * Accepts by polling, so a client that never connects leaves a thread
 * the test can still stop and join.
 */
static GSocket *
fake_accept(FakeDaemon *fake)
{
    for (;;) {
        gboolean stop;
        GSocket *client;

        g_mutex_lock(&fake->lock);
        stop = fake->stop;
        g_mutex_unlock(&fake->lock);
        if (stop)
            return NULL;

        if (!g_socket_condition_timed_wait(fake->listener, G_IO_IN,
                                           100 * G_TIME_SPAN_MILLISECOND,
                                           NULL, NULL))
            continue;

        client = g_socket_accept(fake->listener, NULL, NULL);
        if (client != NULL) {
            g_socket_set_blocking(client, TRUE);
            return client;
        }
    }
}

/*
 * One connection: the hello is answered, the request is read and then
 * either never answered or answered late, and the connection is held
 * open until the test stops the fake -- so the client's reader sees
 * neither a reply nor a hang-up, which is the case that used to wait.
 */
static gpointer
fake_daemon_thread(gpointer data)
{
    FakeDaemon *fake = data;
    g_autoptr(GSocket) socket = fake_accept(fake);
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GDataInputStream) in = NULL;
    GOutputStream *out;
    g_autofree gchar *hello_line = NULL;
    g_autofree gchar *request_line = NULL;
    g_autoptr(JsonNode) hello = NULL;
    g_autoptr(JsonNode) request = NULL;

    if (socket == NULL)
        return NULL;

    connection = g_socket_connection_factory_create_connection(socket);
    in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(connection)));
    out = g_io_stream_get_output_stream(G_IO_STREAM(connection));

    hello_line = g_data_input_stream_read_line(in, NULL, NULL, NULL);
    hello = hello_line != NULL ? clawt_ipc_frame_from_line(hello_line, NULL) : NULL;
    if (hello == NULL)
        return NULL;

    {
        g_autoptr(JsonNode) reply = clawt_ipc_response_new(
            hello, clawt_ipc_payload_new(NULL, NULL));

        fake_send(out, reply);
    }

    request_line = g_data_input_stream_read_line(in, NULL, NULL, NULL);
    request = request_line != NULL ? clawt_ipc_frame_from_line(request_line, NULL) : NULL;
    if (request == NULL)
        return NULL;

    g_mutex_lock(&fake->lock);
    fake->saw_request = TRUE;
    g_mutex_unlock(&fake->lock);

    if (fake->mode == FAKE_LATE) {
        g_autoptr(JsonNode) reply = NULL;

        g_usleep(FAKE_LATE_MS * G_TIME_SPAN_MILLISECOND);
        reply = clawt_ipc_response_new(request,
                                       clawt_ipc_payload_new("answer", "late", NULL));
        fake_send(out, reply);
    }

    fake_hold(fake);

    return NULL;
}

static FakeDaemon *
fake_daemon_start(FakeMode mode)
{
    FakeDaemon *fake = g_new0(FakeDaemon, 1);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSocketAddress) address = NULL;

    fake->mode = mode;
    fake->dir = g_dir_make_tmp("clawt-deadline-XXXXXX", &error);
    g_assert_no_error(error);
    fake->path = g_build_filename(fake->dir, "daemon.sock", NULL);
    g_mutex_init(&fake->lock);
    g_cond_init(&fake->cond);

    fake->listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                                  G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error(error);
    address = g_unix_socket_address_new(fake->path);
    g_assert_true(g_socket_bind(fake->listener, address, TRUE, &error));
    g_assert_true(g_socket_listen(fake->listener, &error));
    g_assert_no_error(error);
    g_socket_set_blocking(fake->listener, FALSE);

    fake->thread = g_thread_new("fake-daemon", fake_daemon_thread, fake);

    return fake;
}

static void
fake_daemon_stop(FakeDaemon *fake)
{
    g_mutex_lock(&fake->lock);
    fake->stop = TRUE;
    g_cond_broadcast(&fake->cond);
    g_mutex_unlock(&fake->lock);

    g_thread_join(fake->thread);
    g_socket_close(fake->listener, NULL);
    g_object_unref(fake->listener);
    g_mutex_clear(&fake->lock);
    g_cond_clear(&fake->cond);
    clawt_test_remove_tree(fake->dir);
    g_free(fake->path);
    g_free(fake->dir);
    g_free(fake);
}

/* ── The tests ────────────────────────────────────────────────────── */

/*
 * A daemon that took the request and never answered: the request ends
 * with CLAWT_ERROR_TIMEOUT at its deadline -- not before it, and not
 * whenever something else happens to wake the context, because here
 * nothing else does.  The upper bound is loose on purpose: it only has
 * to tell "at the deadline" from "never", and a loaded machine is slow.
 */
static void
test_silent_daemon_times_out(void)
{
    FakeDaemon *fake = fake_daemon_start(FAKE_SILENT);
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    gint64 started;
    gint64 elapsed_ms;

    g_main_context_push_thread_default(context);
    alarm(30);

    client = clawt_client_new(fake->path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    started = g_get_monotonic_time();
    reply = clawt_client_request_full(client, "policy.check",
                                      clawt_ipc_payload_new("tool", "Bash", NULL),
                                      1, &error);
    elapsed_ms = (g_get_monotonic_time() - started) / 1000;

    alarm(0);
    g_test_message("request ended after %" G_GINT64_FORMAT " ms", elapsed_ms);
    g_assert_null(reply);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT);
    g_assert_cmpint(elapsed_ms, >=, 1000);
    g_assert_cmpint(elapsed_ms, <, 10000);
    g_assert_true(fake_saw_request(fake));

    clawt_client_disconnect(client);

    /*
     * The disconnect cancels the read, but the cancelled read finishes on
     * this context, and until it has the task holds the client and the
     * context holds the task: both leaked, which LeakSanitizer reports.
     */
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
    fake_daemon_stop(fake);
}

/*
 * A reply that comes before the deadline is still the answer: the timer
 * only wakes the wait, it does not end it early.  And once the request
 * is over the timer is gone from the context -- a source left behind
 * would wake every later iteration of a caller's own loop.
 */
static void
test_late_reply_before_deadline(void)
{
    FakeDaemon *fake = fake_daemon_start(FAKE_LATE);
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;

    g_main_context_push_thread_default(context);
    alarm(30);

    client = clawt_client_new(fake->path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    reply = clawt_client_request_full(client, "task.show",
                                      clawt_ipc_payload_new("id", "t-1", NULL),
                                      5, &error);

    alarm(0);
    g_assert_no_error(error);
    g_assert_nonnull(reply);
    g_assert_true(JSON_NODE_HOLDS_OBJECT(reply));
    g_assert_cmpstr(clawt_ipc_payload_string(json_node_get_object(reply), "answer"),
                    ==, "late");

    /*
     * Nothing left to dispatch: a timer still attached would be ready
     * after its interval and make this TRUE, so wait past the 5 s it
     * was given before asking.
     */
    g_usleep(5500 * G_TIME_SPAN_MILLISECOND);
    g_assert_false(g_main_context_pending(context));

    clawt_client_disconnect(client);

    /*
     * The disconnect cancels the read, but the cancelled read finishes on
     * this context, and until it has the task holds the client and the
     * context holds the task: both leaked, which LeakSanitizer reports.
     */
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
    fake_daemon_stop(fake);
}

/* Closes the client and drops the last reference while a request waits. */
static gboolean
drop_the_client(gpointer user_data)
{
    ClawtClient **slot = user_data;

    clawt_client_disconnect(*slot);
    g_clear_object(slot);

    /*
     * And something of its own that waits, as the first request to the
     * new daemon does: the closed one's read ends in here, and that was
     * the last thing holding the client.
     */
    while (g_main_context_iteration(g_main_context_get_thread_default(), FALSE))
        ;

    return G_SOURCE_REMOVE;
}

/*
 * The wait iterates the caller's loop, and something on that loop may
 * close the client and let go of it: the GTK client switching to another
 * daemon does.  The request went on reading a freed client.  It keeps
 * its own hold now, so it ends with an error, and the client goes when
 * the request has returned -- not later, which would be a leak instead.
 */
static void
test_client_dropped_during_the_wait(void)
{
    FakeDaemon *fake = fake_daemon_start(FAKE_LATE);
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(GSource) drop = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    ClawtClient *client;
    gpointer watched;

    g_main_context_push_thread_default(context);
    alarm(30);

    client = clawt_client_new(fake->path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);
    watched = client;
    g_object_add_weak_pointer(G_OBJECT(client), &watched);

    drop = g_timeout_source_new(FAKE_LATE_MS / 6);
    g_source_set_callback(drop, drop_the_client, &client, NULL);
    g_source_attach(drop, context);

    reply = clawt_client_request_full(client, "task.show",
                                      clawt_ipc_payload_new("id", "t-1", NULL),
                                      5, &error);

    alarm(0);
    g_assert_null(client);
    g_assert_null(reply);
    g_assert_nonnull(error);

    /* the cancelled read ends on the context, and held the client too */
    while (g_main_context_iteration(context, FALSE))
        ;
    g_assert_null(watched);

    g_main_context_pop_thread_default(context);
    fake_daemon_stop(fake);
}

typedef struct {
    gboolean  done;
    GError   *error;
} AsyncEnd;

static void
on_async_end(GObject *source, GAsyncResult *result, gpointer user_data)
{
    AsyncEnd *end = user_data;
    g_autoptr(JsonNode) reply = NULL;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
                                        &end->error);
    end->done = TRUE;
}

static gpointer
cancel_thread(gpointer data)
{
    g_cancellable_cancel(G_CANCELLABLE(data));

    return NULL;
}

/*
 * A request cancelled from another thread ends on the client's own
 * context with CLAWT_ERROR_CANCELLED.  The cancel handler runs on the
 * cancelling thread, and used to take a strong reference on the client
 * there -- which, dropped last, would finalize the client off its own
 * thread (VENTURE #627).  It now takes none: the end it schedules
 * shares the handler's record and its hold on the client's context.
 */
static void
test_cancel_from_another_thread(void)
{
    FakeDaemon *fake = fake_daemon_start(FAKE_SILENT);
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    g_autoptr(GError) error = NULL;
    AsyncEnd end = { FALSE, NULL };
    GThread *thread;

    g_main_context_push_thread_default(context);
    alarm(30);

    client = clawt_client_new(fake->path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    clawt_client_request_async_full(client, "policy.check",
                                    clawt_ipc_payload_new("tool", "Bash", NULL),
                                    20, cancel, on_async_end, &end);

    /* Registered by the call itself: the cancel has a request to end. */
    thread = g_thread_new("canceller", cancel_thread, cancel);
    g_thread_join(thread);
    g_assert_false(end.done);

    while (!end.done)
        g_main_context_iteration(context, TRUE);

    alarm(0);
    g_assert_error(end.error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED);
    g_clear_error(&end.error);

    clawt_client_disconnect(client);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
    fake_daemon_stop(fake);
}

gint
main(gint argc, gchar *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/client-deadline/silent-daemon-times-out",
                    test_silent_daemon_times_out);
    g_test_add_func("/client-deadline/late-reply-before-deadline",
                    test_late_reply_before_deadline);
    g_test_add_func("/client-deadline/client-dropped-during-the-wait",
                    test_client_dropped_during_the_wait);
    g_test_add_func("/client-deadline/cancel-from-another-thread",
                    test_cancel_from_another_thread);

    return g_test_run();
}
