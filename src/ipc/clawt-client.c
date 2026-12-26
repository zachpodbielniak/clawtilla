/*
 * clawt-client.c - Talking to the daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "clawt-line-reader.h"
#include "ipc/clawt-client.h"
#include "ipc/clawt-ipc-proto.h"

#include <gio/gunixsocketaddress.h>

#include <string.h>

/*
 * How long a synchronous request waits before giving up.
 *
 * A bound is needed because the alternative is a CLI that hangs for ever
 * against a daemon that is wedged, with no output and no clue why.
 */
#define REQUEST_TIMEOUT_SECONDS 120

/*
 * How much is read from the socket at a time.  A syscall size, not a
 * limit: the limit is CLAWT_IPC_MAX_FRAME_BYTES, on what accumulates.
 */
#define READ_CHUNK_BYTES (64 * 1024)

/*
 * How long a frame may make no progress before the peer is given up on.
 *
 * Writes never block the caller's loop, but a peer that has stopped
 * reading -- a federation peer that suspended mid-connection -- would
 * otherwise hold its queue, and every request waiting behind it, until
 * the kernel's retransmit timeout many minutes later.  Keepalive does
 * not help there: it only probes an idle connection, and one with
 * unacknowledged data is not idle.
 */
#define WRITE_TIMEOUT_MS (30 * 1000)

#define RECONNECT_BASE_SECONDS 1
#define RECONNECT_MAX_SECONDS 60

struct _ClawtClient {
    GObject parent_instance;

    gchar   *socket_path;
    gchar   *host;
    guint16  port;
    gchar   *token;
    gboolean tls;
    gboolean accept_unknown_certificate;
    gchar   *tls_pin;      /* SHA-256 of the certificate's DER, hex; or NULL */

    /*
     * A pairing code to redeem instead of saying hello, and what the
     * redemption produced.  The code is spent by the first handshake
     * that uses it, so a reconnect says an ordinary hello with the token
     * it was given rather than trying a code that no longer exists.
     */
    gchar   *pair_code;
    gchar   *pair_name;
    gchar   *device_id;

    /*
     * Another fleet's daemon dialling this one says `fed.hello` with a
     * freshly signed stamp, not `control.hello` with a token: the stamp
     * has to be made at the moment of each (re)connect.
     */
    ClawtClientHelloFunc hello_func;
    gpointer             hello_data;
    GDestroyNotify       hello_destroy;

    GIOStream        *stream;
    GSocketConnection *connection;
    GInputStream     *input;
    GOutputStream    *output;

    /*
     * What has arrived and is not yet a whole frame.
     *
     * A bounded reader, as the server's end has: with a GDataInputStream
     * the whole of an over-long reply was accumulated, refused by
     * clawt_ipc_frame_from_line() and dropped without a word, and its
     * request sat out its timeout with the answer already read (VENTURE
     * #926).  `line_source' is the turn on which the next line already
     * held is looked for.
     */
    ClawtLineReader  *inbound;
    GSource          *line_source;

    /*
     * Outgoing frames, written without blocking.
     *
     * A frame used to be written with g_output_stream_write_all() on the
     * caller's context, so a peer that stopped reading held that context
     * until the kernel gave up: on 2026-12-01 a federation peer suspended
     * mid-connection and clawtillad's loop -- status, every agent's
     * tools -- stopped for over five minutes.  Now a frame that does not
     * go out at once waits here, one async write is in flight at a time
     * (a stream allows no more), and a write that outlasts
     * `write_timeout_ms' drops the connection.
     */
    GQueue       *outgoing;         /* GBytes*, waiting their turn */
    GBytes       *writing;          /* the one in flight, or NULL */
    GSource      *write_timer;      /* bounds `writing' */
    guint         write_timeout_ms;
    GCancellable *io_cancel;        /* this connection's read and write */

    /*
     * That somebody has asked for the event stream -- not that the
     * daemon has us on its list.  A subscribe issued while the socket
     * was down used to leave this FALSE for ever, so a client that came
     * up before its daemon reconnected and then received nothing: a
     * window with a live connection, an empty fleet, and no event ever
     * arriving to correct it.
     */
    gboolean subscribe_wanted;
    guint64  cursor;

    /*
     * The event bus @cursor came from (VENTURE #749).  Cursors count from
     * 1 again when the daemon restarts, so a cursor alone made a client
     * holding 5000 look resumed against a fresh daemon at 10.  Sent with
     * each subscribe; a reply naming another epoch means this client did
     * not resume, and its cursor starts again from the new daemon's.
     */
    gchar   *epoch;
    guint    request_serial;

    /*
     * One reader, and a table of what it is still waiting to hand back.
     *
     * There used to be no table: a synchronous request read the stream
     * itself.  That works right up until something starts the async
     * reader, and then two readers race for the same lines -- one of them
     * gets a partial frame, decides the daemon has gone, and tears down a
     * perfectly healthy connection.
     */
    GHashTable   *pending;      /* request id -> Pending */
    GQueue       *incoming;     /* ClawtEvent*, waiting to be emitted */
    GSource      *drain_source;
    GMainContext *context;      /* the context the reader is attached to */

    gboolean  auto_reconnect;
    GSource  *reconnect_source;
    guint     reconnect_delay;
};

G_DEFINE_FINAL_TYPE(ClawtClient, clawt_client, G_TYPE_OBJECT)

enum {
    SIGNAL_CONNECTED,
    SIGNAL_DISCONNECTED,
    SIGNAL_RESYNC,
    SIGNAL_EVENT,
    SIGNAL_PUSH,
    SIGNAL_VIEW_CALL,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static void read_next(ClawtClient *self);
static gboolean try_reconnect(gpointer user_data);
static void schedule_reconnect(ClawtClient *self);
static void ensure_context(ClawtClient *self);
static void write_next(ClawtClient *self);
static void handle_disconnect(ClawtClient *self, const gchar *reason);

/*
 * One outstanding request.
 *
 * A synchronous caller waits on `done` while iterating the context; an
 * asynchronous one is handed its GTask when the reply lands.
 */
typedef struct {
    JsonNode     *reply;        /* the whole frame, not just the payload */
    GError       *error;
    gboolean      done;
    GTask        *task;         /* set for an async request */

    /*
     * An async request with a deadline, or a cancellable that ends it
     * (clawt_client_request_async_full()): the timer, and the handler
     * id, both let go with the request.
     */
    GSource      *deadline;
    GCancellable *cancellable;
    gulong        cancel_id;
} Pending;

static void
pending_free(gpointer data)
{
    Pending *pending = data;

    if (pending->deadline != NULL) {
        g_source_destroy(pending->deadline);
        g_source_unref(pending->deadline);
    }

    /* never from inside the handler: that only ever schedules an idle */
    if (pending->cancellable != NULL) {
        g_cancellable_disconnect(pending->cancellable, pending->cancel_id);
        g_object_unref(pending->cancellable);
    }

    g_clear_pointer(&pending->reply, json_node_unref);
    g_clear_error(&pending->error);
    g_clear_object(&pending->task);
    g_free(pending);
}

gchar *
clawt_client_default_socket_path(void)
{
    const gchar *runtime = g_get_user_runtime_dir();

    return g_build_filename(runtime, "clawtilla", "daemon.sock", NULL);
}

ClawtClient *
clawt_client_new(const gchar *socket_path)
{
    ClawtClient *self = g_object_new(CLAWT_TYPE_CLIENT, NULL);

    self->socket_path = (socket_path != NULL)
                        ? clawt_expand_path(socket_path)
                        : clawt_client_default_socket_path();

    return self;
}

ClawtClient *
clawt_client_new_tcp(const gchar *host, guint16 port, const gchar *token)
{
    ClawtClient *self = g_object_new(CLAWT_TYPE_CLIENT, NULL);

    self->host = g_strdup(host);
    self->port = port;
    self->token = g_strdup(token);

    return self;
}

void
clawt_client_set_tls(ClawtClient *self, gboolean enabled,
                     gboolean accept_unknown_certificate)
{
    g_return_if_fail(CLAWT_IS_CLIENT(self));

    self->tls = enabled;
    self->accept_unknown_certificate = accept_unknown_certificate;
}

void
clawt_client_set_tls_pin(ClawtClient *self, const gchar *pin)
{
    g_return_if_fail(CLAWT_IS_CLIENT(self));

    g_free(self->tls_pin);
    self->tls_pin = g_strdup(pin != NULL && *pin != '\0' ? pin : NULL);
    if (self->tls_pin != NULL)
        self->tls = TRUE;
}

void
clawt_client_set_hello_func(ClawtClient          *self,
                            ClawtClientHelloFunc  func,
                            gpointer              user_data,
                            GDestroyNotify        destroy)
{
    g_return_if_fail(CLAWT_IS_CLIENT(self));

    if (self->hello_destroy != NULL && self->hello_data != NULL)
        self->hello_destroy(self->hello_data);
    self->hello_func = func;
    self->hello_data = user_data;
    self->hello_destroy = destroy;
}

void
clawt_client_set_pairing_code(ClawtClient *self, const gchar *code,
                              const gchar *device_name)
{
    g_return_if_fail(CLAWT_IS_CLIENT(self));

    g_free(self->pair_code);
    g_free(self->pair_name);
    self->pair_code = g_strdup(code);
    self->pair_name = g_strdup(device_name);
}

const gchar *
clawt_client_get_token(ClawtClient *self)
{
    g_return_val_if_fail(CLAWT_IS_CLIENT(self), NULL);

    return self->token;
}

const gchar *
clawt_client_get_device_id(ClawtClient *self)
{
    g_return_val_if_fail(CLAWT_IS_CLIENT(self), NULL);

    return self->device_id;
}

void
clawt_client_set_auto_reconnect(ClawtClient *self, gboolean enabled)
{
    g_return_if_fail(CLAWT_IS_CLIENT(self));

    self->auto_reconnect = enabled;
}

gboolean
clawt_client_is_reconnecting(ClawtClient *self)
{
    g_return_val_if_fail(CLAWT_IS_CLIENT(self), FALSE);

    return self->reconnect_source != NULL;
}

void
clawt_client_start_reconnecting(ClawtClient *self)
{
    g_return_if_fail(CLAWT_IS_CLIENT(self));

    /*
     * Three refusals, and each is a different thing being asked for.
     * Connected: there is nothing to get back.  Already scheduled:
     * arming a second timer would leak the first and halve the interval
     * somebody chose.  Auto-reconnect off: a caller with one thing to do
     * said it wants the failure, and retrying behind it is how a CLI
     * command that should have exited sits there for two minutes.
     */
    if (!self->auto_reconnect || self->stream != NULL ||
        self->reconnect_source != NULL)
        return;

    /*
     * From the base delay, not from whatever the last run of the loop
     * had doubled it to.  This is the *first* attempt at this daemon.
     */
    self->reconnect_delay = RECONNECT_BASE_SECONDS;
    schedule_reconnect(self);
}

gboolean
clawt_client_is_connected(ClawtClient *self)
{
    g_return_val_if_fail(CLAWT_IS_CLIENT(self), FALSE);

    return self->stream != NULL;
}

guint64
clawt_client_get_cursor(ClawtClient *self)
{
    g_return_val_if_fail(CLAWT_IS_CLIENT(self), 0);

    return self->cursor;
}

/*
 * The wait a request gets when its caller names none.  A variable only
 * so a test can stand in for a slow daemon without waiting two minutes.
 */
static gint default_timeout_seconds = REQUEST_TIMEOUT_SECONDS;

void
clawt_client_set_default_timeout(gint timeout_seconds)
{
    default_timeout_seconds = (timeout_seconds > 0)
        ? timeout_seconds : REQUEST_TIMEOUT_SECONDS;
}

/* ── Wire ────────────────────────────────────────────────────────── */

/*
 * Every request's serialised line, and any tail of it queued behind a
 * short write, is overwritten before it is freed.  Any request may carry
 * a secret -- a Matrix account password (matrix.verify.bootstrap), a
 * routine key, a login -- and telling them apart here would be one more
 * list to keep current; overwriting a buffer about to be freed costs a
 * memset.  The count is for tests.
 */
static gint wiped_buffers = 0;

guint
clawt_client_count_wiped_buffers(void)
{
    return (guint)g_atomic_int_get(&wiped_buffers);
}

typedef struct {
    gchar *data;
    gsize  length;
} WipedTail;

static void
wiped_tail_free(gpointer user_data)
{
    WipedTail *tail = user_data;

    explicit_bzero(tail->data, tail->length);
    g_atomic_int_inc(&wiped_buffers);
    g_free(tail->data);
    g_free(tail);
}

/* What could not be written at once, as bytes that wipe themselves. */
static GBytes *
wiped_tail_new(const gchar *data, gsize length)
{
    WipedTail *tail = g_new0(WipedTail, 1);

    tail->data = g_memdup2(data, length);
    tail->length = length;

    return g_bytes_new_with_free_func(tail->data, length, wiped_tail_free,
                                      tail);
}

static void
wipe_line(gchar *line, gsize length)
{
    explicit_bzero(line, length);
    g_atomic_int_inc(&wiped_buffers);
    g_free(line);
}

static gboolean
send_frame(ClawtClient *self, JsonNode *frame, GError **error)
{
    gchar *line = NULL;
    gsize length;
    gsize written = 0;

    if (self->output == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                            "not connected to the daemon");
        return FALSE;
    }

