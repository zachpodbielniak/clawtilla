/*
 * test-ipc-server-write-stall.c - A client that stops reading never holds the daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The server end of test-client-write-stall.c.  A federated fleet that
 * suspends mid-connection stops reading while the daemon is still
 * sending to it.  Two things then went wrong on the daemon's side:
 *
 *  - nothing bounded how long a write could make no progress, so the
 *    client stayed listed as connected until its queue grew past the
 *    17 MiB cap; and
 *  - the close that followed closed the TLS stream before the socket,
 *    and a TLS close sends a close-notify: a blocking write, on the
 *    daemon's only loop, into a send buffer that was already full.  It
 *    waited for the kernel's retransmit timeout -- about fifteen
 *    minutes -- and every tool call of every agent waited behind it.
 *
 * Each test drives a real ClawtIpcServer from a peer thread and asserts
 * on an unrelated timer on the daemon's loop still being dispatched,
 * which is the property that matters (AGENTS.md, "An IPC handler must
 * not wait on the network").  Every test arms alarm() as its outer
 * bound, so a regression fails instead of hanging the suite.  The TLS
 * test needs a loopback socket, so it runs under CLAWT_TEST_INTEGRATION.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <unistd.h>

#define TOKEN "test-token-0123456789abcdef0123456789abcdef"

/* The write-progress bound the tests set, in place of thirty seconds. */
#define TIMEOUT_MS      (300)

/*
 * What a stalled peer asks for: eight replies of a MiB each, far more
 * than any socket's buffers hold and far less than the queue cap, so a
 * drop can only have come from the write-progress timer.
 */
#define STALL_REPLY_BYTES  (1024 * 1024)
#define STALL_REQUESTS     (8)

/*
 * What a slow peer asks for, and how it reads: two MiB at 32 KiB every
 * 20 ms is over a second of steady progress -- several timeouts long.
 */
#define SLOW_REPLY_BYTES   (256 * 1024)
#define SLOW_REQUESTS      (8)
#define SLOW_CHUNK         (32 * 1024)
#define SLOW_PAUSE_MS      (20)

/* How long a stalled peer holds before giving up on its own. */
#define HOLD_MS            (10000)

/* A tick on the daemon's loop, and how late one may be. */
#define TICK_MS            (20)
#define MAX_TICK_GAP_MS    (1000)

#define TLS_PORT           (18794)

typedef enum {
    PEER_HOLD,   /* sends its requests and never reads again */
    PEER_SLOW    /* reads every reply, slowly but steadily */
} PeerMode;

typedef struct {
    PeerMode  mode;
    gboolean  tls;
    gchar    *path;        /* unix socket, when !tls */
    guint     requests;

    GThread  *thread;
    GMutex    lock;
    GCond     cond;
    gboolean  stop;

    /* How many reply lines a slow peer has read, under @lock. */
    guint     replies;
} Peer;

typedef struct {
    gint64 last;
    gint64 max_gap_ms;
    guint  count;
} Ticker;

/* ── The daemon side ─────────────────────────────────────────────── */

/* Answers every request with a blob of the size in @user_data. */
static JsonNode *
answer_big(JsonNode *request, gpointer user_data)
{
    gsize size = GPOINTER_TO_SIZE(user_data);
    g_autofree gchar *blob = g_malloc(size + 1);

    if (g_strcmp0(clawt_ipc_frame_get_kind(request), "test.big") != 0)
        return clawt_ipc_response_new(request, NULL);

    memset(blob, 'x', size);
    blob[size] = '\0';

    return clawt_ipc_response_new(request,
                                  clawt_ipc_payload_new("blob", blob, NULL));
}

static gboolean
on_tick(gpointer user_data)
{
    Ticker *ticker = user_data;
    gint64 now = g_get_monotonic_time();
    gint64 gap_ms = (now - ticker->last) / 1000;

    if (gap_ms > ticker->max_gap_ms)
        ticker->max_gap_ms = gap_ms;

    ticker->last = now;
    ticker->count++;

    return G_SOURCE_CONTINUE;
}

/*
 * Counts the server's stall warning and lets it through without failing
 * the test.  g_test_expect_message() would make every *other* message
 * fatal too (AGENTS.md, "In tests"), so it is swallowed here instead.
 */
