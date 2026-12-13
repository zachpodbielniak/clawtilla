/*
 * test-client-write-stall.c - A peer that stops reading never holds the loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every request a ClawtClient sends used to be written with a blocking
 * g_output_stream_write_all() on the caller's context.  A peer that
 * accepts the connection and then stops reading -- a federation peer
 * that suspends mid-TCP, for one -- lets the send buffer fill, and from
 * then on the next request blocks the whole main loop until the kernel
 * gives up.  On 2026-12-01 that held clawtillad's loop for over five
 * minutes while the only federation peer was being suspended: no status
 * answers, every agent's tools blocked, in-flight turns drained.
 *
 * These tests run the client against a fake peer on a unix socket that
 * answers the hello and then never reads again.  Every test arms
 * alarm() as its own outer bound, so a regression fails instead of
 * hanging the suite.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <unistd.h>

/*
 * Enough to fill any unix socket's buffers several times over: a few
 * hundred KiB on Linux by default, both ends together.
 */
#define BLOB_BYTES     (64 * 1024)
#define REQUEST_COUNT  (64)

/* How long the stalled peer holds the connection before hanging up. */
#define STALL_MS       (3000)

typedef enum {
    PEER_HANG_UP_LATER,   /* stops reading, closes after STALL_MS */
    PEER_HOLD,            /* stops reading, holds until the test ends */
    PEER_SLOW             /* reads slowly but steadily, then answers */
} PeerMode;

/* The slow peer: SLOW_CHUNK bytes every SLOW_PAUSE_MS. */
#define SLOW_CHUNK     (32 * 1024)
#define SLOW_PAUSE_MS  (20)

/* One frame big enough to take the slow peer about a second and a half. */
#define BIG_BYTES      (2 * 1024 * 1024)

typedef struct {
    PeerMode  mode;
    gchar    *dir;
    gchar    *path;
    GSocket  *listener;
    GThread  *thread;
    GMutex    lock;
    GCond     cond;
    gboolean  stop;
} StalledPeer;

static void
peer_send(GOutputStream *out, JsonNode *frame)
{
    g_autofree gchar *line = clawt_ipc_frame_to_line(frame);

    g_output_stream_write_all(out, line, strlen(line), NULL, NULL, NULL);
}

/* Waits until the test stops the peer, or `ms' pass if positive. */
static void
peer_hold(StalledPeer *peer, gint ms)
{
    gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

    g_mutex_lock(&peer->lock);
    while (!peer->stop) {
        if (ms <= 0) {
            g_cond_wait(&peer->cond, &peer->lock);
        } else if (!g_cond_wait_until(&peer->cond, &peer->lock, until)) {
            break;
        }
    }
    g_mutex_unlock(&peer->lock);
}

static GSocket *
peer_accept(StalledPeer *peer)
{
    for (;;) {
        gboolean stop;
        GSocket *client;

        g_mutex_lock(&peer->lock);
        stop = peer->stop;
        g_mutex_unlock(&peer->lock);
        if (stop)
            return NULL;

        if (!g_socket_condition_timed_wait(peer->listener, G_IO_IN,
                                           100 * G_TIME_SPAN_MILLISECOND,
                                           NULL, NULL))
            continue;

        client = g_socket_accept(peer->listener, NULL, NULL);
        if (client != NULL) {
            g_socket_set_blocking(client, TRUE);
            return client;
        }
    }
}

/*
 * Answers the hello and then reads nothing more, ever: the client's
 * writes fill the socket's buffers and then stop going anywhere.
 */