    line = clawt_ipc_frame_to_line(frame);
    length = strlen(line);

    /*
     * Not sent when the daemon would refuse it: that refusal names no
     * request, because the frame was never parsed, and it closes the
     * connection -- which failed everything else waiting on it, with a
     * reason that said nothing about size (VENTURE #926).
     */
    if (length - 1 > CLAWT_IPC_MAX_FRAME_BYTES) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "this %s request is %" G_GSIZE_FORMAT " bytes, over the "
                    "%d byte (8 MiB) limit on one frame; send less at once",
                    clawt_ipc_frame_get_kind(frame), length - 1,
                    CLAWT_IPC_MAX_FRAME_BYTES);
        wipe_line(line, length);
        return FALSE;
    }

    /*
     * Nor text the daemon cannot read.  JSON is UTF-8, and an argument, a
     * file or a form field in another encoding made a frame that was
     * refused whole, naming no request, so this one waited out its two
     * minutes (VENTURE #1023).  Refused, not mended: what would be stored
     * is not what the person wrote.
     */
    if (!g_utf8_validate(line, (gssize)length, NULL)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "this %s request holds text that is not UTF-8; convert "
                    "it first (iconv -t UTF-8)",
                    clawt_ipc_frame_get_kind(frame));
        wipe_line(line, length);
        return FALSE;
    }

    /*
     * Straight out when the socket will take it, which is nearly always:
     * the frame is then on its way before this returns, as it was when
     * the write blocked, so a caller that sends and disconnects at once
     * still sends.  Only the part that would have blocked is queued.
     */
    if (self->writing == NULL && g_queue_is_empty(self->outgoing) &&
        G_IS_POLLABLE_OUTPUT_STREAM(self->output) &&
        g_pollable_output_stream_can_poll(
            G_POLLABLE_OUTPUT_STREAM(self->output))) {
        g_autoptr(GError) local = NULL;
        gssize n;

        n = g_pollable_output_stream_write_nonblocking(
            G_POLLABLE_OUTPUT_STREAM(self->output), line, length, NULL,
            &local);

        if (n < 0) {
            if (!g_error_matches(local, G_IO_ERROR,
                                 G_IO_ERROR_WOULD_BLOCK)) {
                g_propagate_error(error, g_steal_pointer(&local));
                wipe_line(line, length);
                return FALSE;
            }

            n = 0;
        }

        written = (gsize)n;

        if (written == length) {
            wipe_line(line, length);
            return TRUE;
        }
    }

    g_queue_push_tail(self->outgoing,
                      wiped_tail_new(line + written, length - written));
    wipe_line(line, length);
    write_next(self);

    return TRUE;
}

/* The far end, for a message. */
static const gchar *
peer_name(ClawtClient *self)
{
    return (self->socket_path != NULL) ? self->socket_path : self->host;
}

/*
 * Forgets every write of the current connection: the queue, the one in
 * flight and its timer.  The read is cancelled with it, since both are
 * on the one cancellable and the connection is going.
 */
static void
drop_writes(ClawtClient *self)
{
    if (self->io_cancel != NULL)
        g_cancellable_cancel(self->io_cancel);
    g_clear_object(&self->io_cancel);

    if (self->write_timer != NULL) {
        g_source_destroy(self->write_timer);
        g_clear_pointer(&self->write_timer, g_source_unref);
    }

    g_clear_pointer(&self->writing, g_bytes_unref);

    while (!g_queue_is_empty(self->outgoing))
        g_bytes_unref(g_queue_pop_head(self->outgoing));
}

/*
 * Gives up on a connection whose peer is not there to say so.
 *
 * The socket is closed outright rather than through the stream: a TLS
 * stream's close sends a close-notify, which is one more write to a
 * peer that has stopped taking them.
 */
static void
abandon_connection(ClawtClient *self, const gchar *reason)
{
    GSocket *socket = NULL;

    if (self->connection != NULL)
        socket = g_socket_connection_get_socket(self->connection);

    if (self->io_cancel != NULL)
        g_cancellable_cancel(self->io_cancel);

    if (socket != NULL)
        g_socket_close(socket, NULL);

    handle_disconnect(self, reason);
}

static gboolean
on_write_timeout(gpointer user_data)
{
    ClawtClient *self = user_data;
    g_autofree gchar *reason = NULL;

    g_clear_pointer(&self->write_timer, g_source_unref);

    g_warning("ipc: a write to %s made no progress for %u ms; the peer "
              "has stopped reading, so the connection is dropped",
              peer_name(self), self->write_timeout_ms);

    reason = g_strdup_printf("a write to %s made no progress for %u ms",
                             peer_name(self), self->write_timeout_ms);
    abandon_connection(self, reason);

    return G_SOURCE_REMOVE;
}

/* One frame in flight: what it holds alive until GIO is done with it. */
typedef struct {
    ClawtClient *self;
    GBytes      *bytes;
    gsize        offset;    /* how much of it has gone */
} Write;

static void
write_free(Write *w)
{
    g_bytes_unref(w->bytes);
    g_object_unref(w->self);
    g_free(w);
}

static void on_frame_written(GObject *source, GAsyncResult *result,
                             gpointer user_data);

/*
 * Writes what is left of the frame in flight, with the timer re-armed.
 *
 * A write at a time rather than g_output_stream_write_all_async(), so
 * that the bound is on a peer taking nothing, not on the frame's size:
 * a large transcript over a slow but healthy link keeps going for as
 * long as bytes keep moving.
 */
static void
write_rest(ClawtClient *self, Write *w)
{
    gconstpointer data;
    gsize size;

    data = g_bytes_get_data(w->bytes, &size);

    if (self->write_timer != NULL) {
        g_source_destroy(self->write_timer);
        g_clear_pointer(&self->write_timer, g_source_unref);
    }

    /* On the client's own context, for the reason read_next() gives. */
    self->write_timer = g_timeout_source_new(self->write_timeout_ms);
    g_source_set_callback(self->write_timer, on_write_timeout, self, NULL);
    g_source_attach(self->write_timer, self->context);

    if (self->context != NULL)
        g_main_context_push_thread_default(self->context);

    g_output_stream_write_async(self->output,
                                (const guint8 *)data + w->offset,
                                size - w->offset, G_PRIORITY_DEFAULT,
                                self->io_cancel, on_frame_written, w);

    if (self->context != NULL)
        g_main_context_pop_thread_default(self->context);
}

static void
on_frame_written(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Write *w = user_data;
    ClawtClient *self = w->self;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *reason = NULL;
    gssize n;

    n = g_output_stream_write_finish(G_OUTPUT_STREAM(source), result,
                                     &error);

    /*
     * A write from a connection already let go of -- cancelled, or
     * outlived by a newer one -- has nothing left to report to.
     */
    if (G_OUTPUT_STREAM(source) != self->output ||
        self->writing != w->bytes) {
        write_free(w);
        return;
    }

    if (n < 0) {
        /*
         * Not a warning: a peer that went away is noticed by whichever
         * of the read and the write gets there first, and the read's
         * hang-up is not logged either.
         */
        g_debug("ipc: a write to %s failed: %s", peer_name(self),
                error->message);
        reason = g_strdup_printf("a write to %s failed: %s",
                                 peer_name(self), error->message);
        /* Torn down while @w still holds its ref on the client. */
        abandon_connection(self, reason);
        write_free(w);
        return;
    }

    w->offset += (gsize)n;

    if (w->offset < g_bytes_get_size(w->bytes)) {
        write_rest(self, w);
        return;
    }

    if (self->write_timer != NULL) {
        g_source_destroy(self->write_timer);
        g_clear_pointer(&self->write_timer, g_source_unref);
    }

    g_clear_pointer(&self->writing, g_bytes_unref);
    write_free(w);
    write_next(self);
}

/* Starts the next queued frame, if none is in flight. */
static void
write_next(ClawtClient *self)
{
    Write *w;

    if (self->writing != NULL || self->output == NULL)
        return;

    self->writing = g_queue_pop_head(self->outgoing);

    if (self->writing == NULL)
        return;

    w = g_new0(Write, 1);
    w->self = g_object_ref(self);
    w->bytes = g_bytes_ref(self->writing);

    write_rest(self, w);
}

void
clawt_client_set_write_timeout(ClawtClient *self, guint timeout_ms)
{
    g_return_if_fail(CLAWT_IS_CLIENT(self));

    self->write_timeout_ms = (timeout_ms > 0) ? timeout_ms
                                               : WRITE_TIMEOUT_MS;
}

/*
 * Hands queued events to the application, one turn of the loop later.
 */
static gboolean
drain_events(gpointer user_data)
{
    ClawtClient *self = user_data;

    g_clear_pointer(&self->drain_source, g_source_unref);

    for (;;) {
        g_autoptr(ClawtEvent) event = g_queue_pop_head(self->incoming);

        if (event == NULL)
            break;

        g_signal_emit(self, signals[SIGNAL_EVENT], 0, event);
    }

    return G_SOURCE_REMOVE;
}