static void
count_stall_warning(const gchar    *log_domain,
                    GLogLevelFlags  log_level,
                    const gchar    *message,
                    gpointer        user_data)
{
    guint *warnings = user_data;

    (void)log_domain;
    (void)log_level;

    if (strstr(message, "made no progress for 300 ms") != NULL)
        (*warnings)++;
}

static gboolean
set_flag(gpointer user_data)
{
    *(gboolean *)user_data = TRUE;

    return G_SOURCE_REMOVE;
}

/*
 * Iterates the default context until @server has @clients connected or
 * @ms pass; returns whether the count was reached.
 */
static gboolean
iterate_until_clients(ClawtIpcServer *server, guint clients, guint ms)
{
    gboolean expired = FALSE;
    guint timer = g_timeout_add(ms, set_flag, &expired);

    while (clawt_ipc_server_count_clients(server) != clients && !expired)
        g_main_context_iteration(NULL, TRUE);

    if (!expired)
        g_source_remove(timer);

    return !expired;
}

/* ── The peer ────────────────────────────────────────────────────── */

static gboolean
accept_any_certificate(GTlsConnection       *connection,
                       GTlsCertificate      *certificate,
                       GTlsCertificateFlags  errors,
                       gpointer              user_data)
{
    (void)connection;
    (void)certificate;
    (void)errors;
    (void)user_data;

    return TRUE;
}

static GIOStream *
peer_connect(Peer *peer)
{
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GIOStream) tls = NULL;

    if (!peer->tls) {
        address = g_unix_socket_address_new(peer->path);
        connection = g_socket_client_connect(client,
                                             G_SOCKET_CONNECTABLE(address),
                                             NULL, NULL);
        return connection != NULL
               ? G_IO_STREAM(g_steal_pointer(&connection)) : NULL;
    }

    connection = g_socket_client_connect_to_host(client, "127.0.0.1",
                                                 TLS_PORT, NULL, NULL);
    if (connection == NULL)
        return NULL;

    tls = g_tls_client_connection_new(G_IO_STREAM(connection), NULL, NULL);
    if (tls == NULL)
        return NULL;

    g_signal_connect(tls, "accept-certificate",
                     G_CALLBACK(accept_any_certificate), NULL);

    if (!g_tls_connection_handshake(G_TLS_CONNECTION(tls), NULL, NULL))
        return NULL;

    return g_steal_pointer(&tls);
}

static gboolean
peer_send(GOutputStream *out, JsonNode *frame)
{
    g_autofree gchar *line = clawt_ipc_frame_to_line(frame);

    return g_output_stream_write_all(out, line, strlen(line), NULL, NULL,
                                     NULL);
}

/* Waits until the test stops the peer, or HOLD_MS pass. */
static void
peer_hold(Peer *peer)
{
    gint64 until = g_get_monotonic_time() +
                   (gint64)HOLD_MS * G_TIME_SPAN_MILLISECOND;

    g_mutex_lock(&peer->lock);
    while (!peer->stop) {
        if (!g_cond_wait_until(&peer->cond, &peer->lock, until))
            break;
    }
    g_mutex_unlock(&peer->lock);
}

/* Reads until @count newlines have arrived, a chunk at a time. */
static guint
peer_read_slowly(GInputStream *in, guint count)
{
    g_autofree gchar *chunk = g_malloc(SLOW_CHUNK);
    guint lines = 0;

    while (lines < count) {
        gssize n = g_input_stream_read(in, chunk, SLOW_CHUNK, NULL, NULL);
        gssize i;

        if (n <= 0)
            break;

        for (i = 0; i < n; i++) {
            if (chunk[i] == '\n')
                lines++;
        }

        g_usleep(SLOW_PAUSE_MS * G_TIME_SPAN_MILLISECOND);
    }

    return lines;
}