static gpointer
peer_thread(gpointer data)
{
    StalledPeer *peer = data;
    g_autoptr(GSocket) socket = peer_accept(peer);
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GDataInputStream) in = NULL;
    GOutputStream *out;
    g_autofree gchar *hello_line = NULL;
    g_autoptr(JsonNode) hello = NULL;
    g_autoptr(JsonNode) reply = NULL;

    if (socket == NULL)
        return NULL;

    connection = g_socket_connection_factory_create_connection(socket);
    in = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(connection)));
    out = g_io_stream_get_output_stream(G_IO_STREAM(connection));

    hello_line = g_data_input_stream_read_line(in, NULL, NULL, NULL);
    hello = hello_line != NULL
            ? clawt_ipc_frame_from_line(hello_line, NULL) : NULL;
    if (hello == NULL)
        return NULL;

    reply = clawt_ipc_response_new(hello, clawt_ipc_payload_new(NULL, NULL));
    peer_send(out, reply);

    if (peer->mode == PEER_SLOW) {
        g_autoptr(GString) line = g_string_new(NULL);
        g_autofree gchar *chunk = g_malloc(SLOW_CHUNK);
        g_autoptr(JsonNode) request = NULL;
        g_autoptr(JsonNode) answer = NULL;

        while (memchr(line->str, '\n', line->len) == NULL) {
            gssize n = g_input_stream_read(G_INPUT_STREAM(in), chunk,
                                           SLOW_CHUNK, NULL, NULL);

            if (n <= 0)
                return NULL;
            g_string_append_len(line, chunk, n);
            g_usleep(SLOW_PAUSE_MS * G_TIME_SPAN_MILLISECOND);
        }

        g_string_truncate(line, (gsize)((gchar *)memchr(line->str, '\n',
                                                        line->len) - line->str));
        request = clawt_ipc_frame_from_line(line->str, NULL);
        if (request == NULL)
            return NULL;
        answer = clawt_ipc_response_new(
            request, clawt_ipc_payload_new("answer", "all of it", NULL));
        peer_send(out, answer);
    }

    peer_hold(peer, peer->mode == PEER_HANG_UP_LATER ? STALL_MS : 0);
    g_socket_close(socket, NULL);

    return NULL;
}

static StalledPeer *
peer_start(PeerMode mode)
{
    StalledPeer *peer = g_new0(StalledPeer, 1);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSocketAddress) address = NULL;

    peer->mode = mode;
    peer->dir = g_dir_make_tmp("clawt-write-stall-XXXXXX", &error);
    g_assert_no_error(error);
    peer->path = g_build_filename(peer->dir, "peer.sock", NULL);
    g_mutex_init(&peer->lock);
    g_cond_init(&peer->cond);

    peer->listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                                  G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error(error);
    address = g_unix_socket_address_new(peer->path);
    g_assert_true(g_socket_bind(peer->listener, address, TRUE, &error));
    g_assert_true(g_socket_listen(peer->listener, &error));
    g_assert_no_error(error);
    g_socket_set_blocking(peer->listener, FALSE);

    peer->thread = g_thread_new("stalled-peer", peer_thread, peer);

    return peer;
}

static void
peer_stop(StalledPeer *peer)
{
    g_mutex_lock(&peer->lock);
    peer->stop = TRUE;
    g_cond_broadcast(&peer->cond);
    g_mutex_unlock(&peer->lock);

    g_thread_join(peer->thread);
    g_socket_close(peer->listener, NULL);
    g_object_unref(peer->listener);
    g_mutex_clear(&peer->lock);
    g_cond_clear(&peer->cond);
    clawt_test_remove_tree(peer->dir);
    g_free(peer->path);
    g_free(peer->dir);
    g_free(peer);
}

/* ── Requests in flight ───────────────────────────────────────────── */

typedef struct {
    guint answered;
    guint failed_not_connected;
    guint named_the_stall;      /* failed saying the write made no progress */
} Outcomes;

static void
on_request_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Outcomes *outcomes = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
    outcomes->answered++;

    if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED))
        outcomes->failed_not_connected++;

    /*
     * The caller is told why: not "the daemon closed the connection",
     * which it did not, but the stall that made this side give up.
     */
    if (error != NULL && strstr(error->message, "made no progress") != NULL)
        outcomes->named_the_stall++;
}

/*
 * Counts the stall warning and lets it through without failing the
 * test.  g_test_expect_message() would make every *other* message fatal
 * too (AGENTS.md, "In tests"), so the warning is swallowed here instead.
 */
static void
count_stall_warning(const gchar    *log_domain,
                    GLogLevelFlags  log_level,
                    const gchar    *message,
                    gpointer        user_data)
{
    guint *warnings = user_data;

    if (strstr(message, "made no progress for 300 ms") != NULL)
        (*warnings)++;
}