static void
dispatch_event(ClawtClient *self, JsonNode *frame)
{
    JsonObject *payload = clawt_ipc_frame_get_payload(frame);
    g_autoptr(ClawtEvent) event = NULL;
    const gchar *kind;

    if (payload == NULL || !json_object_has_member(payload, "kind"))
        return;

    if (json_node_get_value_type(json_object_get_member(payload, "kind")) !=
        G_TYPE_STRING)
        return;

    kind = json_object_get_string_member(payload, "kind");

    event = clawt_event_new(kind,
                            json_object_has_member(payload, "subject")
                                ? json_object_get_string_member(payload,
                                                                "subject")
                                : NULL);

    if (json_object_has_member(payload, "ts") &&
        json_node_get_value_type(json_object_get_member(payload, "ts")) ==
            G_TYPE_INT64)
        clawt_event_set_timestamp(event,
                                  json_object_get_int_member(payload, "ts"));

    if (json_object_has_member(payload, "cursor") &&
        json_node_get_value_type(json_object_get_member(payload, "cursor")) ==
            G_TYPE_INT64) {
        guint64 cursor =
            (guint64)json_object_get_int_member(payload, "cursor");

        clawt_event_set_cursor(event, cursor);

        /*
         * Tracked here rather than by the caller, so a reconnect can
         * resume from exactly what this client has actually seen.
         */
        if (cursor > self->cursor)
            self->cursor = cursor;
    }

    if (json_object_has_member(payload, "detail") &&
        JSON_NODE_HOLDS_OBJECT(json_object_get_member(payload, "detail"))) {
        JsonObject *detail = json_object_get_object_member(payload, "detail");
        g_autoptr(GList) members = json_object_get_members(detail);
        GList *l;

        for (l = members; l != NULL; l = l->next)
            clawt_event_set_detail(
                event, l->data,
                json_object_get_string_member(detail, l->data));
    }

    /*
     * Queued rather than emitted here.
     *
     * A handler is application code: it may open a dialog, run a nested
     * loop, or make a request and wait.  Running it inside the reader's
     * own callback makes all of that re-entrant on the one socket.
     * Delivering from an idle costs a turn of the loop and means a
     * handler always runs with the reader idle and armed.
     */
    g_queue_push_tail(self->incoming, g_steal_pointer(&event));

    /*
     * Attached to this client's own context, not with g_idle_add(), which
     * would put it on the global default -- where an embedded client's
     * loop never looks, so events would simply never be delivered.
     */
    if (self->drain_source == NULL) {
        self->drain_source = g_idle_source_new();

        g_source_set_callback(self->drain_source, drain_events,
                              g_object_ref(self), g_object_unref);
        g_source_attach(self->drain_source, self->context);
    }
}

/*
 * A reply's payload as a node -- an *empty* object when it carried none.
 *
 * json_node_new(JSON_NODE_OBJECT) makes a node that answers
 * JSON_NODE_HOLDS_OBJECT() with TRUE and json_node_get_object() with
 * NULL: a node that lies about what is in it.  Eleven daemon handlers
 * answer without a payload -- agent.start and agent.restart among them
 * -- so every one of those replies reached the clients as that node, and
 * the first thing to ask it for a member got a json-glib CRITICAL and
 * the fallback answer.  It surfaced as three criticals on the console
 * for three presses of Start, with the start itself working.
 *
 * Here rather than at the two callers, because they are the same
 * decision made twice: the synchronous path and the asynchronous one.
 */
static JsonNode *
reply_node(JsonNode *frame)
{
    JsonObject *payload = clawt_ipc_frame_get_payload(frame);
    g_autoptr(JsonObject) empty = NULL;

    if (payload == NULL) {
        empty = json_object_new();
        payload = empty;
    }

    return json_node_init_object(json_node_alloc(), payload);
}

static void fail_all_pending(ClawtClient *self, gint code,
                             const gchar *reason);

/*
 * Hands a reply to whoever is waiting for it.
 *
 * A reply with no waiter is dropped rather than warned about: a caller
 * that timed out and gave up is entitled to have gone away.
 */
static void
complete_pending(ClawtClient *self, JsonNode *frame)
{
    const gchar *id = clawt_ipc_frame_get_id(frame);
    Pending *pending;

    /*
     * A refusal of a frame the daemon could not read names no request, and
     * any that is waiting may be the one: all of them end, as they do for
     * a reply that cannot be read here (refuse_frame()).
     */
    if (id == NULL && clawt_ipc_frame_is_error(frame)) {
        g_autoptr(GError) refusal = clawt_ipc_frame_to_error(frame);

        fail_all_pending(self, refusal->code, refusal->message);
        return;
    }

    if (id == NULL)
        return;

    pending = g_hash_table_lookup(self->pending, id);

    if (pending == NULL)
        return;

    pending->reply = json_node_ref(frame);
    pending->done = TRUE;

    if (pending->task != NULL) {
        g_autoptr(GTask) task = g_steal_pointer(&pending->task);

        if (clawt_ipc_frame_is_error(frame)) {
            g_task_return_error(task, clawt_ipc_frame_to_error(frame));
        } else {
            g_task_return_pointer(task, reply_node(frame),
                                  (GDestroyNotify)json_node_unref);
        }

        g_hash_table_remove(self->pending, id);
    }
}

/* Ends one request with an error, if it is still waiting. */
static void
fail_pending(ClawtClient *self, const gchar *id, gint code,
             const gchar *reason)
{
    Pending *pending = g_hash_table_lookup(self->pending, id);

    if (pending == NULL || pending->done)
        return;

    pending->done = TRUE;
    pending->error = g_error_new_literal(CLAWT_ERROR, code, reason);

    if (pending->task != NULL) {
        g_autoptr(GTask) task = g_steal_pointer(&pending->task);

        g_task_return_error(task, g_error_copy(pending->error));
        g_hash_table_remove(self->pending, id);
    }
}

/*
 * Fails everything still waiting when the connection goes.
 *
 * Without this a synchronous caller would sit out its full timeout after
 * the daemon had already gone -- two minutes of a frozen window for
 * something that is already known.
 */
static void
fail_all_pending(ClawtClient *self, gint code, const gchar *reason)
{
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key;
    guint i;

    /* Copied: failing one can free its key, or let a caller ask again. */
    g_hash_table_iter_init(&iter, self->pending);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(ids, g_strdup(key));

    for (i = 0; i < ids->len; i++)
        fail_pending(self, g_ptr_array_index(ids, i), code, reason);
}

/* Stops looking for lines, and forgets what had arrived of one. */
static void
drop_inbound(ClawtClient *self)
{
    if (self->line_source != NULL) {
        g_source_destroy(self->line_source);
        g_clear_pointer(&self->line_source, g_source_unref);
    }

    g_clear_pointer(&self->inbound, clawt_line_reader_free);
}

/*
 * Tears the current connection down and fails what waits on it.
 *
 * @reason: what each outstanding request is failed with -- the peer
 *   closing, or the stall or write error that made this side give up,
 *   so a caller is told what actually happened.
 */
static void
handle_disconnect(ClawtClient *self, const gchar *reason)
{
    if (self->stream == NULL)
        return;

    drop_writes(self);
    drop_inbound(self);
    g_clear_object(&self->input);
    g_clear_object(&self->connection);
    g_clear_object(&self->stream);
    self->output = NULL;

    fail_all_pending(self, CLAWT_ERROR_NOT_CONNECTED, reason);

    /*
     * Scheduled *before* the signal, not after.
     *
     * A subscriber's whole reason to exist is to draw the state, and
     * clawt_client_is_reconnecting() answered FALSE inside the handler
     * because the retry had not been arranged yet -- so both clients
     * were told the connection had gone and then found nothing to say
     * about it.  Found by killing a daemon under the real GTK client and
     * reading the probe, not by any test: the unit test samples the
     * state in a polling loop, which is always after this returns.
     */
    if (self->auto_reconnect && self->reconnect_source == NULL) {
        if (self->reconnect_delay == 0)
            self->reconnect_delay = RECONNECT_BASE_SECONDS;

        schedule_reconnect(self);
    }

    g_signal_emit(self, signals[SIGNAL_DISCONNECTED], 0);
}

/*
 * The retry timer, on the client's *own* context.
 *
 * g_timeout_add_seconds() attaches to the global default, which is not
 * the context this client's reader is on unless somebody happened to
 * make it so -- and dispatching a source pushes nothing, so a
 * handle_disconnect() reached from the reader has no thread-default to
 * inherit either.  An embedded host running its own loop therefore had a
 * client that lost its daemon and never once tried to get it back: the
 * window stays as it was, no event arrives, and nothing says why.  That
 * is the same trap already recorded here for two timers, an idle, a
 * GTask and an async exec.
 *
 * The source is kept rather than its id, because g_source_remove() only
 * knows about the default context.
 */
/*
 * Settles which main context this client lives on, once.
 *
 * The reader, the retry timer and the request loop all have to be on
 * one context, and it is the caller's thread-default -- never the global
 * default, which in an embedded host is a loop nobody turns.
 *
 * Called from the two places that attach a source: arming the reader,
 * and scheduling a retry.  It used to happen only in the first, at the
 * bottom of a *successful* connect -- which was invisible for as long as
 * a failed first connect was the end of the story.  Now that such a
 * client arms a retry, a client with no context put its timer on the
 * global default, which in an embedded host is a loop nobody turns:
 * reported as reconnecting for ever and reconnecting never.  The same
 * trap already recorded against two timers, an idle, a GTask and an
 * async read in this tree.
 *
 * Not in _init(), because a client may legitimately be built on one
 * thread and connected on another, and it is the second one that owns
 * the loop it will run on.
 */
static void
ensure_context(ClawtClient *self)
{
    GMainContext *context;

    if (self->context != NULL)
        return;

    context = g_main_context_get_thread_default();
    self->context = g_main_context_ref(context != NULL
                                       ? context
                                       : g_main_context_default());
}

GMainContext *
clawt_client_get_context(ClawtClient *self)
{
    g_return_val_if_fail(CLAWT_IS_CLIENT(self), NULL);

    ensure_context(self);

    return self->context;
}

static void
schedule_reconnect(ClawtClient *self)
{
    /*
     * Here rather than at either caller, because this is the function
     * that attaches the source and so the only one that can be wrong.
     * handle_disconnect() reaches it after a connect that settled the
     * context; clawt_client_start_reconnecting() reaches it after one
     * that failed and did not.
     */
    ensure_context(self);

    self->reconnect_source = g_timeout_source_new_seconds(
        self->reconnect_delay);
    g_source_set_callback(self->reconnect_source, try_reconnect, self, NULL);
    g_source_attach(self->reconnect_source,
                    (self->context != NULL) ? self->context
                                            : g_main_context_default());
}

/*
 * Reads what a subscribe reply says about the stream, and keeps the
 * epoch and cursor it names.
 *
 * Returns: whether this client resumed without a gap
 */
static gboolean
adopt_subscribe_reply(ClawtClient *self, JsonObject *object)
{
    gboolean resumed;
    const gchar *epoch;

    /*
     * Absent means resumed: a daemon too old to say has not lost
     * anything, and reporting a gap it never had would send a client
     * refetching history on every subscribe.
     */
    resumed = (object != NULL && json_object_has_member(object, "resumed"))
              ? json_object_get_boolean_member(object, "resumed")
              : TRUE;

    epoch = (object != NULL)
        ? json_object_get_string_member_with_default(object, "epoch", NULL)
        : NULL;

    if (epoch == NULL)
        return resumed;

    /*
     * Another daemon than the one our cursor came from, whatever it said
     * about resuming: an older daemon that does not read the epoch we
     * sent compared cursors only, and a cursor from a previous run can
     * look current to it.  Our cursor is the new daemon's from here.
     */
    if (self->epoch != NULL && g_strcmp0(self->epoch, epoch) != 0)
        resumed = FALSE;

    if (g_strcmp0(self->epoch, epoch) != 0) {
        g_free(self->epoch);
        self->epoch = g_strdup(epoch);

        if (json_object_has_member(object, "cursor"))
            self->cursor =
                (guint64)json_object_get_int_member(object, "cursor");
    }

    return resumed;
}