static gpointer
peer_thread(gpointer data)
{
    Peer *peer = data;
    g_autoptr(GIOStream) stream = peer_connect(peer);
    g_autoptr(JsonNode) hello = NULL;
    GOutputStream *out;
    guint i;

    if (stream == NULL)
        return NULL;

    out = g_io_stream_get_output_stream(stream);

    hello = clawt_ipc_request_new("control.hello", "hello");
    clawt_ipc_frame_set_payload(hello,
                                clawt_ipc_payload_new("token", TOKEN, NULL));
    if (!peer_send(out, hello))
        return NULL;

    for (i = 0; i < peer->requests; i++) {
        g_autofree gchar *id = g_strdup_printf("r%u", i);
        g_autoptr(JsonNode) request = clawt_ipc_request_new("test.big", id);

        if (!peer_send(out, request))
            return NULL;
    }

    /* The hello's answer is one line more than the requests'. */
    if (peer->mode == PEER_SLOW) {
        guint replies = peer_read_slowly(g_io_stream_get_input_stream(stream),
                                         peer->requests + 1);

        g_mutex_lock(&peer->lock);
        peer->replies = replies;
        g_mutex_unlock(&peer->lock);
    }

    peer_hold(peer);

    return NULL;
}

static Peer *
peer_start(PeerMode mode, gboolean tls, const gchar *path, guint requests)
{
    Peer *peer = g_new0(Peer, 1);

    peer->mode = mode;
    peer->tls = tls;
    peer->path = g_strdup(path);
    peer->requests = requests;
    g_mutex_init(&peer->lock);
    g_cond_init(&peer->cond);
    peer->thread = g_thread_new("stalled-peer", peer_thread, peer);

    return peer;
}

static void
peer_stop(Peer *peer)
{
    g_mutex_lock(&peer->lock);
    peer->stop = TRUE;
    g_cond_broadcast(&peer->cond);
    g_mutex_unlock(&peer->lock);

    g_thread_join(peer->thread);
    g_mutex_clear(&peer->lock);
    g_cond_clear(&peer->cond);
    g_free(peer->path);
    g_free(peer);
}

/* ── Fixture ─────────────────────────────────────────────────────── */

typedef struct {
    gchar          *dir;
    gchar          *path;
    ClawtIpcServer *server;
} Daemon;

static gboolean
daemon_up(Daemon *d, gsize reply_bytes, gboolean tls)
{
    g_autoptr(GError) error = NULL;
    GLogLevelFlags fatal;
    gboolean started;

    d->dir = g_dir_make_tmp("clawt-server-stall-XXXXXX", &error);
    g_assert_no_error(error);
    d->path = g_build_filename(d->dir, "d.sock", NULL);

    d->server = clawt_ipc_server_new(d->path);
    clawt_ipc_server_set_handler(d->server, answer_big,
                                 GSIZE_TO_POINTER(reply_bytes), NULL);
    clawt_ipc_server_set_write_timeout(d->server, TIMEOUT_MS);

    if (tls) {
        g_autofree gchar *cert = g_build_filename(CLAWT_TEST_FIXTURES, "tls",
                                                  "test-cert.pem", NULL);
        g_autofree gchar *key = g_build_filename(CLAWT_TEST_FIXTURES, "tls",
                                                 "test-key.pem", NULL);

        clawt_ipc_server_set_token(d->server, TOKEN);
        clawt_ipc_server_set_tls(d->server, cert, key);
        clawt_ipc_server_add_listener(d->server, "127.0.0.1", TLS_PORT,
                                      FALSE);
    }

    /* A TCP listener may warn about its setup; that is not under test. */
    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    started = clawt_ipc_server_start(d->server, &error);
    g_log_set_always_fatal(fatal);

    if (!started) {
        g_test_skip(error->message);
        return FALSE;
    }

    return TRUE;
}

static void
daemon_down(Daemon *d)
{
    clawt_ipc_server_stop(d->server);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_clear_object(&d->server);
    clawt_test_remove_tree(d->dir);
    g_free(d->path);
    g_free(d->dir);
}

/*
 * A peer that sends its requests and never reads again is dropped at
 * the write-progress timeout, and the daemon's loop goes on dispatching
 * an unrelated timer throughout.
 */