/* Queues REQUEST_COUNT large requests; returns how long that took, ms. */
static gint64
send_many(ClawtClient *client, Outcomes *outcomes)
{
    g_autofree gchar *blob = g_malloc(BLOB_BYTES + 1);
    gint64 started = g_get_monotonic_time();
    guint i;

    memset(blob, 'x', BLOB_BYTES);
    blob[BLOB_BYTES] = '\0';

    for (i = 0; i < REQUEST_COUNT; i++)
        clawt_client_request_async(client, "fed.transcript",
                                   clawt_ipc_payload_new("blob", blob, NULL),
                                   NULL, on_request_done, outcomes);

    return (g_get_monotonic_time() - started) / 1000;
}

static gboolean
set_flag(gpointer user_data)
{
    *(gboolean *)user_data = TRUE;

    return G_SOURCE_REMOVE;
}

/* Iterates `context' until every request is answered or `ms' pass. */
static void
iterate_until_answered(GMainContext *context, Outcomes *outcomes, gint ms)
{
    gboolean expired = FALSE;
    GSource *timer = g_timeout_source_new((guint)ms);

    g_source_set_callback(timer, set_flag, &expired, NULL);
    g_source_attach(timer, context);

    while (outcomes->answered < REQUEST_COUNT && !expired)
        g_main_context_iteration(context, TRUE);

    g_source_destroy(timer);
    g_source_unref(timer);
}

static void
on_disconnected(ClawtClient *client, gpointer user_data)
{
    (void)client;
    (*(guint *)user_data)++;
}

/* ── The tests ────────────────────────────────────────────────────── */

/*
 * Requests to a peer that stopped reading go out without waiting for
 * it: queueing four MiB to a socket whose buffers hold a few hundred
 * KiB returns at once, and a timer on the same context still fires on
 * time.  Before the fix the first request to find the buffer full
 * blocked inside g_output_stream_write_all() until the peer hung up.
 *
 * clawt-test: serial /client-write-stall/loop-keeps-turning
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_loop_keeps_turning(void)
{
    StalledPeer *peer = peer_start(PEER_HANG_UP_LATER);
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    Outcomes outcomes = { 0, 0, 0 };
    gboolean ticked = FALSE;
    gint64 queued_ms;
    gint64 started;
    gint64 tick_ms;
    GSource *tick;

    g_main_context_push_thread_default(context);
    alarm(60);

    client = clawt_client_new(peer->path);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    queued_ms = send_many(client, &outcomes);
    g_test_message("queueing %d requests took %" G_GINT64_FORMAT " ms",
                   REQUEST_COUNT, queued_ms);
    g_assert_cmpint(queued_ms, <, 1000);

    /* A 100 ms timer on the same context fires near 100 ms. */
    started = g_get_monotonic_time();
    tick = g_timeout_source_new(100);
    g_source_set_callback(tick, set_flag, &ticked, NULL);
    g_source_attach(tick, context);
    while (!ticked)
        g_main_context_iteration(context, TRUE);
    g_source_unref(tick);
    tick_ms = (g_get_monotonic_time() - started) / 1000;
    g_test_message("a 100 ms timer fired after %" G_GINT64_FORMAT " ms",
                   tick_ms);
    g_assert_cmpint(tick_ms, <, 1000);

    /*
     * When the peer hangs up, every request still waiting is failed as
     * not connected -- none is left for ever.
     */
    iterate_until_answered(context, &outcomes, STALL_MS + 10000);
    alarm(0);
    g_assert_cmpuint(outcomes.answered, ==, REQUEST_COUNT);
    g_assert_cmpuint(outcomes.failed_not_connected, ==, REQUEST_COUNT);
    g_assert_false(clawt_client_is_connected(client));

    clawt_client_disconnect(client);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
    peer_stop(peer);
}

/*
 * A peer that stops reading and never hangs up is let go at the write
 * timeout: the connection is dropped, ::disconnected is emitted, and
 * every request waiting on it is failed as not connected, saying the
 * write made no progress.  That NOT_CONNECTED failure is what marks a
 * federation link offline (clawt-fed-link.c).
 */