/* The subscribe payload: the cursor, and the epoch it came from. */
static JsonNode *
build_subscribe_payload(ClawtClient *self, guint64 cursor)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "cursor");
    json_builder_add_int_value(builder, (gint64)cursor);

    if (self->epoch != NULL) {
        json_builder_set_member_name(builder, "epoch");
        json_builder_add_string_value(builder, self->epoch);
    }

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

static gboolean
try_reconnect(gpointer user_data)
{
    ClawtClient *self = user_data;
    g_autoptr(GError) error = NULL;

    g_clear_pointer(&self->reconnect_source, g_source_unref);

    if (clawt_client_connect(self, &error)) {
        self->reconnect_delay = RECONNECT_BASE_SECONDS;

        if (self->subscribe_wanted) {
            gboolean resumed = TRUE;

            /*
             * Resumed from the last cursor actually seen -- and the
             * answer is passed on.
             *
             * The daemon replays from a bounded buffer, so a cursor that
             * fell off it comes back `resumed: false`, which means this
             * client has a hole.  For a long time nothing here told the
             * application, which then showed stale state indefinitely:
             * precisely the shape a reconnect after a long outage takes,
             * which is when it matters most.
             *
             * ::resync now says so, and both graphical clients answer it
             * by re-reading rather than waiting for events that are not
             * coming.
             */
            clawt_client_subscribe(self, self->cursor, &resumed, NULL);

            if (!resumed) {
                g_warning("client: the daemon could not resume from cursor "
                          "%" G_GUINT64_FORMAT "; this client has missed "
                          "events and its view may be stale", self->cursor);

                g_signal_emit(self, signals[SIGNAL_RESYNC], 0);
            }
        }

        return G_SOURCE_REMOVE;
    }

    /*
     * Asked again, because it can have changed while this attempt was in
     * flight.  A connect blocks for as long as the far end takes -- up
     * to the whole request timeout -- and clawt_client_set_auto_reconnect()
     * turned off during that window used to be ignored: the retry loop
     * carried on for ever, each turn holding the caller's context for
     * another two minutes.  Turning it off is how a caller says stop,
     * and it has to work from inside the attempt as well as before it.
     */
    if (!self->auto_reconnect)
        return G_SOURCE_REMOVE;

    /* Doubling, capped: a daemon that is down stays down for a while. */
    self->reconnect_delay = MIN(self->reconnect_delay * 2,
                                RECONNECT_MAX_SECONDS);
    schedule_reconnect(self);

    return G_SOURCE_REMOVE;
}

/*
 * A string member of the frame that @head is the start of, found without
 * parsing it: @head is the first few hundred bytes of a frame that was
 * refused, so there is no whole object to parse.
 *
 * Only what comes before the payload is looked at.  A frame says its
 * kind and id first (frame_new()), and a name found inside a payload
 * would be somebody's text.
 *
 * Returns: (transfer full) (nullable): the value, or %NULL when it could
 *   not be read for certain
 */
static gchar *
head_member(const gchar *head, const gchar *name)
{
    const gchar *p = head;

#define SKIP_SPACE(p) while (g_ascii_isspace(*(p))) (p)++

    if (p == NULL)
        return NULL;

    SKIP_SPACE(p);
    if (*p != '{')
        return NULL;

    do {
        const gchar *key;
        const gchar *value;
        gsize key_length;

        /* Past the '{', or the ',' of the member before. */
        p++;
        SKIP_SPACE(p);
        if (*p != '"')
            return NULL;

        key = ++p;
        p += strcspn(p, "\"\\");
        if (*p != '"')
            return NULL;
        key_length = (gsize)(p - key);

        p++;
        SKIP_SPACE(p);
        if (*p != ':')
            return NULL;
        p++;
        SKIP_SPACE(p);

        if (*p == '"') {
            value = ++p;
            p += strcspn(p, "\"\\");

            /* Cut off, or escaped: neither is a kind or an id we send. */
            if (*p != '"')
                return NULL;

            if (strlen(name) == key_length &&
                strncmp(key, name, key_length) == 0)
                return g_strndup(value, (gsize)(p - value));

            p++;
        } else if (*p == '{' || *p == '[') {
            return NULL;
        } else {
            p += strcspn(p, ",}");
        }

        SKIP_SPACE(p);
    } while (*p == ',');

#undef SKIP_SPACE

    return NULL;
}

/*
 * A frame that arrived and cannot be read: over the limit, or not JSON.
 *
 * Whoever was waiting for it is told now.  When its id can be read that
 * is one request.  When it cannot, any request outstanding may be the
 * one it answered, and each would otherwise sit out its timeout for a
 * reply that has already come and gone, so all of them are failed: an
 * error for a request the daemon did carry out is recoverable, and a
 * wait for nothing is what this exists to end.
 *
 * @head: how the frame began
 * @why: what is wrong with it
 */
static void
refuse_frame(ClawtClient *self, const gchar *head, const gchar *why)
{
    g_autofree gchar *kind = head_member(head, "kind");
    g_autofree gchar *id = head_member(head, "id");
    g_autofree gchar *reason = NULL;

    if (id == NULL && (g_strcmp0(kind, "event") == 0 ||
                       g_strcmp0(kind, "fed.push") == 0 ||
                       g_strcmp0(kind, "view.call") == 0)) {
        /* Nobody asked for it, so no request is waiting for it. */
        g_warning("client: the daemon sent a %s frame that could not be "
                  "read (%s)", kind, why);

        /* But an event missed is a hole in the view, as after a gap. */
        if (g_strcmp0(kind, "event") == 0)
            g_signal_emit(self, signals[SIGNAL_RESYNC], 0);

        return;
    }

    reason = g_strdup_printf("the daemon's reply%s%s could not be read: %s",
                             kind != NULL ? " to " : "",
                             kind != NULL ? kind : "", why);

    if (id != NULL)
        fail_pending(self, id, CLAWT_ERROR_PROTOCOL, reason);
    else
        fail_all_pending(self, CLAWT_ERROR_PROTOCOL, reason);
}

/* One whole line from the daemon. */
static void
dispatch_line(ClawtClient *self, const gchar *line)
{
    g_autoptr(JsonNode) frame = NULL;
    g_autoptr(GError) error = NULL;

    frame = clawt_ipc_frame_from_line(line, &error);

    if (frame == NULL) {
        refuse_frame(self, line, error->message);
        return;
    }

    if (g_strcmp0(clawt_ipc_frame_get_kind(frame), "event") == 0)
        dispatch_event(self, frame);
    else if (g_strcmp0(clawt_ipc_frame_get_kind(frame), "fed.push") == 0)
        g_signal_emit(self, signals[SIGNAL_PUSH], 0,
                      clawt_ipc_frame_get_payload(frame));
    /*
     * The daemon asking this client to run a remote-view call on the
     * operator's machine.  It is not a reply, so it must not reach
     * complete_pending(), which drops a frame whose id it does not
     * know -- the call would vanish and the agent wait for its
     * timeout.  The answer goes back as a request (`view.result`).
     */
    else if (g_strcmp0(clawt_ipc_frame_get_kind(frame), "view.call") == 0)
        g_signal_emit(self, signals[SIGNAL_VIEW_CALL], 0,
                      clawt_ipc_frame_get_payload(frame));
    else
        complete_pending(self, frame);
}

static void next_line(ClawtClient *self);

static gboolean
on_line_turn(gpointer user_data)
{
    ClawtClient *self = user_data;

    g_clear_pointer(&self->line_source, g_source_unref);
    next_line(self);

    return G_SOURCE_REMOVE;
}

/*
 * Takes the next line out of what has arrived, or reads more when there
 * is no whole one.
 *
 * One line a turn, and the next turn arranged before this line is
 * dispatched, not after.  Whatever runs below may issue a request of its
 * own and wait for the answer -- a client refreshing its view when an
 * event arrives does exactly that -- and with nothing arranged there was
 * nothing to read the reply: the nested request sat there until it timed
 * out, taking the outer one with it.  The same holds for a line already
 * held behind this one, which is why that is not a loop here.
 */
static void
next_line(ClawtClient *self)
{
    g_autofree gchar *line = NULL;
    gsize length = 0;
    ClawtLineReaderResult found;

    if (self->inbound == NULL)
        return;

    found = clawt_line_reader_next(self->inbound, &line, &length);

    if (found == CLAWT_LINE_READER_MORE) {
        read_next(self);
        return;
    }

    /*
     * Nothing behind this line: straight back to reading.  Otherwise a
     * turn of this client's own context, as every source here, at the
     * priority of the read it stands in for.  It holds a reference, for
     * the reason a read does.
     */
    if (clawt_line_reader_held(self->inbound) == 0) {
        read_next(self);
    } else {
        self->line_source = g_idle_source_new();
        g_source_set_priority(self->line_source, G_PRIORITY_DEFAULT);
        g_source_set_callback(self->line_source, on_line_turn,
                              g_object_ref(self), g_object_unref);
        g_source_attach(self->line_source, self->context);
    }

    if (found == CLAWT_LINE_READER_TOO_LONG) {
        g_autofree gchar *head = g_strdup(
            clawt_line_reader_get_refused(self->inbound));
        g_autofree gchar *why = g_strdup_printf(
            "it is over the %d byte (8 MiB) limit on one frame; ask for "
            "less at once, with a smaller limit or fewer fields",
            CLAWT_IPC_MAX_FRAME_BYTES);

        refuse_frame(self, head, why);
        return;
    }

    /* A blank line is a keepalive, not a malformed frame. */
    if (length > 0)
        dispatch_line(self, line);
}

static void
on_bytes_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ClawtClient) self = user_data;
    g_autoptr(GBytes) bytes = NULL;

    bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result,
                                             NULL);

    /*
     * A read from a connection already let go of: dropped for a stalled
     * write, or closed by the caller.  It is not this connection's
     * hang-up, and acting on it could tear down a newer one.
     */
    if (G_INPUT_STREAM(source) != self->input)
        return;

    if (bytes == NULL || g_bytes_get_size(bytes) == 0) {
        handle_disconnect(self, "the daemon closed the connection");
        return;
    }

    clawt_line_reader_append(self->inbound, g_bytes_get_data(bytes, NULL),
                             g_bytes_get_size(bytes));
    next_line(self);
}

static void
read_next(ClawtClient *self)
{
    if (self->input == NULL)
        return;

    /*
     * Armed on the client's *own* context, always.
     *
     * An async read attaches to whatever is thread-default at the moment
     * it is called, and dispatching a source pushes nothing -- so a
     * reconnect, which happens from a timeout callback, armed the reader
     * on the *global* default instead.  The socket then belonged to a
     * loop nobody was running: the client reconnected, said hello, and
     * never received another line.  That is the same failure the
     * reconnect timer had, one function along, and it is invisible in a
     * client whose context happens to be the default -- which is both
     * graphical clients and neither embedded one.
     *
     * A reference for the life of the read.  A connected client always
     * has a read or a line turn outstanding, so dropping the last
     * reference to one left GIO holding a pointer to a freed object, and
     * the next line to arrive read it.  The server's Client is reference
     * counted for the same reason.
     *
     * Into bytes of the read's own rather than a buffer in this object:
     * a cancelled read may still be writing when the next connection's
     * begins.
     */
    if (self->context != NULL)
        g_main_context_push_thread_default(self->context);

    g_input_stream_read_bytes_async(self->input, READ_CHUNK_BYTES,
                                    G_PRIORITY_DEFAULT, self->io_cancel,
                                    on_bytes_read, g_object_ref(self));

    if (self->context != NULL)
        g_main_context_pop_thread_default(self->context);
}