static void
run_stalled_peer(gboolean tls)
{
    Daemon d;
    Peer *peer;
    Ticker ticker = { 0, 0, 0 };
    guint warnings = 0;
    guint handler;
    guint tick;
    GLogLevelFlags fatal;
    gint64 started;
    gint64 elapsed_ms;

    memset(&d, 0, sizeof(d));
    if (!daemon_up(&d, STALL_REPLY_BYTES, tls)) {
        clawt_test_remove_tree(d.dir);
        g_free(d.path);
        g_free(d.dir);
        g_clear_object(&d.server);
        return;
    }

    alarm(60);

    fatal = g_log_set_always_fatal(0);
    handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                                count_stall_warning, &warnings);

    peer = peer_start(PEER_HOLD, tls, d.path, STALL_REQUESTS);

    g_assert_true(iterate_until_clients(d.server, 1, 10000));

    ticker.last = g_get_monotonic_time();
    tick = g_timeout_add(TICK_MS, on_tick, &ticker);

    started = g_get_monotonic_time();
    g_assert_true(iterate_until_clients(d.server, 0, 10000));
    elapsed_ms = (g_get_monotonic_time() - started) / 1000;

    g_source_remove(tick);
    g_log_remove_handler(G_LOG_DOMAIN, handler);
    g_log_set_always_fatal(fatal);

    g_test_message("a stalled %s peer was dropped after %" G_GINT64_FORMAT
                   " ms; the longest gap between ticks was %" G_GINT64_FORMAT
                   " ms", tls ? "TLS" : "unix", elapsed_ms,
                   ticker.max_gap_ms);

    /* Dropped by the timer, well before the peer gave up on its own. */
    g_assert_cmpint(elapsed_ms, <, HOLD_MS / 2);
    g_assert_cmpuint(warnings, ==, 1);

    /* And the close never held the loop. */
    g_assert_cmpuint(ticker.count, >, 0);
    g_assert_cmpint(ticker.max_gap_ms, <, MAX_TICK_GAP_MS);

    peer_stop(peer);
    alarm(0);
    daemon_down(&d);
}

static void
test_stalled_peer_is_dropped(void)
{
    run_stalled_peer(FALSE);
}

/*
 * The regression the federation bug was: over TLS, closing the stream
 * before the socket sent a close-notify into a full send buffer, and the
 * daemon's loop waited for the peer -- HOLD_MS here, a quarter of an
 * hour against a suspended machine.
 */
static void
test_stalled_tls_peer_never_blocks_the_close(void)
{
    if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION; opens a loopback socket");
        return;
    }

    run_stalled_peer(TRUE);
}

/*
 * The bound is on progress, not on size: a peer that reads slowly but
 * steadily is never dropped, however long the replies take.
 */
static void
test_slow_peer_is_not_dropped(void)
{
    Daemon d;
    Peer *peer;
    guint replies;
    gint64 started;
    gint64 elapsed_ms;

    memset(&d, 0, sizeof(d));
    if (!daemon_up(&d, SLOW_REPLY_BYTES, FALSE)) {
        clawt_test_remove_tree(d.dir);
        g_free(d.path);
        g_free(d.dir);
        g_clear_object(&d.server);
        return;
    }

    alarm(60);

    peer = peer_start(PEER_SLOW, FALSE, d.path, SLOW_REQUESTS);
    g_assert_true(iterate_until_clients(d.server, 1, 10000));

    /* Until the peer has read everything, or HOLD_MS pass. */
    started = g_get_monotonic_time();
    while ((g_get_monotonic_time() - started) / 1000 < HOLD_MS) {
        gboolean read_all;

        g_mutex_lock(&peer->lock);
        read_all = peer->replies == SLOW_REQUESTS + 1;
        g_mutex_unlock(&peer->lock);

        if (read_all)
            break;
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    elapsed_ms = (g_get_monotonic_time() - started) / 1000;

    g_mutex_lock(&peer->lock);
    replies = peer->replies;
    g_mutex_unlock(&peer->lock);

    g_test_message("a slow peer read %u replies in %" G_GINT64_FORMAT " ms",
                   replies, elapsed_ms);

    g_assert_cmpuint(replies, ==, SLOW_REQUESTS + 1);
    g_assert_cmpint(elapsed_ms, >, TIMEOUT_MS);
    g_assert_cmpuint(clawt_ipc_server_count_clients(d.server), ==, 1);

    peer_stop(peer);
    alarm(0);
    daemon_down(&d);
}

gint
main(gint argc, gchar *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/ipc-server-write-stall/stalled-peer-is-dropped",
                    test_stalled_peer_is_dropped);
    g_test_add_func("/ipc-server-write-stall/tls-close-never-blocks",
                    test_stalled_tls_peer_never_blocks_the_close);
    g_test_add_func("/ipc-server-write-stall/slow-peer-is-not-dropped",
                    test_slow_peer_is_not_dropped);

    return g_test_run();
}