static void
test_stalled_write_drops_connection(void)
{
    StalledPeer *peer = peer_start(PEER_HOLD);
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    Outcomes outcomes = { 0, 0, 0 };
    guint disconnects = 0;
    guint warnings = 0;
    guint handler;
    GLogLevelFlags fatal;
    gint64 started;
    gint64 elapsed_ms;

    g_main_context_push_thread_default(context);
    alarm(60);

    client = clawt_client_new(peer->path);
    clawt_client_set_write_timeout(client, 300);
    g_signal_connect(client, "disconnected", G_CALLBACK(on_disconnected),
                     &disconnects);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    fatal = g_log_set_always_fatal(0);
    handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                                count_stall_warning, &warnings);
    started = g_get_monotonic_time();
    send_many(client, &outcomes);
    iterate_until_answered(context, &outcomes, 10000);
    g_log_remove_handler(G_LOG_DOMAIN, handler);
    g_log_set_always_fatal(fatal);
    g_assert_cmpuint(warnings, ==, 1);
    elapsed_ms = (g_get_monotonic_time() - started) / 1000;
    alarm(0);

    g_test_message("stalled requests failed after %" G_GINT64_FORMAT " ms",
                   elapsed_ms);
    g_assert_cmpuint(outcomes.answered, ==, REQUEST_COUNT);
    g_assert_cmpuint(outcomes.failed_not_connected, ==, REQUEST_COUNT);
    g_assert_cmpuint(outcomes.named_the_stall, ==, REQUEST_COUNT);
    g_assert_cmpuint(disconnects, ==, 1);
    g_assert_false(clawt_client_is_connected(client));
    g_assert_cmpint(elapsed_ms, >=, 300);
    g_assert_cmpint(elapsed_ms, <, 5000);

    clawt_client_disconnect(client);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
    peer_stop(peer);
}

/*
 * The bound is on a peer taking nothing, not on how long a frame takes:
 * a frame that needs far longer than the timeout to go out, to a peer
 * that keeps reading, is delivered and answered.
 */
static void
test_slow_peer_is_not_dropped(void)
{
    StalledPeer *peer = peer_start(PEER_SLOW);
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *blob = g_malloc(BIG_BYTES + 1);
    guint disconnects = 0;
    gint64 started;
    gint64 elapsed_ms;

    g_main_context_push_thread_default(context);
    alarm(60);

    client = clawt_client_new(peer->path);
    clawt_client_set_write_timeout(client, 300);
    g_signal_connect(client, "disconnected", G_CALLBACK(on_disconnected),
                     &disconnects);
    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    memset(blob, 'x', BIG_BYTES);
    blob[BIG_BYTES] = '\0';

    started = g_get_monotonic_time();
    reply = clawt_client_request_full(client, "fed.transcript",
                                      clawt_ipc_payload_new("blob", blob,
                                                            NULL),
                                      30, &error);
    elapsed_ms = (g_get_monotonic_time() - started) / 1000;
    alarm(0);

    g_test_message("a %d byte frame to a slow peer was answered after %"
                   G_GINT64_FORMAT " ms", BIG_BYTES, elapsed_ms);
    g_assert_no_error(error);
    g_assert_nonnull(reply);
    g_assert_cmpstr(clawt_ipc_payload_string(json_node_get_object(reply),
                                             "answer"), ==, "all of it");
    g_assert_cmpuint(disconnects, ==, 0);
    g_assert_true(clawt_client_is_connected(client));
    g_assert_cmpint(elapsed_ms, >, 300);

    clawt_client_disconnect(client);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
    peer_stop(peer);
}

gint
main(gint argc, gchar *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/client-write-stall/loop-keeps-turning",
                    test_loop_keeps_turning);
    g_test_add_func("/client-write-stall/stalled-write-drops-connection",
                    test_stalled_write_drops_connection);
    g_test_add_func("/client-write-stall/slow-peer-is-not-dropped",
                    test_slow_peer_is_not_dropped);

    return g_test_run();
}