/* ── Connecting ──────────────────────────────────────────────────── */

/* SHA-256 of a certificate's DER encoding, lowercase hex. */
gchar *
clawt_tls_certificate_pin(GTlsCertificate *certificate)
{
    g_autoptr(GByteArray) der = NULL;

    g_return_val_if_fail(G_IS_TLS_CERTIFICATE(certificate), NULL);

    g_object_get(certificate, "certificate", &der, NULL);
    if (der == NULL)
        return NULL;
    return g_compute_checksum_for_data(G_CHECKSUM_SHA256, der->data, der->len);
}

static gboolean
on_accept_certificate(GTlsConnection       *connection,
                      GTlsCertificate      *peer_certificate,
                      GTlsCertificateFlags  errors,
                      gpointer              user_data)
{
    ClawtClient *self = user_data;

    (void)connection;

    /*
     * A pinned certificate is accepted when -- and only when -- it is the
     * one pinned, whatever a CA would say: that is what a self-signed
     * daemon needs, and it is stricter than validation, not looser.
     */
    if (self->tls_pin != NULL) {
        g_autofree gchar *pin = clawt_tls_certificate_pin(peer_certificate);

        if (pin != NULL && g_ascii_strcasecmp(pin, self->tls_pin) == 0)
            return TRUE;
        g_warning("ipc: the daemon's certificate (%s) is not the pinned one; "
                  "refusing it", pin != NULL ? pin : "unreadable");
        return FALSE;
    }

    g_warning("ipc: accepting the daemon's certificate without validating "
              "it (0x%x); anything answering on that address is trusted",
              (guint)errors);

    return TRUE;
}

static void
on_socket_client_event(GSocketClient       *client,
                       GSocketClientEvent   event,
                       GSocketConnectable  *connectable,
                       GIOStream           *connection,
                       gpointer             user_data)
{
    (void)client;
    (void)connectable;

    if (event != G_SOCKET_CLIENT_TLS_HANDSHAKING)
        return;

    g_signal_connect(connection, "accept-certificate",
                     G_CALLBACK(on_accept_certificate), user_data);
}

/*
 * What the handshake sends: `control.hello` with the token, or
 * `device.redeem` with a pairing code when one is waiting.
 *
 * Both kinds are spelled as literals for `make parity`, which cannot see
 * a kind built at runtime.
 */
static JsonNode *
hello_payload(ClawtClient *self, const gchar **kind)
{
    g_autoptr(JsonBuilder) builder = NULL;

    if (self->hello_func != NULL) {
        JsonNode *payload = NULL;

        *kind = self->hello_func(self, &payload, self->hello_data);
        return payload;
    }

    if (self->pair_code != NULL) {
        *kind = "device.redeem";

        builder = json_builder_new();
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "code");
        json_builder_add_string_value(builder, self->pair_code);

        if (self->pair_name != NULL) {
            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, self->pair_name);
        }

        json_builder_end_object(builder);

        return json_builder_get_root(builder);
    }

    *kind = "control.hello";

    if (self->token == NULL)
        return NULL;

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "token");
    json_builder_add_string_value(builder, self->token);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/*
 * A redeemed code is spent, whatever the answer: a second try with the
 * same digits would only count against the guess limit.  On success the
 * token the daemon issued becomes this client's, so a reconnect says an
 * ordinary hello with it.
 */
static void
adopt_hello_reply(ClawtClient *self, const gchar *kind, JsonNode *reply)
{
    JsonObject *payload;

    if (g_strcmp0(kind, "device.redeem") != 0)
        return;

    if (self->pair_code != NULL)
        memset(self->pair_code, 0, strlen(self->pair_code));

    g_clear_pointer(&self->pair_code, g_free);

    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return;

    payload = json_node_get_object(reply);

    if (payload == NULL)
        return;

    if (json_object_has_member(payload, "token")) {
        g_free(self->token);
        self->token = g_strdup(
            json_object_get_string_member(payload, "token"));
    }

    if (json_object_has_member(payload, "id")) {
        g_free(self->device_id);
        self->device_id = g_strdup(
            json_object_get_string_member(payload, "id"));
    }
}

/*
 * The handshake, over the same reader as everything else.
 *
 * It used to read the socket directly, which deadlocks an in-process
 * client: the daemon that must answer runs on the thread now blocked
 * waiting for its answer.  Going through the ordinary request path means
 * the context keeps turning, so a host that embeds the daemon and
 * connects to it -- cmacs, most of all -- works.
 */
static gboolean
say_hello(ClawtClient *self, GError **error)
{
    g_autoptr(JsonNode) payload = NULL;
    g_autoptr(JsonNode) reply = NULL;
    const gchar *kind = NULL;

    payload = hello_payload(self, &kind);
    reply = clawt_client_request(self, kind, g_steal_pointer(&payload),
                                 error);
    adopt_hello_reply(self, kind, reply);

    return reply != NULL;
}

/*
 * The socket client, configured but not yet used.
 *
 * Shared by the blocking and the async connect so the TLS decision --
 * and, more to the point, the deliberate per-connection acceptance of an
 * unvalidated certificate -- is made in exactly one place.  Two copies of
 * that is how one path ends up validating and the other not.
 */
static GSocketClient *
make_socket_client(ClawtClient *self)
{
    GSocketClient *socket_client = g_socket_client_new();

    if (self->socket_path == NULL && self->tls) {
        g_socket_client_set_tls(socket_client, TRUE);

        /*
         * Accepting an unvalidated certificate is done by answering the
         * handshake rather than by clearing a validation-flags field,
         * which GLib deprecated precisely because clearing it silently
         * accepted everything for ever.  Here the decision is made per
         * connection and only when explicitly asked for.
         */
        if (self->accept_unknown_certificate || self->tls_pin != NULL)
            g_signal_connect(socket_client, "event",
                             G_CALLBACK(on_socket_client_event), self);
    }

    return socket_client;
}

/*
 * A network connection is armed with keepalive; a unix one has nothing
 * to arm.
 *
 * Without it a route that goes away -- a laptop that suspends, a tailnet
 * that reconnects somewhere else -- leaves this end holding a read that
 * will never complete.  Nothing fails, so handle_disconnect() never
 * runs, so the reconnect this client already knows how to do never
 * happens: the window stays connected, shows no new message for the rest
 * of the day, and the next thing typed into it waits out the request
 * timeout and is lost.  Measured against a black-holed proxy: 150
 * seconds with `connected=yes` throughout and not one of the events sent
 * in that time.
 */
static void
arm_keepalive(ClawtClient *self, GSocketConnection *connection)
{
    GSocket *socket = g_socket_connection_get_socket(connection);
    g_autoptr(GError) local = NULL;

    if (socket != NULL && !clawt_ipc_socket_keepalive(socket, &local))
        g_warning("ipc: %s; a connection to %s:%u that goes away "
                  "may not be noticed", local->message, self->host,
                  self->port);
}

/*
 * Everything between having a connection and having said hello.
 *
 * The reader starts before the handshake, and the handshake goes through
 * it like every other request.  One reader owns the stream for the whole
 * life of the connection; nothing else ever reads it.
 */
static void
adopt_connection(ClawtClient *self, GSocketConnection *connection)
{
    self->stream = G_IO_STREAM(g_object_ref(connection));
    self->connection = g_object_ref(connection);
    self->input = g_object_ref(g_io_stream_get_input_stream(self->stream));
    self->inbound = clawt_line_reader_new(CLAWT_IPC_MAX_FRAME_BYTES);
    self->output = g_io_stream_get_output_stream(self->stream);
    self->io_cancel = g_cancellable_new();

    ensure_context(self);
    read_next(self);
}

gboolean
clawt_client_connect(ClawtClient *self, GError **error)
{
    g_autoptr(GSocketClient) socket_client = NULL;
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GSocketAddress) address = NULL;

    g_return_val_if_fail(CLAWT_IS_CLIENT(self), FALSE);

    if (self->stream != NULL)
        return TRUE;

    socket_client = make_socket_client(self);

    if (self->socket_path != NULL) {
        address = g_unix_socket_address_new(self->socket_path);
        connection = g_socket_client_connect(socket_client,
                                             G_SOCKET_CONNECTABLE(address),
                                             NULL, error);

        if (connection == NULL) {
            /*
             * Named, with the likely cause.  "Connection refused" on its
             * own sends people hunting for a permissions problem when the
             * answer is that the daemon is not running.
             */
            g_prefix_error(error, "could not reach the daemon at %s "
                                  "(is clawtillad running?): ",
                           self->socket_path);
            return FALSE;
        }
    } else {
        connection = g_socket_client_connect_to_host(socket_client,
                                                     self->host, self->port,
                                                     NULL, error);

        if (connection == NULL) {
            g_prefix_error(error, "could not reach the daemon at %s:%u: ",
                           self->host, self->port);
            return FALSE;
        }

        arm_keepalive(self, connection);
    }

    adopt_connection(self, connection);

    if (!say_hello(self, error)) {
        clawt_client_disconnect(self);
        return FALSE;
    }

    g_signal_emit(self, signals[SIGNAL_CONNECTED], 0);

    return TRUE;
}

/* ── Connecting, again, for a moment ─────────────────────────────── */

/* A connect failure that a short wait can cure. */
static gboolean
connect_error_is_transient(const GError *error)
{
    return g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK) ||
           g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED) ||
           g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
}

gboolean
clawt_client_connect_with_retry(ClawtClient *self, guint budget_ms,
                                GError **error)
{
    gint64 deadline;
    gulong wait_ms = 50;

    g_return_val_if_fail(CLAWT_IS_CLIENT(self), FALSE);

    deadline = g_get_monotonic_time() + (gint64)budget_ms * 1000;

    for (;;) {
        g_autoptr(GError) attempt = NULL;
        gint64 left_us;

        if (clawt_client_connect(self, &attempt))
            return TRUE;

        left_us = deadline - g_get_monotonic_time();

        if (!connect_error_is_transient(attempt) || left_us <= 0) {
            g_propagate_error(error, g_steal_pointer(&attempt));
            return FALSE;
        }

        g_usleep(MIN((gint64)wait_ms * 1000, left_us));
        wait_ms = MIN(wait_ms * 2, 1000);
    }
}

/* ── Connecting without blocking ─────────────────────────────────── */

/*
 * clawt_client_connect() blocks in g_socket_client_connect*(), and
 * clawt_client_request() -- which the handshake goes through -- turns the
 * context while it waits.  Both are fine for a process whose whole job is
 * this client, and neither is fine for a host that has borrowed its main
 * loop to us.
 *
 * In cmacs the loop being turned is the editor's, and turning it from
 * inside a primitive re-enters Lisp at a point Emacs does not expect; a
 * `--gowl' session is also the compositor, so a remote host that is slow
 * to answer -- DNS, a TLS handshake, a tailnet that has moved -- freezes
 * the desktop for as long as it takes.
 *
 * So the whole sequence has an async form: connect, then handshake, then
 * the `connected' signal, with nothing turning a loop that is not ours.
 */

typedef struct {
    ClawtClient   *client;
    GSocketClient *socket_client;   /* kept alive across the connect */
    const gchar   *hello_kind;      /* static: which handshake was sent */
} ConnectAttempt;

static void
connect_attempt_free(gpointer data)
{
    ConnectAttempt *attempt = data;

    g_clear_object(&attempt->socket_client);
    g_free(attempt);
}

/*
 * The remembered subscription went out on an async connect; a cursor the
 * daemon could not resume from is a hole, said as on a reconnect.
 */
static void
on_wanted_subscribe_done(GObject *source, GAsyncResult *result,
                         gpointer user_data)
{
    ClawtClient *self = CLAWT_CLIENT(source);
    g_autoptr(GError) error = NULL;
    gboolean resumed = TRUE;

    (void)user_data;

    /*
     * Debug, not a warning: the usual failure is the connection going
     * away before the reply, and the reconnect that follows subscribes
     * again with the intent still recorded.
     */
    if (!clawt_client_subscribe_finish(self, result, &resumed, &error)) {
        g_debug("client: the subscription sent on connecting failed: %s",
                error->message);
        return;
    }

    if (!resumed)
        g_signal_emit(self, signals[SIGNAL_RESYNC], 0);
}

static void
on_hello_finished(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtClient *self = CLAWT_CLIENT(source);
    g_autoptr(GTask) task = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;

    reply = clawt_client_request_finish(self, result, &error);

    {
        ConnectAttempt *attempt = g_task_get_task_data(task);

        adopt_hello_reply(self,
                          attempt != NULL ? attempt->hello_kind : NULL,
                          reply);
    }

    if (reply == NULL) {
        /*
         * A refused handshake leaves a live socket the caller never
         * learns about, so it is dropped here rather than left for a
         * later connect() to find already set.
         */
        clawt_client_disconnect(self);
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    /*
     * A subscription asked for before there was a connection goes out
     * now.  Only the reconnect path honoured it, so a host that asked
     * and then connected asynchronously -- clawtilla-lrg does exactly
     * that, at startup -- was connected, drew the fleet it fetched, and
     * never heard another event: no new message, no decision, no paired
     * device, until the daemon happened to restart.  On this client's
     * own context, so the reply lands on the loop the host turns.
     */
    if (self->subscribe_wanted) {
        if (self->context != NULL)
            g_main_context_push_thread_default(self->context);

        clawt_client_subscribe_async(self, self->cursor, NULL,
                                     on_wanted_subscribe_done, NULL);

        if (self->context != NULL)
            g_main_context_pop_thread_default(self->context);
    }

    g_signal_emit(self, signals[SIGNAL_CONNECTED], 0);
    g_task_return_boolean(task, TRUE);
}

static void
on_connected(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GSocketClient *socket_client = G_SOCKET_CLIENT(source);
    g_autoptr(GTask) task = user_data;
    ClawtClient *self = g_task_get_source_object(task);
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) payload = NULL;
    GCancellable *cancellable;

    if (self->socket_path != NULL)
        connection = g_socket_client_connect_finish(socket_client, result,
                                                    &error);
    else
        connection = g_socket_client_connect_to_host_finish(socket_client,
                                                            result, &error);

    if (connection == NULL) {
        if (self->socket_path != NULL)
            g_prefix_error(&error, "could not reach the daemon at %s "
                                   "(is clawtillad running?): ",
                           self->socket_path);
        else
            g_prefix_error(&error, "could not reach the daemon at %s:%u: ",
                           self->host, self->port);

        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    if (self->socket_path == NULL)
        arm_keepalive(self, connection);

    adopt_connection(self, connection);

    {
        ConnectAttempt *attempt = g_task_get_task_data(task);
        const gchar *kind = NULL;

        payload = hello_payload(self, &kind);

        if (attempt != NULL)
            attempt->hello_kind = kind;
    }

    /*
     * The cancellable is read into a local first.  Argument evaluation
     * order is unspecified, so g_task_get_cancellable(task) sharing an
     * argument list with g_steal_pointer(&task) is free to run second and
     * be handed the NULL the steal just left behind -- which is a
     * GLib-GIO-FATAL-CRITICAL, not a quiet wrong answer.
     */
    cancellable = g_task_get_cancellable(task);

    {
        ConnectAttempt *attempt = g_task_get_task_data(task);
        const gchar *kind = (attempt != NULL && attempt->hello_kind != NULL)
                            ? attempt->hello_kind : "control.hello";

        clawt_client_request_async(self, kind, g_steal_pointer(&payload),
                                   cancellable, on_hello_finished,
                                   g_steal_pointer(&task));
    }
}

void
clawt_client_connect_async(ClawtClient         *self,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;
    ConnectAttempt *attempt;

    g_return_if_fail(CLAWT_IS_CLIENT(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_client_connect_async);

    if (self->stream != NULL) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    /*
     * The reader is armed on this client's own context, and the context
     * is whatever was thread-default when the connection was adopted.
     * Deciding it here instead means an async connect started from a
     * timeout callback -- which pushes nothing -- still lands on the
     * caller's loop rather than on the global default.
     */
    ensure_context(self);

    attempt = g_new0(ConnectAttempt, 1);
    attempt->client = self;
    attempt->socket_client = make_socket_client(self);
    g_task_set_task_data(task, attempt, connect_attempt_free);

    if (self->socket_path != NULL) {
        g_autoptr(GSocketAddress) address =
            g_unix_socket_address_new(self->socket_path);

        g_socket_client_connect_async(attempt->socket_client,
                                      G_SOCKET_CONNECTABLE(address),
                                      cancellable, on_connected,
                                      g_steal_pointer(&task));
    } else {
        g_socket_client_connect_to_host_async(attempt->socket_client,
                                              self->host, self->port,
                                              cancellable, on_connected,
                                              g_steal_pointer(&task));
    }
}

gboolean
clawt_client_connect_finish(ClawtClient   *self,
                            GAsyncResult  *result,
                            GError       **error)
{
    g_return_val_if_fail(CLAWT_IS_CLIENT(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── A call's media, on a connection of its own ──────────────────── */

/* The answer to call.media is one short line. */
#define MEDIA_ANSWER_MAX (64 * 1024)

typedef struct {
    GIOStream  *stream;
    gchar      *request;   /* the line; it holds the token */
    GByteArray *got;       /* the answer so far, and what follows it */
    guint8      chunk[4096];
} MediaOpen;

static void
media_open_free(gpointer data)
{
    MediaOpen *open = data;

    if (open->stream != NULL) {
        g_io_stream_close(open->stream, NULL, NULL);
        g_object_unref(open->stream);
    }
    explicit_bzero(open->request, strlen(open->request));
    g_free(open->request);
    g_byte_array_unref(open->got);
    g_free(open);
}

static void on_media_answer(GObject *source, GAsyncResult *result,
                            gpointer user_data);

static void
read_media_answer(GTask *task)
{
    MediaOpen *open = g_task_get_task_data(task);

    g_input_stream_read_async(g_io_stream_get_input_stream(open->stream),
                              open->chunk, sizeof open->chunk,
                              G_PRIORITY_DEFAULT, g_task_get_cancellable(task),
                              on_media_answer, task);
}

static void
on_media_answer(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    MediaOpen *open = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) answer = NULL;
    g_autofree gchar *line = NULL;
    const guint8 *end;
    gssize got = g_input_stream_read_finish(G_INPUT_STREAM(source), result,
                                            &error);
    gsize length;

    if (got <= 0) {
        if (error == NULL)
            g_set_error_literal(&error, CLAWT_ERROR,
                                CLAWT_ERROR_NOT_CONNECTED,
                                "the daemon closed the call's connection");
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_byte_array_append(open->got, open->chunk, (guint)got);
    end = memchr(open->got->data, '\n', open->got->len);
    if (end == NULL) {
        if (open->got->len > MEDIA_ANSWER_MAX)
            g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                                    "that is not an answer to call.media");
        else
            read_media_answer(g_steal_pointer(&task));
        return;
    }

    length = (gsize)(end - open->got->data);
    line = g_strndup((const gchar *)open->got->data, length);
    answer = clawt_ipc_frame_from_line(line, &error);
    if (answer != NULL && clawt_ipc_frame_is_error(answer))
        error = clawt_ipc_frame_to_error(answer);
    if (error != NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }
    g_byte_array_remove_range(open->got, 0, (guint)length + 1);
    g_task_return_pointer(task, g_steal_pointer(&open->stream),
                          g_object_unref);
}

static void
on_media_asked(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;

    if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result,
                                          NULL, &error))
        g_task_return_error(task, g_steal_pointer(&error));
    else
        read_media_answer(g_steal_pointer(&task));
}

static void
on_media_connected(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = user_data;
    ClawtClient *self = g_task_get_source_object(task);
    MediaOpen *open = g_task_get_task_data(task);
    GCancellable *cancellable = g_task_get_cancellable(task);
    g_autoptr(GError) error = NULL;
    GSocketConnection *connection = self->socket_path != NULL
        ? g_socket_client_connect_finish(G_SOCKET_CLIENT(source), result,
                                         &error)
        : g_socket_client_connect_to_host_finish(G_SOCKET_CLIENT(source),
                                                 result, &error);

    if (connection == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }
    if (self->socket_path == NULL)
        arm_keepalive(self, connection);

    open->stream = G_IO_STREAM(connection);
    g_output_stream_write_all_async(
        g_io_stream_get_output_stream(open->stream), open->request,
        strlen(open->request), G_PRIORITY_DEFAULT, cancellable,
        on_media_asked, g_steal_pointer(&task));
}

void
clawt_client_open_media_async(ClawtClient         *self,
                              const gchar         *call,
                              const gchar         *token,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data)
{
    g_autoptr(GSocketClient) socket_client = NULL;
    g_autoptr(JsonObject) object = NULL;
    g_autoptr(JsonNode) request = NULL;
    MediaOpen *open;
    GTask *task;

    g_return_if_fail(CLAWT_IS_CLIENT(self));
    g_return_if_fail(call != NULL && token != NULL);

    object = json_object_new();
    json_object_set_string_member(object, "call", call);
    json_object_set_string_member(object, "token", token);
    request = clawt_ipc_request_new("call.media", "media");
    clawt_ipc_frame_set_payload(request, json_node_init_object(
        json_node_alloc(), object));

    open = g_new0(MediaOpen, 1);
    open->got = g_byte_array_new();
    open->request = clawt_ipc_frame_to_line(request);

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_client_open_media_async);
    g_task_set_task_data(task, open, media_open_free);

    socket_client = make_socket_client(self);
    if (self->socket_path != NULL) {
        g_autoptr(GSocketAddress) address =
            g_unix_socket_address_new(self->socket_path);

        g_socket_client_connect_async(socket_client,
                                      G_SOCKET_CONNECTABLE(address),
                                      cancellable, on_media_connected, task);
    } else {
        g_socket_client_connect_to_host_async(socket_client, self->host,
                                              self->port, cancellable,
                                              on_media_connected, task);
    }
}

GIOStream *
clawt_client_open_media_finish(ClawtClient   *self,
                               GAsyncResult  *result,
                               GBytes       **first,
                               GError       **error)
{
    MediaOpen *open;

    g_return_val_if_fail(CLAWT_IS_CLIENT(self), NULL);
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    open = g_task_get_task_data(G_TASK(result));
    if (first != NULL)
        *first = open->got->len > 0
            ? g_bytes_new(open->got->data, open->got->len) : NULL;
    return g_task_propagate_pointer(G_TASK(result), error);
}

void
clawt_client_disconnect(ClawtClient *self)
{
    g_return_if_fail(CLAWT_IS_CLIENT(self));

    if (self->reconnect_source != NULL) {
        g_source_destroy(self->reconnect_source);
        g_clear_pointer(&self->reconnect_source, g_source_unref);
    }

    if (self->stream == NULL)
        return;

    /*
     * The socket is closed first, always: closing a TLS stream sends a
     * close-notify, a blocking write to a peer that may have stopped
     * reading -- the hang abandon_connection() avoids, reached from here
     * instead.  It is not only a frame in flight that makes that write
     * block: the async write that filled the kernel's send buffer has
     * already completed, so "nothing writing, buffer full" is ordinary.
     * The line protocol never relies on a close-notify.
     */
    if (self->connection != NULL)
        g_socket_close(g_socket_connection_get_socket(self->connection),
                       NULL);

    drop_writes(self);
    g_io_stream_close(self->stream, NULL, NULL);

    drop_inbound(self);
    g_clear_object(&self->input);
    g_clear_object(&self->connection);
    g_clear_object(&self->stream);
    self->output = NULL;

    /*
     * Outstanding requests are failed, not abandoned.  An async caller
     * whose GTask is never completed waits for ever -- a spinner that
     * never stops -- and a synchronous one sat out its full two-minute
     * timeout before reporting the wrong reason.
     */
    fail_all_pending(self, CLAWT_ERROR_NOT_CONNECTED,
                     "the connection was closed");
}

/* ── Requests ────────────────────────────────────────────────────── */

/*
 * Registers a request and sends it.
 *
 * Returns: (transfer none) (nullable): the pending slot, or %NULL
 */
static Pending *
begin_request(ClawtClient *self, const gchar *kind, JsonNode *payload,
              gchar **out_id, GError **error)
{
    g_autoptr(JsonNode) request = NULL;
    g_autofree gchar *id = NULL;
    Pending *pending;

    if (self->stream == NULL) {
        /*
         * g_clear_pointer, not json_node_unref: the payload is optional
         * and a plain unref of %NULL trips an assertion inside json-glib,
         * which is a confusing way to be told you are not connected.
         */
        g_clear_pointer(&payload, json_node_unref);

        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                            "not connected to the daemon");
        return NULL;
    }

    id = g_strdup_printf("r%u", ++self->request_serial);
    request = clawt_ipc_request_new(kind, id);

    if (payload != NULL)
        clawt_ipc_frame_set_payload(request, payload);

    /*
     * Run from an agent's shell (CLAWTILLA_AGENT_ID is set on every
     * agent's process): say which agent, so a change this makes is
     * attributed to it in the change notes.  The daemon treats it as a
     * name, never as a credential.
     */
    {
        const gchar *acting = g_getenv("CLAWTILLA_AGENT_ID");

        if (acting != NULL && *acting != '\0' &&
            JSON_NODE_HOLDS_OBJECT(request)) {
            const gchar *room = g_getenv("CLAWTILLA_ROOM_ID");

            json_object_set_string_member(json_node_get_object(request),
                                          "acting_agent", acting);

            /* Which of its conversations, so work made from it reports
             * back there (VENTURE #974).  As much a hint as the name. */
            if (room != NULL && *room != '\0')
                json_object_set_string_member(json_node_get_object(request),
                                              "acting_room", room);
        }
    }

    pending = g_new0(Pending, 1);
    g_hash_table_insert(self->pending, g_strdup(id), pending);

    if (!send_frame(self, request, error)) {
        g_hash_table_remove(self->pending, id);
        return NULL;
    }

    *out_id = g_steal_pointer(&id);

    return pending;
}

static JsonNode *
finish_request(ClawtClient *self, const gchar *id, const gchar *kind,
               gint timeout_seconds, GError **error)
{
    Pending *pending = g_hash_table_lookup(self->pending, id);
    JsonNode *result = NULL;

    if (pending == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the request went missing before it was answered");
        return NULL;
    }

    if (pending->error != NULL) {
        g_propagate_error(error, g_steal_pointer(&pending->error));
    } else if (!pending->done) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
                    "the daemon did not answer %s within %d seconds",
                    kind, timeout_seconds);
    } else if (clawt_ipc_frame_is_error(pending->reply)) {
        g_propagate_error(error, clawt_ipc_frame_to_error(pending->reply));
    } else {
        result = reply_node(pending->reply);
    }

    g_hash_table_remove(self->pending, id);

    return result;
}

JsonNode *
clawt_client_request(ClawtClient  *self,
                     const gchar  *kind,
                     JsonNode     *payload,
                     GError      **error)
{
    return clawt_client_request_full(self, kind, payload,
                                     default_timeout_seconds, error);
}

/*
 * Only wakes the context: the waiting loop reads the clock itself.
 * Kept armed, since a second wake-up after a spurious one is harmless
 * and the loop destroys the source when it is done either way.
 */
static gboolean
wake_at_deadline(gpointer user_data)
{
    (void)user_data;

    return G_SOURCE_CONTINUE;
}

JsonNode *
clawt_client_request_full(ClawtClient  *self,
                          const gchar  *kind,
                          JsonNode     *payload,
                          gint          timeout_seconds,
                          GError      **error)
{
    g_autoptr(ClawtClient) held = NULL;
    g_autofree gchar *id = NULL;
    g_autoptr(GSource) wake = NULL;
    Pending *pending;
    gint64 deadline;

    g_return_val_if_fail(CLAWT_IS_CLIENT(self), NULL);
    g_return_val_if_fail(kind != NULL, NULL);

    /*
     * Held for the wait.  The iteration below dispatches whatever else
     * the caller's loop has, and in a graphical client that includes
     * switching to another connection, which drops this one: the loop
     * then read the stream and the pending table of a freed client.
     */
    held = g_object_ref(self);

    if (timeout_seconds <= 0)
        timeout_seconds = default_timeout_seconds;

    pending = begin_request(self, kind, payload, &id, error);

    if (pending == NULL)
        return NULL;

    deadline = g_get_monotonic_time() +
               ((gint64)timeout_seconds * G_USEC_PER_SEC);

    /*
     * Something on the context has to fire at the deadline, or the
     * deadline is never looked at.  The blocking iteration below sleeps
     * until a source is ready, and the reader's is the only one here: a
     * daemon that took the request and never answered held the caller
     * for ever, whatever timeout it asked for -- the policy hook's 3600
     * seconds among them, which is why Claude Code's own timeout was
     * all that ever ended it.  Milliseconds, not
     * g_timeout_source_new_seconds(): that one rounds its expiry to a
     * shared mark within the second and can fire a little early, and an
     * early wake-up would sleep again until the next.
     */
    wake = g_timeout_source_new((guint)MIN((guint64)timeout_seconds * 1000,
                                           (guint64)G_MAXUINT));
    g_source_set_callback(wake, wake_at_deadline, NULL, NULL);
    g_source_attach(wake, self->context);

    /*
     * Iterate the context rather than reading the socket.
     *
     * The reader is already running there and owns the stream; a second
     * read here would race it for lines. Iterating also means a caller
     * inside a main loop -- the GTK client, most of all -- keeps
     * dispatching everything else while it waits, instead of freezing.
     */
    while (!pending->done && g_get_monotonic_time() < deadline) {
        if (self->stream == NULL)
            break;

        g_main_context_iteration(self->context, TRUE);

        /*
         * Looked up again rather than reused: iterating the context can
         * complete this request, and completing it removes and frees the
         * slot.  The table itself is never rebuilt -- the entry is what
         * goes away.
         */
        pending = g_hash_table_lookup(self->pending, id);

        if (pending == NULL)
            break;
    }

    g_source_destroy(wake);

    return finish_request(self, id, kind, timeout_seconds, error);
}

void
clawt_client_request_async(ClawtClient         *self,
                           const gchar         *kind,
                           JsonNode            *payload,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;
    g_autofree gchar *id = NULL;
    g_autoptr(GError) error = NULL;
    Pending *pending;

    g_return_if_fail(CLAWT_IS_CLIENT(self));
    g_return_if_fail(kind != NULL);

    task = g_task_new(self, cancellable, callback, user_data);

    /*
     * No thread.  The reply is delivered by the reader that is already
     * running on this context; handing the whole request to a worker
     * thread would put a second reader on the same stream, which is the
     * bug this replaced.
     */
    pending = begin_request(self, kind, payload, &id, &error);

    if (pending == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    pending->task = g_object_ref(task);

    /*
     * A reply that arrived while the request was being registered is
     * already sitting in the slot; hand it over rather than waiting for a
     * reader that has nothing left to read.
     */
    if (pending->done)
        complete_pending(self, pending->reply);
}

/*
 * Ends one async request before its reply: its deadline passed, or its
 * caller cancelled it.  A reply arriving afterwards finds no waiter and
 * is dropped, as for a synchronous caller that gave up.
 */
typedef struct {
    gatomicrefcount  refs;
    GWeakRef         client;
    GMainContext    *context;   /* the client's, so a cancel needs no client */
    gchar           *id;
    gint             code;
} PendingEnd;

static void
pending_end_free(gpointer data)
{
    PendingEnd *end = data;

    if (!g_atomic_ref_count_dec(&end->refs))
        return;

    g_weak_ref_clear(&end->client);
    if (end->context != NULL)
        g_main_context_unref(end->context);
    g_free(end->id);
    g_free(end);
}

static PendingEnd *
pending_end_ref(PendingEnd *end)
{
    g_atomic_ref_count_inc(&end->refs);

    return end;
}

static gboolean
end_pending(gpointer data)
{
    PendingEnd *end = data;
    g_autoptr(ClawtClient) self = g_weak_ref_get(&end->client);
    Pending *pending;
    g_autoptr(GTask) task = NULL;

    if (self == NULL)
        return G_SOURCE_REMOVE;

    pending = g_hash_table_lookup(self->pending, end->id);
    if (pending == NULL || pending->done || pending->task == NULL)
        return G_SOURCE_REMOVE;

    pending->done = TRUE;

    /* The timer is the one dispatching, if it was: it goes by itself. */
    if (end->code == CLAWT_ERROR_TIMEOUT)
        g_clear_pointer(&pending->deadline, g_source_unref);

    task = g_steal_pointer(&pending->task);
    g_task_return_new_error(task, CLAWT_ERROR, end->code, "%s",
                            end->code == CLAWT_ERROR_TIMEOUT
                                ? "the daemon did not answer in time"
                                : "the request was cancelled");
    g_hash_table_remove(self->pending, end->id);

    return G_SOURCE_REMOVE;
}

static PendingEnd *
pending_end_new(ClawtClient *self, const gchar *id, gint code)
{
    PendingEnd *end = g_new0(PendingEnd, 1);

    g_atomic_ref_count_init(&end->refs);
    g_weak_ref_init(&end->client, self);
    end->context = (self->context != NULL)
        ? g_main_context_ref(self->context) : NULL;
    end->id = g_strdup(id);
    end->code = code;

    return end;
}

/*
 * The cancellable's handler may run on any thread, and must not free
 * the request it belongs to (that would disconnect it from inside its
 * own handler): it only schedules the end on the client's context,
 * for its next iteration.
 */
static void
on_pending_cancelled(GCancellable *cancellable, gpointer user_data)
{
    PendingEnd *end = user_data;
    GSource *idle;

    (void)cancellable;

    /*
     * No reference on the client here.  This runs on whatever thread
     * cancelled, and a strong ref taken here could be the last one when
     * it is dropped -- finalizing the client, its socket and its sources
     * off the thread that owns them.  The end shares this record (the
     * same weak ref, the client's context held since the request began)
     * and looks the client up on that context, where dropping it is
     * safe.
     *
     * An idle, never g_main_context_invoke(): that runs the end at once
     * when this thread owns the context, and the end frees the request,
     * which disconnects this very handler -- a deadlock in GCancellable.
     */
    idle = g_idle_source_new();
    g_source_set_callback(idle, end_pending, pending_end_ref(end),
                          pending_end_free);
    g_source_attach(idle, end->context);
    g_source_unref(idle);
}

void
clawt_client_request_async_full(ClawtClient         *self,
                                const gchar         *kind,
                                JsonNode            *payload,
                                guint                timeout_seconds,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;
    g_autofree gchar *id = NULL;
    g_autoptr(GError) error = NULL;
    Pending *pending;

    g_return_if_fail(CLAWT_IS_CLIENT(self));
    g_return_if_fail(kind != NULL);

    task = g_task_new(self, cancellable, callback, user_data);

    /*
     * The end is ours to say: CLAWT_ERROR_CANCELLED or _TIMEOUT, as
     * end_pending() returns it, rather than GTask replacing a cancelled
     * request's error with GIO's own.
     */
    g_task_set_check_cancellable(task, FALSE);

    if (cancellable != NULL && g_cancellable_is_cancelled(cancellable)) {
        g_clear_pointer(&payload, json_node_unref);
        g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_CANCELLED,
                                "the request was cancelled");
        return;
    }

    pending = begin_request(self, kind, payload, &id, &error);

    if (pending == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    pending->task = g_object_ref(task);

    if (pending->done) {
        complete_pending(self, pending->reply);
        return;
    }

    if (timeout_seconds > 0) {
        pending->deadline = g_timeout_source_new_seconds(timeout_seconds);
        g_source_set_callback(pending->deadline, end_pending,
                              pending_end_new(self, id, CLAWT_ERROR_TIMEOUT),
                              pending_end_free);
        g_source_attach(pending->deadline, self->context);
    }

    if (cancellable != NULL) {
        pending->cancellable = g_object_ref(cancellable);
        pending->cancel_id = g_cancellable_connect(
            cancellable, G_CALLBACK(on_pending_cancelled),
            pending_end_new(self, id, CLAWT_ERROR_CANCELLED),
            pending_end_free);
    }
}

JsonNode *
clawt_client_request_finish(ClawtClient   *self,
                            GAsyncResult  *result,
                            GError       **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

gboolean
clawt_client_subscribe(ClawtClient  *self,
                       guint64       cursor,
                       gboolean     *out_resumed,
                       GError      **error)
{
    g_autoptr(ClawtClient) held = NULL;
    g_autoptr(JsonNode) payload = NULL;
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *object;
    gboolean resumed;

    g_return_val_if_fail(CLAWT_IS_CLIENT(self), FALSE);

    /* the request iterates the context; the reply is adopted after it */
    held = g_object_ref(self);
    payload = build_subscribe_payload(self, cursor);

    /*
     * Recorded before the request, not after it.  Asking for the event
     * stream while the socket happens to be down is a request that
     * fails; it is not somebody changing their mind, and a reconnect has
     * to honour it.
     */
    self->subscribe_wanted = TRUE;

    reply = clawt_client_request(self, "control.subscribe",
                                 g_steal_pointer(&payload), error);

    if (reply == NULL)
        return FALSE;

    object = JSON_NODE_HOLDS_OBJECT(reply) ? json_node_get_object(reply)
                                           : NULL;
    resumed = adopt_subscribe_reply(self, object);

    if (out_resumed != NULL)
        *out_resumed = resumed;

    return TRUE;
}

/*
 * The same, for a host that cannot afford to have its loop turned.
 *
 * clawt_client_subscribe() goes through the blocking request, which
 * iterates the context while it waits -- the second half of the problem
 * clawt_client_connect_async() solves, and just as reachable: a client
 * subscribes immediately after connecting, so an embedder that took the
 * async connect and then this would be blocked anyway.
 *
 * `subscribe_wanted' is set before the request goes out, not after the
 * reply arrives, so a disconnect in between still re-subscribes on
 * reconnect.  That is deliberate and matches the blocking form.
 */
static void
on_subscribe_finished(GObject *source, GAsyncResult *result,
                      gpointer user_data)
{
    ClawtClient *self = CLAWT_CLIENT(source);
    g_autoptr(GTask) task = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    JsonObject *object;
    gboolean resumed;

    reply = clawt_client_request_finish(self, result, &error);

    if (reply == NULL) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    object = JSON_NODE_HOLDS_OBJECT(reply) ? json_node_get_object(reply)
                                           : NULL;
    resumed = adopt_subscribe_reply(self, object);

    g_task_return_boolean(task, resumed);
}

void
clawt_client_subscribe_async(ClawtClient         *self,
                             guint64              cursor,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;
    g_autoptr(JsonNode) payload = NULL;

    g_return_if_fail(CLAWT_IS_CLIENT(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_client_subscribe_async);

    payload = build_subscribe_payload(self, cursor);

    self->subscribe_wanted = TRUE;

    clawt_client_request_async(self, "control.subscribe",
                               g_steal_pointer(&payload),
                               cancellable, on_subscribe_finished,
                               g_steal_pointer(&task));
}

gboolean
clawt_client_subscribe_finish(ClawtClient   *self,
                              GAsyncResult  *result,
                              gboolean      *out_resumed,
                              GError       **error)
{
    GError *local = NULL;
    gboolean resumed;

    g_return_val_if_fail(CLAWT_IS_CLIENT(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    /*
     * The boolean the task carries is `resumed', not success -- a
     * subscribe that resumed nothing still succeeded -- so failure is
     * read off the error rather than off the return.
     */
    resumed = g_task_propagate_boolean(G_TASK(result), &local);

    if (local != NULL) {
        g_propagate_error(error, local);
        return FALSE;
    }

    if (out_resumed != NULL)
        *out_resumed = resumed;

    return TRUE;
}

static void
clawt_client_dispose(GObject *object)
{
    ClawtClient *self = CLAWT_CLIENT(object);

    self->auto_reconnect = FALSE;
    clawt_client_disconnect(self);

    G_OBJECT_CLASS(clawt_client_parent_class)->dispose(object);
}

static void
clawt_client_finalize(GObject *object)
{
    ClawtClient *self = CLAWT_CLIENT(object);

    if (self->drain_source != NULL) {
        g_source_destroy(self->drain_source);
        g_clear_pointer(&self->drain_source, g_source_unref);
    }

    /*
     * The retry timer holds a bare pointer to this object, so it must go
     * before the object does -- and destroy, not merely unref: an
     * attached source is owned by its context as well.
     */
    if (self->reconnect_source != NULL) {
        g_source_destroy(self->reconnect_source);
        g_clear_pointer(&self->reconnect_source, g_source_unref);
    }

    g_queue_free_full(g_steal_pointer(&self->incoming),
                      (GDestroyNotify)clawt_event_free);
    g_queue_free_full(g_steal_pointer(&self->outgoing),
                      (GDestroyNotify)g_bytes_unref);
    g_clear_pointer(&self->pending, g_hash_table_unref);
    g_clear_pointer(&self->context, g_main_context_unref);
    g_free(self->socket_path);
    g_free(self->host);
    g_free(self->token);
    g_free(self->pair_code);
    g_free(self->pair_name);
    g_free(self->device_id);
    g_free(self->tls_pin);
    g_free(self->epoch);
    if (self->hello_destroy != NULL && self->hello_data != NULL)
        self->hello_destroy(self->hello_data);

    G_OBJECT_CLASS(clawt_client_parent_class)->finalize(object);
}

static void
clawt_client_class_init(ClawtClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_client_dispose;
    object_class->finalize = clawt_client_finalize;

    signals[SIGNAL_CONNECTED] =
        g_signal_new("connected", CLAWT_TYPE_CLIENT, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 0);

    signals[SIGNAL_DISCONNECTED] =
        g_signal_new("disconnected", CLAWT_TYPE_CLIENT, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 0);

    /**
     * ClawtClient::resync:
     * @self: the client
     *
     * The daemon could not replay from where this client had got to.
     *
     * A reconnect asks to resume from the last cursor actually seen, and
     * the daemon replays from a bounded buffer -- so an outage longer
     * than that buffer comes back `resumed: false`, which means this
     * client has a hole in its view.  It is precisely the shape a
     * reconnect after a long outage takes, which is when it matters
     * most, and until now the only thing that happened was a warning in
     * the journal: the window went on showing state from before the
     * outage indefinitely, with nothing to say so.
     *
     * It is emitted too for an event that arrived and could not be read
     * (since 0.99.0): the same hole, one event wide.
     *
     * A client answering this re-reads whatever it holds rather than
     * waiting for events that are not coming.
     */
    signals[SIGNAL_RESYNC] =
        g_signal_new("resync", CLAWT_TYPE_CLIENT, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 0);

    /**
     * ClawtClient::event:
     * @self: the client
     * @event: what happened
     *
     * Emitted for every event from the daemon.
     */
    signals[SIGNAL_EVENT] =
        g_signal_new("event", CLAWT_TYPE_CLIENT, G_SIGNAL_RUN_LAST, 0, NULL,
                     NULL, NULL, G_TYPE_NONE, 1, CLAWT_TYPE_EVENT);

    /**
     * ClawtClient::push:
     * @self: the client
     * @payload: (nullable): the frame's payload
     *
     * Emitted for a `fed.push` frame: another fleet sending this daemon
     * something unasked, over a connection this daemon dialled.  Only a
     * daemon dialling a fleet sees one.
     */
    signals[SIGNAL_PUSH] =
        g_signal_new("push", CLAWT_TYPE_CLIENT, G_SIGNAL_RUN_LAST, 0, NULL,
                     NULL, NULL, G_TYPE_NONE, 1, JSON_TYPE_OBJECT);

    /**
     * ClawtClient::view-call:
     * @self: the client
     * @payload: (nullable): the frame's payload: `lease`, `call_id`,
     *   `endpoint` and `request` (a JSON-RPC request)
     *
     * Emitted for a `view.call` frame: the daemon asking this client to
     * run one tool for the agent it offered remote view to.  A handler
     * must not block -- the work goes to a worker, and the answer back
     * as a `view.result` request.  Only a client that offered remote
     * view (see #ClawtViewHost) is ever sent one.
     */
    signals[SIGNAL_VIEW_CALL] =
        g_signal_new("view-call", CLAWT_TYPE_CLIENT, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 1, JSON_TYPE_OBJECT);
}

static void
clawt_client_init(ClawtClient *self)
{
    self->reconnect_delay = RECONNECT_BASE_SECONDS;
    self->pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                          pending_free);
    self->incoming = g_queue_new();
    self->outgoing = g_queue_new();
    self->write_timeout_ms = WRITE_TIMEOUT_MS;
}
