/*
 * clawt-link.c - One live connection to one agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "link/clawt-link.h"
#include "clawt-line-reader.h"

#include <string.h>

/*
 * A frame larger than this is refused rather than buffered.
 *
 * Without a bound, one agent sending an unterminated line makes the daemon
 * allocate until it is killed -- taking every other agent with it.  Eight
 * megabytes is far above any real message and far below trouble.
 *
 * Applied to what accumulates, by a ClawtLineReader (VENTURE #741).  It
 * used to be compared with the length read_line_async() returned, which
 * grows its buffer until it finds a newline: by then the daemon had
 * allocated the whole line, and the link socket is bound into every
 * bwrap box, before any hello.
 */
#define MAX_FRAME_BYTES (8 * 1024 * 1024)

/* How much is read from the socket at a time; not a limit on anything. */
#define LINK_READ_CHUNK_BYTES (64 * 1024)

/*
 * The longest CLI session id a typing frame may name (VENTURE #230).
 * Real ones are UUIDs; the bound keeps an agent from parking a megabyte
 * of text in every turn record it has open.
 */
#define CLAWT_LINK_CLI_SESSION_MAX (256)

/*
 * What may wait to be written to one agent, in bytes, before the link is
 * dropped (VENTURE #607).  A frame is written at once while the socket
 * has room; only what an agent that has stopped reading leaves behind is
 * held, and holding it without a bound would grow the daemon instead of
 * blocking it.  Four of the largest frames the read side accepts.
 */
#define CLAWT_LINK_MAX_QUEUED_BYTES (4 * MAX_FRAME_BYTES)

/*
 * How long held output may sit without a byte of it being taken before
 * the link is dropped.  An agent that reads at all drains its socket in
 * well under a second; thirty of them with nothing taken is an agent
 * that is not going to.
 */
#define CLAWT_LINK_WRITE_STALL_SECONDS (30)

enum {
    SIGNAL_HELLO,
    SIGNAL_MESSAGE,
    SIGNAL_TYPING,
    SIGNAL_STEP,
    SIGNAL_FAILOVER,
    SIGNAL_CHANNEL_TURN,
    SIGNAL_CHANNEL_WAITING,
    SIGNAL_STEERED,
    SIGNAL_DELTA,
    SIGNAL_CANCELLED,
    SIGNAL_REACTION,
    SIGNAL_SESSION_DROPPED,
    SIGNAL_SESSION_FORKED,
    SIGNAL_MATRIX_VERIFICATION,
    SIGNAL_MATRIX_VERIFY_RESULT,
    SIGNAL_MATRIX_TOOL_RESULT,
    SIGNAL_CALL,
    SIGNAL_TURN_SESSION,
    SIGNAL_CLOSED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

struct _ClawtLink {
    GObject parent_instance;

    GSocketConnection *connection;
    GInputStream      *input;
    GOutputStream     *output;
    ClawtLineReader   *reader;
    guint8            *chunk;
    GCancellable      *cancellable;

    gchar    *agent_id;
    gchar    *agent_name;

    /* The `failure` of the chat.message_out being emitted, if it failed. */
    gchar    *reply_failure;

    /* The `ended` of the chat.typing being emitted, if it has one. */
    gchar    *turn_ended;

    gboolean  open;
    gboolean  reading;
    gint64    last_seen;
    gboolean  can_steer;   /* the hello listed "steer" in features */
    gboolean  can_inject;  /* ... and "inject": another channel's session */
    gboolean  can_session_key;  /* "session_key": an explicit libreclaw key */
    gboolean  can_session_drop; /* "session_drop": chat.session_drop */
    gboolean  can_session_fork; /* "session_fork": chat.session_fork */
    gboolean  can_reactions;    /* "reactions": chat.reaction, `reactions` */
    gboolean  can_task_scope;
    gboolean  can_deltas;       /* "reply_deltas": chat.delta (0.107.0) */
    gboolean  can_cancel_turn;  /* "turn_cancel": chat.cancel (0.107.0) */
    gboolean  can_matrix_verify; /* "matrix_verify": matrix.verify (#476) */
    gboolean  can_matrix_tools;  /* "matrix_tools": matrix.tool (#735) */
    JsonArray *hello_turns;      /* the hello's `turns`, until told */
    gboolean  can_calls;         /* "calls": the call.* frames (#1050) */
    gboolean  reactions_on;     /* the daemon's orchestration.reactions */

    ClawtLinkMcpHandler mcp_handler;
    gpointer            mcp_data;
    GDestroyNotify      mcp_destroy;
    const gchar        *mcp_request_id; /* the frame being handled, or NULL */

    ClawtLinkMediaHandler media_handler;
    gpointer              media_data;

    /*
     * Output the socket had no room for, in order (OutFrame), written
     * as it drains by out_source on @context; never by blocking.
     */
    GMainContext *context;
    GQueue        out_queue;
    gsize         out_bytes;
    GSource      *out_source;
    GSource      *stall_source;
    gint64        out_progress;  /* monotonic: the last byte taken */
    gsize         out_max;       /* CLAWT_LINK_MAX_QUEUED_BYTES */
    guint         stall_ms;      /* CLAWT_LINK_WRITE_STALL_SECONDS */
};

/* One frame, or what is left of it, waiting for room in the socket. */
typedef struct {
    gchar    *data;
    gsize     length;
    gsize     offset;
    gboolean  wipe;    /* holds a secret: zeroed before it is freed */
} OutFrame;

G_DEFINE_FINAL_TYPE(ClawtLink, clawt_link, G_TYPE_OBJECT)

static void start_read(ClawtLink *self);

/* ── Writing ─────────────────────────────────────────────────────── */

/*
 * Every frame used to be written with g_output_stream_write_all() on the
 * daemon's main context.  An agent that stopped reading let its socket
 * buffer fill, and the next frame to it blocked the whole daemon -- every
 * client, every other agent, every timer -- for as long as that agent
 * stayed wedged (VENTURE #607).  Now a frame is written without blocking
 * while the socket has room, which is nearly always, and whatever does
 * not fit waits in a bounded queue that a pollable source drains, in
 * order, on the context the link was made on.  Past the bound, or with
 * nothing taken for CLAWT_LINK_WRITE_STALL_SECONDS, the link is dropped
 * with a warning: a dead agent costs its own connection, not the fleet.
 *
 * A frame is accepted when it is written or queued.  One lost with the
 * connection after that is the same as one lost with a connection that
 * died after the write returned, and it is recovered the same way: the
 * deliveries no turn took go back to the mailbox when the link drops.
 */

static void
out_frame_free(OutFrame *frame)
{
    if (frame == NULL)
        return;

    /* A frame carrying a secret leaves no copy of it behind (#476). */
    if (frame->wipe && frame->data != NULL)
        explicit_bzero(frame->data, frame->length);

    g_free(frame->data);
    g_free(frame);
}

/* Drops everything still held, wiping what must be wiped. */
static void
out_clear(ClawtLink *self)
{
    OutFrame *frame;

    while ((frame = g_queue_pop_head(&self->out_queue)) != NULL)
        out_frame_free(frame);

    self->out_bytes = 0;

    if (self->out_source != NULL) {
        g_source_destroy(self->out_source);
        g_clear_pointer(&self->out_source, g_source_unref);
    }

    if (self->stall_source != NULL) {
        g_source_destroy(self->stall_source);
        g_clear_pointer(&self->stall_source, g_source_unref);
    }
}

static const gchar *
link_name(ClawtLink *self)
{
    return self->agent_id != NULL ? self->agent_id : "(anonymous)";
}

/*
 * Drops the link from inside the write path.  A reference is held across
 * it: ::closed lets the server forget the link, which may be the last
 * reference anybody else had, and the caller is still in a method on it.
 */
static void
out_fail(ClawtLink *self, const gchar *why, gboolean wedged)
{
    g_autoptr(ClawtLink) hold = g_object_ref(self);

    /*
     * A wedged agent is news; one that went away is not -- its read side
     * reports the same end a moment later, as it always has.
     */
    if (wedged)
        g_warning("link %s: %s; dropping the link", link_name(self), why);
    else
        g_info("link %s: %s; dropping the link", link_name(self), why);

    out_clear(self);
    clawt_link_close(self, NULL);
}

/*
 * Writes as much of @frame as the socket takes now.  TRUE when nothing
 * went wrong -- all of it written, or the socket full -- with
 * @frame->offset advanced; FALSE with @error for a real failure.
 */
static gboolean
out_write_some(ClawtLink *self, OutFrame *frame, GError **error)
{
    GPollableOutputStream *pollable = G_POLLABLE_OUTPUT_STREAM(self->output);

    while (frame->offset < frame->length) {
        g_autoptr(GError) local = NULL;
        gssize wrote;

        wrote = g_pollable_output_stream_write_nonblocking(
            pollable, frame->data + frame->offset,
            frame->length - frame->offset, self->cancellable, &local);

        if (wrote < 0) {
            if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
                return TRUE;

            g_propagate_error(error, g_steal_pointer(&local));
            return FALSE;
        }

        frame->offset += (gsize)wrote;
        self->out_bytes -= (gsize)wrote;
        self->out_progress = g_get_monotonic_time();
    }

    return TRUE;
}

static gboolean on_out_writable(GObject *stream, gpointer user_data);
static gboolean on_out_stalled(gpointer user_data);

/* The stall timer, counted from the last byte the agent took. */
static void
out_arm_stall(ClawtLink *self, gint64 remaining_ms)
{
    if (self->stall_source != NULL) {
        g_source_destroy(self->stall_source);
        g_clear_pointer(&self->stall_source, g_source_unref);
    }

    self->stall_source = g_timeout_source_new((guint)MAX(remaining_ms, 1));
    g_source_set_callback(self->stall_source, on_out_stalled, self, NULL);
    g_source_attach(self->stall_source, self->context);
}

/*
 * Waits for room, on the link's own context: the thread-default when the
 * link was made, which for an embedded daemon is the host's loop.
 */
static void
out_arm(ClawtLink *self)
{
    if (self->out_source == NULL) {
        self->out_source = g_pollable_output_stream_create_source(
            G_POLLABLE_OUTPUT_STREAM(self->output), self->cancellable);
        g_source_set_callback(self->out_source,
                              (GSourceFunc)(void (*)(void))on_out_writable,
                              self, NULL);
        g_source_attach(self->out_source, self->context);
    }

    if (self->stall_source == NULL)
        out_arm_stall(self, (gint64)self->stall_ms);
}

/* Writes what the socket will take, in order; TRUE while the link lives. */
static gboolean
out_flush(ClawtLink *self)
{
    OutFrame *frame;

    while ((frame = g_queue_peek_head(&self->out_queue)) != NULL) {
        g_autoptr(GError) error = NULL;

        if (!out_write_some(self, frame, &error)) {
            g_autofree gchar *why = g_strdup_printf("writing to the agent "
                                                    "failed: %s",
                                                    error->message);

            out_fail(self, why, FALSE);
            return FALSE;
        }

        if (frame->offset < frame->length)
            return TRUE;

        out_frame_free(g_queue_pop_head(&self->out_queue));
    }

    return TRUE;
}

static gboolean
on_out_writable(GObject *stream, gpointer user_data)
{
    ClawtLink *self = user_data;

    (void)stream;

    if (!out_flush(self))
        return G_SOURCE_REMOVE;   /* out_fail() already destroyed it */

    if (!g_queue_is_empty(&self->out_queue))
        return G_SOURCE_CONTINUE;

    /* All of it taken: nothing to wait for, nothing to time. */
    g_clear_pointer(&self->out_source, g_source_unref);

    if (self->stall_source != NULL) {
        g_source_destroy(self->stall_source);
        g_clear_pointer(&self->stall_source, g_source_unref);
    }

    return G_SOURCE_REMOVE;
}

static gboolean
on_out_stalled(gpointer user_data)
{
    ClawtLink *self = user_data;
    gint64 idle_ms = (g_get_monotonic_time() - self->out_progress) / 1000;
    gint64 limit_ms = (gint64)self->stall_ms;
    g_autofree gchar *why = NULL;

    /* Something was taken since: count again from then. */
    if (idle_ms < limit_ms) {
        g_clear_pointer(&self->stall_source, g_source_unref);
        out_arm_stall(self, limit_ms - idle_ms);
        return G_SOURCE_REMOVE;
    }

    why = g_strdup_printf("the agent has taken nothing for %u ms with "
                          "%" G_GSIZE_FORMAT " bytes waiting for it",
                          self->stall_ms, self->out_bytes);
    g_clear_pointer(&self->stall_source, g_source_unref);
    out_fail(self, why, TRUE);

    return G_SOURCE_REMOVE;
}

/*
 * Sends one serialised line (its newline included), taking @line.
 * Written now as far as the socket allows; the rest is held, unless that
 * would pass CLAWT_LINK_MAX_QUEUED_BYTES, which drops the link.
 */
static gboolean
out_send(ClawtLink *self, gchar *line, gsize length, gboolean wipe,
         GError **error)
{
    OutFrame *frame = g_new0(OutFrame, 1);

    frame->data = line;
    frame->length = length;
    frame->wipe = wipe;

    if (!self->open || self->output == NULL) {
        out_frame_free(frame);
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                            "the link is closed");
        return FALSE;
    }

    /*
     * Not a socket: nothing to poll, so the old blocking write.  Every
     * link the daemon makes is a GSocketConnection, whose stream is
     * pollable; this is for a stream somebody else built.
     */
    if (!G_IS_POLLABLE_OUTPUT_STREAM(self->output) ||
        !g_pollable_output_stream_can_poll(
            G_POLLABLE_OUTPUT_STREAM(self->output))) {
        gboolean ok = g_output_stream_write_all(self->output, frame->data,
                                                frame->length, NULL,
                                                self->cancellable, error);

        out_frame_free(frame);
        return ok;
    }

    if (self->out_bytes + length > self->out_max) {
        g_autofree gchar *why = g_strdup_printf(
            "the agent is not reading: %" G_GSIZE_FORMAT " bytes are "
            "waiting for it, past the %" G_GSIZE_FORMAT " it may have held",
            self->out_bytes + length, self->out_max);

        out_frame_free(frame);
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                    "%s", why);
        out_fail(self, why, TRUE);
        return FALSE;
    }

    self->out_bytes += length;

    if (g_queue_is_empty(&self->out_queue))
        self->out_progress = g_get_monotonic_time();

    g_queue_push_tail(&self->out_queue, frame);

    /* In order: only the head is ever written, so a new frame waits. */
    if (g_queue_get_length(&self->out_queue) == 1) {
        if (!out_flush(self)) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                                "the link failed while writing");
            return FALSE;
        }
    }

    if (!g_queue_is_empty(&self->out_queue))
        out_arm(self);

    return TRUE;
}

/* The node as one line with its newline, or NULL. */
static gchar *
serialise_line(JsonNode *node, gsize *out_length)
{
    g_autoptr(JsonGenerator) generator = json_generator_new();
    gchar *line;
    gsize length = 0;

    json_generator_set_root(generator, node);
    line = json_generator_to_data(generator, &length);

    if (line == NULL)
        return NULL;

    line = g_realloc(line, length + 2);
    line[length] = '\n';
    line[length + 1] = '\0';
    *out_length = length + 1;

    return line;
}

/*
 * Serialises and sends one frame.  With @wipe the serialised line is
 * overwritten before it is freed, whenever that is: a frame carrying a
 * secret (the cross-signing password of a matrix.verify bootstrap,
 * VENTURE #476) leaves no copy of it in memory the link owned.
 */
static gboolean
send_frame_wiping(ClawtLink         *self,
                  LcBridgeFrameKind  kind,
                  const gchar       *id,
                  JsonObject        *payload,
                  gboolean           wipe,
                  GError           **error)
{
    g_autoptr(JsonNode) envelope = NULL;
    gchar *line;
    gsize length = 0;

    if (!self->open || self->output == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                            "the link is closed");
        return FALSE;
    }

    envelope = lc_bridge_proto_encode(kind, id, payload);
    line = serialise_line(envelope, &length);

    if (line == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "could not serialise a frame");
        return FALSE;
    }

    return out_send(self, line, length, wipe, error);
}

static gboolean
send_frame(ClawtLink         *self,
           LcBridgeFrameKind  kind,
           const gchar       *id,
           JsonObject        *payload,
           GError           **error)
{
    return send_frame_wiping(self, kind, id, payload, FALSE, error);
}

static gboolean
send_raw_node(ClawtLink *self, JsonNode *node, GError **error)
{
    gchar *line;
    gsize length = 0;

    if (!self->open || self->output == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                            "the link is closed");
        return FALSE;
    }

    line = serialise_line(node, &length);

    if (line == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "could not serialise a frame");
        return FALSE;
    }

    return out_send(self, line, length, FALSE, error);
}

/* ── Reading ─────────────────────────────────────────────────────── */

static void
handle_hello(ClawtLink *self, JsonObject *payload)
{
    const gchar *agent_id = NULL;
    const gchar *agent_name = NULL;
    const gchar *token = NULL;

    if (payload == NULL) {
        clawt_link_send_error(self, 400, "hello carried no payload");
        return;
    }

    if (json_object_has_member(payload, "agent_id"))
        agent_id = json_object_get_string_member(payload, "agent_id");
    if (json_object_has_member(payload, "agent_name"))
        agent_name = json_object_get_string_member(payload, "agent_name");
    if (json_object_has_member(payload, "token"))
        token = json_object_get_string_member(payload, "token");

    if (agent_id == NULL) {
        clawt_link_send_error(self, 400, "hello named no agent");
        return;
    }

    /*
     * A second hello on an established link is refused rather than
     * honoured.  Letting a connection change identity mid-stream would mean
     * messages already queued for one agent being delivered to another.
     */
    if (self->agent_id != NULL) {
        clawt_link_send_error(self, 409,
                              "this link has already identified itself");
        return;
    }

    g_free(self->agent_name);
    self->agent_name = g_strdup(agent_name);

    /*
     * What the agent can do beyond the protocol version.  Only "steer"
     * is read: an agent that lists it answers every steer request with
     * one chat.steered, and one that does not must never be asked.
     */
    self->can_steer = FALSE;
    self->can_inject = FALSE;
    self->can_session_key = FALSE;
    self->can_session_drop = FALSE;
    self->can_session_fork = FALSE;
    self->can_reactions = FALSE;
    self->can_task_scope = FALSE;
    self->can_deltas = FALSE;
    self->can_cancel_turn = FALSE;
    self->can_matrix_verify = FALSE;
    self->can_matrix_tools = FALSE;
    self->can_calls = FALSE;
    if (json_object_has_member(payload, "features")) {
        JsonNode *node = json_object_get_member(payload, "features");

        if (JSON_NODE_HOLDS_ARRAY(node)) {
            JsonArray *features = json_node_get_array(node);
            guint i;

            for (i = 0; i < json_array_get_length(features); i++) {
                JsonNode *element = json_array_get_element(features, i);

                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element), "steer") == 0)
                    self->can_steer = TRUE;

                /* "inject": a message may name another channel (0.34.2). */
                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element), "inject") == 0)
                    self->can_inject = TRUE;

                /*
                 * "session_key" and "session_drop" (libreclaw 0.30.18).
                 * An agent that did not list them must never be sent
                 * either: an unknown member is not a session, and a drop
                 * it cannot answer would clear nothing and report nothing.
                 */
                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element),
                              "session_key") == 0)
                    self->can_session_key = TRUE;

                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element),
                              "session_drop") == 0)
                    self->can_session_drop = TRUE;

                /*
                 * "session_fork" (libreclaw 0.31.0).  Without it a fork
                 * is always a replay: an older agent ignores the frame
                 * and never answers, so asking would only wait.
                 */
                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element),
                              "session_fork") == 0)
                    self->can_session_fork = TRUE;

                /*
                 * "reactions" (libreclaw 0.32.0): it reads `reactions` on
                 * chat.message_in and sends and takes chat.reaction.  An
                 * older agent is never told a reply may be a reaction --
                 * the daemon's emoji-only rule still applies to what it
                 * says, since that is decided here.
                 */
                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element),
                              "reactions") == 0)
                    self->can_reactions = TRUE;

                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element),
                              "task_scope") == 0)
                    self->can_task_scope = TRUE;

                /* "reply_deltas" and "turn_cancel" (libreclaw 0.49.0). */
                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING) {
                    const gchar *name = json_node_get_string(element);

                    if (g_strcmp0(name, "reply_deltas") == 0)
                        self->can_deltas = TRUE;
                    else if (g_strcmp0(name, "turn_cancel") == 0)
                        self->can_cancel_turn = TRUE;
                    /*
                     * "calls" (libreclaw 0.50.0): listed only by an agent
                     * whose Matrix channel can carry a call.
                     */
                    else if (g_strcmp0(name, "calls") == 0)
                        self->can_calls = TRUE;
                }

                /*
                 * "matrix_verify" (libreclaw 0.42.0, VENTURE #476): it
                 * reports Matrix device verifications and answers every
                 * matrix.verify.  Listed only by an agent with an
                 * encrypted Matrix channel; anything else is never asked,
                 * since an older agent would never answer.
                 */
                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element),
                              "matrix_verify") == 0)
                    self->can_matrix_verify = TRUE;

                /*
                 * "matrix_tools" (libreclaw 0.44.0, VENTURE #735): it
                 * answers every matrix.tool with one matrix.tool_result.
                 * Listed only by an agent whose Matrix channel is
                 * matrix-glib; any other is never asked.
                 */
                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element),
                              "matrix_tools") == 0)
                    self->can_matrix_tools = TRUE;
            }
        }
    }

    /* Kept as they came: clawt_link_tell_hello_turns() reads them. */
    g_clear_pointer(&self->hello_turns, json_array_unref);
    if (json_object_has_member(payload, "turns") &&
        JSON_NODE_HOLDS_ARRAY(json_object_get_member(payload, "turns")))
        self->hello_turns = json_array_ref(
            json_object_get_array_member(payload, "turns"));

    /*
     * The server decides whether to accept, because only it knows the
     * fleet.  It sets agent_id via the hello signal handler calling
     * clawt_link_send_welcome(), or closes the link.
     */
    g_signal_emit(self, signals[SIGNAL_HELLO], 0, agent_id, token);
}

static void
handle_chat_out(ClawtLink *self, JsonObject *payload)
{
    const gchar *room_id = NULL;
    const gchar *body = NULL;
    const gchar *thread_id = NULL;

    if (payload == NULL)
        return;

    /*
     * Anything before the handshake is dropped.  Without the agent id there
     * is nowhere to route it and no way to say who it came from, and
     * guessing from the connection would defeat the point of authenticating.
     */
    if (self->agent_id == NULL) {
        clawt_link_send_error(self, 401, "send a hello first");
        return;
    }

    if (json_object_has_member(payload, "room_id"))
        room_id = json_object_get_string_member(payload, "room_id");
    if (json_object_has_member(payload, "body"))
        body = json_object_get_string_member(payload, "body");
    if (json_object_has_member(payload, "thread_id"))
        thread_id = json_object_get_string_member(payload, "thread_id");

    if (body == NULL)
        return;

    /*
     * A failed turn's reply (libreclaw 0.32.1, VENTURE #229): readable
     * through clawt_link_get_reply_failure() while ::message is emitted,
     * and only then.  A `failed` with no reason still counts.
     */
    g_clear_pointer(&self->reply_failure, g_free);
    if (json_object_has_member(payload, "failed") &&
        JSON_NODE_HOLDS_VALUE(json_object_get_member(payload, "failed")) &&
        json_object_get_boolean_member(payload, "failed")) {
        const gchar *failure = NULL;

        if (json_object_has_member(payload, "failure") &&
            JSON_NODE_HOLDS_VALUE(json_object_get_member(payload, "failure")))
            failure = json_object_get_string_member(payload, "failure");
        self->reply_failure = g_strdup(failure != NULL && *failure != '\0'
                                       ? failure
                                       : "the turn ended in an error");
    }

    g_signal_emit(self, signals[SIGNAL_MESSAGE], 0, room_id, body, thread_id);
    g_clear_pointer(&self->reply_failure, g_free);
}

/*
 * An id a CLI gives a session: printable, no spaces, and not an option.
 * It is written on that CLI's command line again when the turn is
 * resumed, and the agent is who says what it is.
 */
static gboolean
is_cli_session(const gchar *id)
{
    gsize i;

    if (id == NULL || *id == '\0' || *id == '-' ||
        strlen(id) > CLAWT_LINK_CLI_SESSION_MAX)
        return FALSE;

    for (i = 0; id[i] != '\0'; i++)
        if (!g_ascii_isgraph(id[i]))
            return FALSE;

    return TRUE;
}

static void
handle_typing(ClawtLink *self, JsonObject *payload)
{
    const gchar *room_id = NULL;
    gboolean typing = FALSE;

    if (payload == NULL || self->agent_id == NULL)
        return;

    if (json_object_has_member(payload, "room_id"))
        room_id = json_object_get_string_member(payload, "room_id");
    if (json_object_has_member(payload, "typing"))
        typing = json_object_get_boolean_member(payload, "typing");

    /*
     * Why the turn ended with nothing to send (VENTURE #975): readable
     * through clawt_link_get_turn_ended() while ::typing is emitted, and
     * only then.  On the frame that ends the turn, so it cannot be taken
     * for another room's turn or arrive after the next one began.  Never
     * from a rising frame, and never from anything but a string.
     */
    g_clear_pointer(&self->turn_ended, g_free);
    if (!typing && json_object_has_member(payload, "ended")) {
        JsonNode *node = json_object_get_member(payload, "ended");

        if (JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING)
            self->turn_ended = g_strdup(json_node_get_string(node));
    }

    g_signal_emit(self, signals[SIGNAL_TYPING], 0, room_id, typing);
    g_clear_pointer(&self->turn_ended, g_free);

    /*
     * The CLI session the turn runs in, when the agent says (VENTURE
     * #230).  On the typing frame because that is sent as a turn starts
     * and refreshed while it runs, so it is there for every turn without
     * a frame kind an older daemon would have to be taught; an agent
     * that does not send it costs a restart a resume, nothing more.
     * Only while typing: a falling edge names a turn that is over.
     */
    if (typing && room_id != NULL &&
        json_object_has_member(payload, "cli_session")) {
        JsonNode *node = json_object_get_member(payload, "cli_session");

        if (JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING) {
            const gchar *cli_session = json_node_get_string(node);

            if (is_cli_session(cli_session))
                g_signal_emit(self, signals[SIGNAL_TURN_SESSION], 0,
                              room_id, cli_session);
        }
    }
}

/*
 * One step of the turn the agent is running.
 *
 * Read as a step and never as a message, which is why this is a
 * separate handler rather than a flag on handle_chat_out(): there is no
 * path from here into the router, so no later edit can turn a tool call
 * into a delivery that starts a turn in somebody else.
 *
 * A step with no room is dropped.  An agent runs a turn per room and
 * can be mid-turn in three at once, so a roomless step has no
 * transcript it demonstrably belongs to -- and putting one
 * conversation's tool calls in another's reads as the agent having done
 * something nobody asked for.  Silently, because a peer that predates
 * the room round-trip would otherwise warn on every step it sends.
 */
static void
handle_step(ClawtLink *self, JsonObject *payload)
{
    g_autoptr(ClawtTurnStep) step = NULL;
    const gchar *room_id = NULL;
    const gchar *kind_nick = NULL;
    const gchar *text = NULL;
    const gchar *tool = NULL;
    const gchar *detail = NULL;
    gboolean failed = FALSE;
    gint kind = CLAWT_STEP_STATUS;

    if (payload == NULL || self->agent_id == NULL)
        return;

    if (json_object_has_member(payload, "room_id"))
        room_id = json_object_get_string_member(payload, "room_id");

    if (room_id == NULL || room_id[0] == '\0')
        return;

    if (json_object_has_member(payload, "kind"))
        kind_nick = json_object_get_string_member(payload, "kind");
    if (json_object_has_member(payload, "text"))
        text = json_object_get_string_member(payload, "text");
    if (json_object_has_member(payload, "tool"))
        tool = json_object_get_string_member(payload, "tool");
    if (json_object_has_member(payload, "detail"))
        detail = json_object_get_string_member(payload, "detail");

    /*
     * Read with the boolean reader, because `failed` is a JSON boolean.
     * Reading it with the string reader is the same class of bug as a
     * misspelled member with nothing misspelled in it: json-glib returns
     * the fallback and every failing tool would draw as a successful one.
     */
    if (json_object_has_member(payload, "failed"))
        failed = json_object_get_boolean_member(payload, "failed");

    if (!clawt_enum_from_nick(CLAWT_TYPE_STEP_KIND, kind_nick, &kind))
        kind = CLAWT_STEP_STATUS;

    step = clawt_turn_step_new((ClawtStepKind)kind, self->agent_id, room_id,
                               text, tool, detail, failed);

    g_signal_emit(self, signals[SIGNAL_STEP], 0, step);
}

/*
 * The agent moved to a fallback backend, or came back to its own.
 *
 * Telemetry like a step -- there is no path from here to the router --
 * and passed on whole: the payload is libreclaw's to define
 * (lc_failover_to_json()), and a member this build has never heard of
 * is still worth keeping for a client that has.
 */
static void
handle_failover(ClawtLink *self, JsonObject *payload)
{
    if (payload == NULL || self->agent_id == NULL)
        return;

    g_signal_emit(self, signals[SIGNAL_FAILOVER], 0, payload);
}

/*
 * A turn somebody started on a channel of libreclaw's own, Matrix say,
 * began or ended, or a message there waits for one.
 *
 * The daemon sees none of that conversation, so this is the only word it
 * has that a call from the room is a person's and not the tail of a chain
 * (VENTURE #1017), and that a session it would drop is in use (VENTURE
 * #1125).  A frame that names no turn is dropped, and so is one that
 * begins a turn nowhere or on the link itself: those have typing.
 *
 * `waiting` comes with `running` false (libreclaw 0.51.8).  Without it
 * that is the end, which is all an older libreclaw means by it.
 */
static void
handle_channel_turn(ClawtLink *self, JsonObject *payload)
{
    const gchar *turn_id;
    const gchar *room_id;
    const gchar *channel;
    const gchar *sender;
    gboolean running;
    gboolean waiting;

    if (payload == NULL || self->agent_id == NULL)
        return;

    turn_id = json_object_get_string_member_with_default(payload, "turn",
                                                         NULL);
    room_id = json_object_get_string_member_with_default(payload, "room_id",
                                                         NULL);
    channel = json_object_get_string_member_with_default(payload, "channel",
                                                         NULL);
    sender = json_object_get_string_member_with_default(payload, "sender",
                                                        NULL);
    if (turn_id == NULL)
        return;

    running = json_object_get_boolean_member_with_default(payload, "running",
                                                          FALSE);
    if (running && (room_id == NULL || channel == NULL ||
                    g_strcmp0(channel, "clawtilla") == 0))
        return;

    waiting = !running &&
        json_object_get_boolean_member_with_default(payload, "waiting",
                                                    FALSE);
    if (waiting) {
        if (channel != NULL && g_strcmp0(channel, "clawtilla") != 0)
            g_signal_emit(self, signals[SIGNAL_CHANNEL_WAITING], 0, turn_id);
        return;
    }

    g_signal_emit(self, signals[SIGNAL_CHANNEL_TURN], 0, turn_id,
                  running ? room_id : NULL, sender);
}

/*
 * What became of a message the daemon asked the agent to steer.
 *
 * Read as telemetry about a message already delivered, like a step: no
 * path from here reaches the router.  A frame without a message id or
 * an outcome names nothing and is dropped, and so is one from an agent
 * that never said it steers -- it cannot be answering a question it was
 * never asked.
 */
static void
handle_steered(ClawtLink *self, JsonObject *payload)
{
    const gchar *room_id;
    const gchar *message_id;
    const gchar *outcome;
    const gchar *reason;
    gboolean asked;

    if (payload == NULL || self->agent_id == NULL || !self->can_steer)
        return;

    room_id = json_object_get_string_member_with_default(payload, "room_id",
                                                         NULL);
    message_id = json_object_get_string_member_with_default(payload,
                                                            "message_id",
                                                            NULL);
    outcome = json_object_get_string_member_with_default(payload, "outcome",
                                                         NULL);
    reason = json_object_get_string_member_with_default(payload, "reason",
                                                        NULL);

    /*
     * Whether the engine was asked.  Absent reads as asked, which only
     * moves a refused delivery to the back of the agent's queue -- the
     * conservative place for a message whose position is not known.
     */
    asked = json_object_get_boolean_member_with_default(payload, "asked",
                                                        TRUE);

    if (message_id == NULL || outcome == NULL)
        return;

    g_signal_emit(self, signals[SIGNAL_STEERED], 0, room_id, message_id,
                  outcome, reason, asked);
}

/* A piece of a reply that is still being written (chat.delta). */
static void
handle_delta(ClawtLink *self, JsonObject *payload)
{
    const gchar *room_id;
    const gchar *message_id;
    const gchar *kind;

    if (payload == NULL || self->agent_id == NULL || !self->can_deltas)
        return;

    room_id = json_object_get_string_member_with_default(payload, "room_id",
                                                         NULL);
    message_id = json_object_get_string_member_with_default(payload,
                                                            "message_id",
                                                            NULL);
    kind = json_object_get_string_member_with_default(payload, "kind", NULL);
    if (room_id == NULL || message_id == NULL || kind == NULL)
        return;

    g_signal_emit(self, signals[SIGNAL_DELTA], 0, room_id, message_id, kind,
                  (gint)json_object_get_int_member_with_default(payload,
                                                                "block", 0),
                  json_object_get_string_member_with_default(payload, "text",
                                                             NULL));
}

/* What became of a turn the daemon asked to end (chat.cancelled). */
static void
handle_cancelled(ClawtLink *self, const gchar *id, JsonObject *payload)
{
    const gchar *room_id;
    const gchar *outcome;

    if (payload == NULL || self->agent_id == NULL || !self->can_cancel_turn)
        return;

    room_id = json_object_get_string_member_with_default(payload, "room_id",
                                                         NULL);
    outcome = json_object_get_string_member_with_default(payload, "outcome",
                                                         NULL);
    if (room_id == NULL || outcome == NULL)
        return;

    g_signal_emit(self, signals[SIGNAL_CANCELLED], 0, id, room_id,
                  json_object_get_string_member_with_default(payload,
                                                             "message_id",
                                                             NULL),
                  outcome);
}

/*
 * An agent reacted (Since 0.83.0): one chat.reaction, from an agent that
 * listed the feature.  Its own reaction, whatever `sender` says -- the
 * link is the agent's identity, not the frame.
 */
static void
handle_reaction(ClawtLink *self, JsonObject *payload)
{
    const gchar *room_id;
    const gchar *message_id;
    const gchar *key;

    if (payload == NULL || self->agent_id == NULL || !self->can_reactions)
        return;

    room_id = json_object_get_string_member_with_default(payload, "room_id",
                                                         NULL);
    message_id = json_object_get_string_member_with_default(payload,
                                                            "message_id",
                                                            NULL);
    key = json_object_get_string_member_with_default(payload, "key", NULL);
    if (room_id == NULL || message_id == NULL || key == NULL)
        return;

    g_signal_emit(self, signals[SIGNAL_REACTION], 0, room_id, message_id,
                  key, json_object_get_boolean_member_with_default(payload,
                                                                   "added",
                                                                   TRUE));
}

/*
 * The answer to one chat.session_drop.  Telemetry about a session the
 * daemon asked to forget, not a message: nothing here reaches the router.
 */
static void
handle_session_dropped(ClawtLink *self, const LcBridgeFrame *frame)
{
    const gchar *session_key;
    const gchar *reason;
    const gchar *error_text;
    gboolean dropped;

    if (frame->payload == NULL || self->agent_id == NULL ||
        !self->can_session_drop)
        return;

    session_key = json_object_get_string_member_with_default(
        frame->payload, "session_key", NULL);
    reason = json_object_get_string_member_with_default(frame->payload,
                                                        "reason", NULL);
    error_text = json_object_get_string_member_with_default(frame->payload,
                                                            "error", NULL);
    dropped = json_object_get_boolean_member_with_default(frame->payload,
                                                          "dropped", FALSE);

    if (session_key == NULL || frame->id == NULL)
        return;

    g_signal_emit(self, signals[SIGNAL_SESSION_DROPPED], 0, frame->id,
                  session_key, dropped, reason, error_text);
}

/*
 * The answer to one chat.session_fork.  Like a drop's answer it is
 * telemetry about a request the daemon made, never a message.  Members
 * that are not strings read as absent: the daemon decides on mode, and
 * anything but "native" is a replay.
 */
static void
handle_session_forked(ClawtLink *self, const LcBridgeFrame *frame)
{
    const gchar *from_key;
    const gchar *at_message;
    const gchar *new_key;
    const gchar *mode;
    const gchar *reason;
    const gchar *error_text;

    if (frame->payload == NULL || self->agent_id == NULL ||
        !self->can_session_fork || frame->id == NULL)
        return;

    from_key = json_object_get_string_member_with_default(
        frame->payload, "from_key", NULL);
    at_message = json_object_get_string_member_with_default(
        frame->payload, "at_message", NULL);
    new_key = json_object_get_string_member_with_default(
        frame->payload, "new_key", NULL);
    mode = json_object_get_string_member_with_default(frame->payload,
                                                      "mode", NULL);
    reason = json_object_get_string_member_with_default(frame->payload,
                                                        "reason", NULL);
    error_text = json_object_get_string_member_with_default(frame->payload,
                                                            "error", NULL);

    g_signal_emit(self, signals[SIGNAL_SESSION_FORKED], 0, frame->id,
                  from_key, at_message, new_key, mode, reason, error_text);
}

/*
 * One matrix.verification: a Matrix device verification opened, moved
 * on or ended (libreclaw 0.42.0, VENTURE #476).  Only from an agent that
 * said it reports them; what the payload means is the daemon's to judge.
 */
static void
handle_matrix_verification(ClawtLink *self, const LcBridgeFrame *frame)
{
    if (frame->payload == NULL || self->agent_id == NULL ||
        !self->can_matrix_verify)
        return;

    g_signal_emit(self, signals[SIGNAL_MATRIX_VERIFICATION], 0,
                  frame->payload);
}

/*
 * Overwrites, in place, a string member of a parsed frame.  The parser's
 * node owns the bytes; this is the copy a recovery key arrived in, and
 * it is gone before the parser frees it.
 */
static void
scrub_string_member(JsonObject *object, const gchar *member)
{
    JsonNode *node;
    const gchar *text;

    if (object == NULL || !json_object_has_member(object, member))
        return;

    node = json_object_get_member(object, member);

    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return;

    text = json_node_get_string(node);
    if (text != NULL)
        explicit_bzero((gchar *)text, strlen(text));
}

/*
 * The answer to one matrix.verify, echoing its envelope id.  The one
 * answer that may carry a secret -- a bootstrap's recovery key -- has it
 * scrubbed from the parsed frame once the daemon has taken its copy.
 */
static void
handle_matrix_verify_result(ClawtLink *self, const LcBridgeFrame *frame)
{
    if (frame->payload == NULL || self->agent_id == NULL ||
        !self->can_matrix_verify || frame->id == NULL)
        return;

    g_signal_emit(self, signals[SIGNAL_MATRIX_VERIFY_RESULT], 0, frame->id,
                  frame->payload);
    scrub_string_member(frame->payload, "recovery_key");
}

/*
 * The answer to one matrix.tool, echoing its envelope id (libreclaw
 * 0.44.0, VENTURE #735).  Only from an agent that said it answers them.
 */
static void
handle_matrix_tool_result(ClawtLink *self, const LcBridgeFrame *frame)
{
    if (frame->payload == NULL || self->agent_id == NULL ||
        !self->can_matrix_tools || frame->id == NULL)
        return;

    g_signal_emit(self, signals[SIGNAL_MATRIX_TOOL_RESULT], 0, frame->id,
                  frame->payload);
}

/* call.ring and call.state: a call that is not on a client of ours. */
static void
handle_call(ClawtLink *self, const gchar *kind, JsonObject *payload)
{
    if (payload == NULL || self->agent_id == NULL || !self->can_calls)
        return;

    g_signal_emit(self, signals[SIGNAL_CALL], 0, kind, payload);
}

/*
 * `call.media`: this connection becomes a call's sound and pictures, as
 * the client port's does (clawt-ipc-server.c).  It has to be fresh, and
 * nothing may have been sent after the frame: those bytes would be media
 * the new owner never sees.
 */
static void
take_media(ClawtLink *self, JsonObject *payload)
{
    static const gchar answer[] =
        "{\"v\":1,\"kind\":\"call.media\",\"id\":\"media\","
        "\"payload\":{}}\n";
    g_autoptr(GError) error = NULL;

    if (self->agent_id != NULL || self->media_handler == NULL ||
        payload == NULL || clawt_line_reader_held(self->reader) > 0 ||
        !g_queue_is_empty(&self->out_queue))
        g_set_error_literal(&error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "call.media is the first and only frame of a "
                            "connection of its own");
    else if (self->media_handler(self, payload, self->connection, answer,
                                 self->media_data, &error)) {
        /*
         * Not clawt_link_close(): the connection lives on, in other
         * hands.  No read is out, since this one is being dispatched.
         */
        self->open = FALSE;
        self->output = NULL;
        g_clear_object(&self->connection);
        g_signal_emit(self, signals[SIGNAL_CLOSED], 0);
        return;
    }

    /* One guess to a connection. */
    clawt_link_send_error(self, 403, error->message);
    clawt_link_close(self, NULL);
}

static void
handle_mcp_request(ClawtLink *self, const LcBridgeFrame *frame)
{
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonNode) response = NULL;

    if (self->agent_id == NULL) {
        clawt_link_send_error(self, 401, "send a hello first");
        return;
    }

    if (self->mcp_handler == NULL || frame->payload == NULL)
        return;

    request = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(request, frame->payload);

    /*
     * The frame's id is readable for the length of the handler, so a
     * handler that answers later (clawt_link_answer_mcp()) can keep it.
     */
    self->mcp_request_id = frame->id;
    response = self->mcp_handler(self, request, self->mcp_data);
    self->mcp_request_id = NULL;

    if (response == NULL)
        return;

    clawt_link_answer_mcp(self, frame->id, response);
}

static void
handle_frame(ClawtLink *self, const LcBridgeFrame *frame)
{
    self->last_seen = g_get_monotonic_time();

    switch (frame->kind) {
    case LC_BRIDGE_FRAME_CONTROL_HELLO:
        handle_hello(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CONTROL_PONG:
        /* The timestamp above is the whole point of a pong. */
        break;

    case LC_BRIDGE_FRAME_CONTROL_PING: {
        g_autoptr(GError) error = NULL;

        send_frame(self, LC_BRIDGE_FRAME_CONTROL_PONG, frame->id, NULL,
                   &error);
        break;
    }

    case LC_BRIDGE_FRAME_CONTROL_BYE:
        clawt_link_close(self, NULL);
        break;

    case LC_BRIDGE_FRAME_CHAT_MESSAGE_OUT:
        handle_chat_out(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_TYPING:
        handle_typing(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_STEP:
        handle_step(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_AGENT_FAILOVER:
        handle_failover(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_TURN:
        handle_channel_turn(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_STEERED:
        handle_steered(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_DELTA:
        handle_delta(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_CANCELLED:
        handle_cancelled(self, frame->id, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_REACTION:
        handle_reaction(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_SESSION_DROPPED:
        handle_session_dropped(self, frame);
        break;

    case LC_BRIDGE_FRAME_CHAT_SESSION_FORKED:
        handle_session_forked(self, frame);
        break;

    case LC_BRIDGE_FRAME_MATRIX_VERIFICATION:
        handle_matrix_verification(self, frame);
        break;

    case LC_BRIDGE_FRAME_MATRIX_VERIFY_RESULT:
        handle_matrix_verify_result(self, frame);
        break;

    case LC_BRIDGE_FRAME_MATRIX_TOOL_RESULT:
        handle_matrix_tool_result(self, frame);
        break;

    case LC_BRIDGE_FRAME_CALL_RING:
        handle_call(self, "ring", frame->payload);
        break;

    case LC_BRIDGE_FRAME_CALL_STATE:
        handle_call(self, "state", frame->payload);
        break;

    case LC_BRIDGE_FRAME_MCP_REQUEST:
        handle_mcp_request(self, frame);
        break;

    case LC_BRIDGE_FRAME_UNKNOWN:
    default:
        /*
         * Ignored rather than refused.  An agent built against a newer
         * clawtilla will send kinds this build does not know, and
         * disconnecting over one would break every mixed-version fleet.
         */
        break;
    }
}

/*
 * Wipes a recovery key from a parsed frame the handler never saw: one
 * whose envelope did not decode (VENTURE #828).  The handler scrubs its
 * own copy; this is the copy that never reached it.
 */
static void
scrub_undecoded(JsonNode *root)
{
    JsonObject *object;

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
        return;

    object = json_node_get_object(root);

    if (object == NULL || !json_object_has_member(object, "payload") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "payload")))
        return;

    scrub_string_member(json_object_get_object_member(object, "payload"),
                        "recovery_key");
}

/* Whether a frame that decoded is `call.media`. */
static gboolean
is_media(JsonNode *root)
{
    return g_strcmp0(json_object_get_string_member_with_default(
                         json_node_get_object(root), "kind", ""),
                     "call.media") == 0;
}

/* One whole line from the agent. */
static void
handle_line(ClawtLink *self, gchar *line, gsize length)
{
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError) parse_error = NULL;

    if (length == 0)
        return;

    parser = json_parser_new();

    if (json_parser_load_from_data(parser, line, (gssize)length,
                                   &parse_error)) {
        LcBridgeFrame frame;

        if (lc_bridge_proto_decode(json_parser_get_root(parser), &frame,
                                   &parse_error)) {
            /* Not one of the protocol's kinds: it ends this as a link. */
            if (frame.kind == LC_BRIDGE_FRAME_UNKNOWN &&
                is_media(json_parser_get_root(parser)))
                take_media(self, frame.payload);
            else
                handle_frame(self, &frame);
        } else {
            scrub_undecoded(json_parser_get_root(parser));
            clawt_link_send_error(self, 400, parse_error->message);
        }
    } else {
        /*
         * One bad line does not end the connection.  The next is very
         * likely fine, and dropping an agent mid-conversation over a
         * truncated frame costs more than skipping it.
         */
        g_debug("link %s: unparseable frame ignored",
                self->agent_id != NULL ? self->agent_id : "(anonymous)");
        clawt_link_send_error(self, 400, "unparseable frame");
    }

    /*
     * The line a matrix.verify_result arrived in may hold a recovery key
     * (VENTURE #476).  Every line is wiped before it is freed, not only
     * one that decoded as that kind: one that did not decode still held
     * the key, and was freed with it (VENTURE #828).
     */
    explicit_bzero(line, length);
}

static void
on_bytes_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ClawtLink) self = user_data;   /* balances the ref in start_read */
    g_autoptr(GError) error = NULL;
    gssize got;

    self->reading = FALSE;

    got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);

    if (got < 0) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            g_debug("link %s: read failed: %s",
                    self->agent_id != NULL ? self->agent_id : "(anonymous)",
                    error->message);
            clawt_link_close(self, NULL);
        }
        return;
    }

    if (got == 0) {
        /* Clean end of stream: the agent went away. */
        clawt_link_close(self, NULL);
        return;
    }

    if (self->reader == NULL)
        return;

    clawt_line_reader_append(self->reader, self->chunk, (gsize)got);
    explicit_bzero(self->chunk, (gsize)got);

    for (;;) {
        g_autofree gchar *line = NULL;
        gsize length = 0;
        ClawtLineReaderResult found;

        /* A handler may have closed the link. */
        if (!self->open || self->reader == NULL)
            return;

        found = clawt_line_reader_next(self->reader, &line, &length);

        if (found == CLAWT_LINE_READER_MORE)
            break;

        if (found == CLAWT_LINE_READER_TOO_LONG) {
            g_warning("link %s: refusing a frame of more than %"
                      G_GSIZE_FORMAT " bytes",
                      self->agent_id != NULL ? self->agent_id
                                             : "(anonymous)",
                      length);
            clawt_link_send_error(self, 413, "frame too large");
            continue;
        }

        handle_line(self, line, length);
    }

    start_read(self);
}

static void
start_read(ClawtLink *self)
{
    if (!self->open || self->input == NULL || self->reading)
        return;

    self->reading = TRUE;

    /*
     * The read holds a reference.  Without it, a link dropped from the
     * server's table while a read is in flight is finalized under the
     * callback, and on_bytes_read touches freed memory.
     *
     * Started with the link's own context pushed: an async read attaches
     * to the thread-default, and a read re-armed from a handler reached
     * through another context would otherwise complete on a loop nobody
     * runs.
     */
    g_main_context_push_thread_default(self->context);
    g_input_stream_read_async(self->input, self->chunk, LINK_READ_CHUNK_BYTES,
                              G_PRIORITY_DEFAULT, self->cancellable,
                              on_bytes_read, g_object_ref(self));
    g_main_context_pop_thread_default(self->context);
}

/* ── Public API ──────────────────────────────────────────────────── */

void
clawt_link_tell_hello_turns(ClawtLink *self)
{
    g_autoptr(JsonArray) turns = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_LINK(self));

    turns = g_steal_pointer(&self->hello_turns);

    for (i = 0; turns != NULL && i < json_array_get_length(turns); i++) {
        JsonNode *turn = json_array_get_element(turns, i);

        if (JSON_NODE_HOLDS_OBJECT(turn))
            handle_channel_turn(self, json_node_get_object(turn));
    }
}

ClawtLink *
clawt_link_new(GSocketConnection *connection)
{
    ClawtLink *self;

    g_return_val_if_fail(G_IS_SOCKET_CONNECTION(connection), NULL);

    self = g_object_new(CLAWT_TYPE_LINK, NULL);
    self->connection = g_object_ref(connection);

    self->input = g_object_ref(
        g_io_stream_get_input_stream(G_IO_STREAM(connection)));
    self->reader = clawt_line_reader_new(MAX_FRAME_BYTES);
    self->chunk = g_malloc(LINK_READ_CHUNK_BYTES);

    self->output = g_io_stream_get_output_stream(G_IO_STREAM(connection));

    /*
     * Where held output is drained and timed: the context this link was
     * made on, captured here because a send can come from any stack.
     */
    self->context = g_main_context_ref_thread_default();
    self->open = TRUE;
    self->last_seen = g_get_monotonic_time();

    return self;
}

void
clawt_link_start(ClawtLink *self)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    start_read(self);
}

void
clawt_link_close(ClawtLink *self, const gchar *reason)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    if (!self->open)
        return;

    if (reason != NULL) {
        g_autoptr(JsonObject) payload = json_object_new();
        g_autoptr(GError) error = NULL;

        json_object_set_string_member(payload, "reason", reason);
        send_frame(self, LC_BRIDGE_FRAME_CONTROL_BYE, NULL, payload, &error);
    }

    self->open = FALSE;
    g_cancellable_cancel(self->cancellable);

    /* Whatever the agent never took goes with the connection. */
    out_clear(self);

    if (self->connection != NULL)
        g_io_stream_close(G_IO_STREAM(self->connection), NULL, NULL);

    g_signal_emit(self, signals[SIGNAL_CLOSED], 0);
}

const gchar *
clawt_link_get_agent_id(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), NULL);
    return self->agent_id;
}

const gchar *
clawt_link_get_reply_failure(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), NULL);
    return self->reply_failure;
}

const gchar *
clawt_link_get_turn_ended(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), NULL);
    return self->turn_ended;
}

const gchar *
clawt_link_get_agent_name(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), NULL);
    return self->agent_name;
}

gboolean
clawt_link_is_open(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    return self->open;
}

gboolean
clawt_link_deliver(ClawtLink    *self,
                   const gchar  *room_id,
                   const gchar  *sender_id,
                   const gchar  *sender_name,
                   const gchar  *body,
                   const gchar  *thread_id,
                   const gchar  *session_peer,
                   GError      **error)
{
    return clawt_link_deliver_full(self, room_id, sender_id, sender_name, body,
                                   thread_id, session_peer, NULL, TRUE, error);
}

gboolean
clawt_link_deliver_full(ClawtLink    *self,
                        const gchar  *room_id,
                        const gchar  *sender_id,
                        const gchar  *sender_name,
                        const gchar  *body,
                        const gchar  *thread_id,
                        const gchar  *session_peer,
                        const gchar  *model,
                        gboolean      overrides_allowed,
                        GError      **error)
{
    return clawt_link_deliver_steer(self, room_id, sender_id, sender_name,
                                    body, thread_id, session_peer, model,
                                    overrides_allowed, NULL, FALSE, error);
}

gboolean
clawt_link_get_can_steer(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_steer;
}

void
clawt_link_set_can_steer(ClawtLink *self, gboolean can_steer)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_steer = can_steer;
}

G_DEFINE_BOXED_TYPE(ClawtTurnShape, clawt_turn_shape, clawt_turn_shape_copy,
                    clawt_turn_shape_free)

ClawtTurnShape *
clawt_turn_shape_new(void)
{
    return g_new0(ClawtTurnShape, 1);
}

ClawtTurnShape *
clawt_turn_shape_copy(const ClawtTurnShape *self)
{
    ClawtTurnShape *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = g_memdup2(self, sizeof *self);
    copy->model = g_strdup(self->model);
    copy->effort = g_strdup(self->effort);
    copy->images = self->images != NULL ? json_array_ref(self->images) : NULL;
    return copy;
}

void
clawt_turn_shape_free(ClawtTurnShape *self)
{
    if (self == NULL)
        return;
    g_free(self->model);
    g_free(self->effort);
    g_clear_pointer(&self->images, json_array_unref);
    g_free(self);
}

gboolean
clawt_link_get_can_deltas(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_deltas;
}

gboolean
clawt_link_get_can_cancel_turn(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_cancel_turn;
}

gboolean
clawt_link_cancel_turn(ClawtLink    *self,
                       const gchar  *room_id,
                       const gchar  *message_id,
                       const gchar  *id,
                       GError      **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(room_id != NULL, FALSE);

    if (!self->can_cancel_turn) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "this agent's libreclaw needs 0.49.0 or later "
                            "to end one conversation's turn");
        return FALSE;
    }

    json_object_set_string_member(payload, "room_id", room_id);
    if (message_id != NULL)
        json_object_set_string_member(payload, "message_id", message_id);

    return send_frame(self, LC_BRIDGE_FRAME_CHAT_CANCEL, id, payload, error);
}

gboolean
clawt_link_get_can_inject(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_inject;
}

void
clawt_link_set_can_inject(ClawtLink *self, gboolean can_inject)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_inject = can_inject;
}

gboolean
clawt_link_get_can_session_key(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_session_key;
}

void
clawt_link_set_can_session_key(ClawtLink *self, gboolean can_session_key)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_session_key = can_session_key;
}

gboolean
clawt_link_get_can_session_drop(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_session_drop;
}

void
clawt_link_set_can_session_drop(ClawtLink *self, gboolean can_session_drop)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_session_drop = can_session_drop;
}

gboolean
clawt_link_session_drop(ClawtLink    *self,
                        const gchar  *session_key,
                        const gchar  *id,
                        GError      **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);

    if (!self->can_session_drop) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "the agent's libreclaw is too old");
        return FALSE;
    }

    json_object_set_string_member(payload, "session_key", session_key);

    return send_frame(self, LC_BRIDGE_FRAME_CHAT_SESSION_DROP, id, payload,
                      error);
}

gboolean
clawt_link_get_can_matrix_verify(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_matrix_verify;
}

void
clawt_link_set_can_matrix_verify(ClawtLink *self, gboolean can_matrix_verify)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_matrix_verify = can_matrix_verify;
}

gboolean
clawt_link_matrix_verify(ClawtLink    *self,
                         const gchar  *id,
                         JsonObject   *payload,
                         gboolean      secret,
                         GError      **error)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);
    g_return_val_if_fail(payload != NULL, FALSE);

    if (!self->can_matrix_verify) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "the agent has no encrypted Matrix channel to "
                            "verify (it needs libreclaw 0.42.0 built with "
                            "MATRIX_GLIB=1 and Matrix encryption on)");
        return FALSE;
    }

    return send_frame_wiping(self, LC_BRIDGE_FRAME_MATRIX_VERIFY, id, payload,
                             secret, error);
}

gboolean
clawt_link_get_can_calls(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_calls;
}

void
clawt_link_set_can_calls(ClawtLink *self, gboolean can_calls)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_calls = can_calls;
}

gboolean
clawt_link_call(ClawtLink    *self,
                const gchar  *verb,
                JsonObject   *payload,
                GError      **error)
{
    static const struct {
        const gchar       *verb;
        LcBridgeFrameKind  kind;
    } verbs[] = {
        { "join",   LC_BRIDGE_FRAME_CALL_JOIN },
        { "refuse", LC_BRIDGE_FRAME_CALL_REFUSE },
        { "place",  LC_BRIDGE_FRAME_CALL_PLACE },
        { "leave",  LC_BRIDGE_FRAME_CALL_LEAVE }
    };
    guint i;

    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(verb != NULL, FALSE);
    g_return_val_if_fail(payload != NULL, FALSE);

    if (!self->can_calls) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "the agent cannot carry a Matrix call (it needs "
                            "libreclaw 0.50.0 built with MATRIX_GLIB=1 and "
                            "the matrix-glib Matrix channel)");
        return FALSE;
    }

    /* A join carries the media token, so the line is wiped once written. */
    for (i = 0; i < G_N_ELEMENTS(verbs); i++)
        if (g_str_equal(verbs[i].verb, verb))
            return send_frame_wiping(self, verbs[i].kind, NULL, payload,
                                     TRUE, error);

    g_return_val_if_reached(FALSE);
}

void
clawt_link_set_media_handler(ClawtLink             *self,
                             ClawtLinkMediaHandler  handler,
                             gpointer               user_data)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->media_handler = handler;
    self->media_data = user_data;
}

gboolean
clawt_link_get_can_matrix_tools(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_matrix_tools;
}

void
clawt_link_set_can_matrix_tools(ClawtLink *self, gboolean can_matrix_tools)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_matrix_tools = can_matrix_tools;
}

gboolean
clawt_link_matrix_tool(ClawtLink    *self,
                       const gchar  *id,
                       JsonObject   *payload,
                       GError      **error)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);
    g_return_val_if_fail(payload != NULL, FALSE);

    if (!self->can_matrix_tools) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "the agent has no Matrix tools (they need "
                            "libreclaw 0.44.0 built with MATRIX_GLIB=1 and "
                            "the matrix-glib Matrix channel)");
        return FALSE;
    }

    return send_frame_wiping(self, LC_BRIDGE_FRAME_MATRIX_TOOL, id, payload,
                             FALSE, error);
}

gboolean
clawt_link_get_can_reactions(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_reactions;
}

void
clawt_link_set_can_reactions(ClawtLink *self, gboolean can_reactions)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_reactions = can_reactions;
}

void
clawt_link_set_reactions_enabled(ClawtLink *self, gboolean enabled)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->reactions_on = enabled;
}

gboolean
clawt_link_send_reaction(ClawtLink    *self,
                         const gchar  *room_id,
                         const gchar  *message_id,
                         const gchar  *key,
                         gboolean      added,
                         const gchar  *sender_id,
                         const gchar  *sender_name,
                         gboolean      own,
                         const gchar  *excerpt,
                         GError      **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(message_id != NULL && key != NULL, FALSE);

    /* An agent that never said it takes the frame is not sent one. */
    if (!self->can_reactions)
        return TRUE;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);
    json_object_set_string_member(payload, "message_id", message_id);
    json_object_set_string_member(payload, "key", key);
    json_object_set_boolean_member(payload, "added", added);
    if (sender_id != NULL)
        json_object_set_string_member(payload, "sender", sender_id);
    if (sender_name != NULL)
        json_object_set_string_member(payload, "sender_name", sender_name);
    if (own)
        json_object_set_boolean_member(payload, "own", TRUE);
    if (excerpt != NULL)
        json_object_set_string_member(payload, "excerpt", excerpt);

    return send_frame(self, LC_BRIDGE_FRAME_CHAT_REACTION, NULL, payload,
                      error);
}

gboolean
clawt_link_get_can_session_fork(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_session_fork;
}

void
clawt_link_set_can_session_fork(ClawtLink *self, gboolean can_session_fork)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->can_session_fork = can_session_fork;
}

gboolean
clawt_link_session_fork(ClawtLink    *self,
                        const gchar  *from_key,
                        const gchar  *at_message,
                        const gchar  *new_key,
                        const gchar  *id,
                        GError      **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(from_key != NULL, FALSE);
    g_return_val_if_fail(at_message != NULL, FALSE);
    g_return_val_if_fail(new_key != NULL, FALSE);

    if (!self->can_session_fork) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "the agent's libreclaw cannot fork a session");
        return FALSE;
    }

    json_object_set_string_member(payload, "from_key", from_key);
    json_object_set_string_member(payload, "at_message", at_message);
    json_object_set_string_member(payload, "new_key", new_key);

    return send_frame(self, LC_BRIDGE_FRAME_CHAT_SESSION_FORK, id, payload,
                      error);
}

gboolean
clawt_link_deliver_channel(ClawtLink    *self,
                           const gchar  *channel,
                           const gchar  *room_id,
                           const gchar  *session_peer,
                           const gchar  *body,
                           GError      **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(channel != NULL, FALSE);
    g_return_val_if_fail(room_id != NULL, FALSE);
    g_return_val_if_fail(body != NULL, FALSE);

    /*
     * Never to an agent that did not say it takes these: it would ignore
     * `channel` and run the message on this link, in a session holding
     * nothing of the conversation the message is for.
     */
    if (!self->can_inject) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "the agent's libreclaw cannot start a turn in "
                            "another channel's conversation (needs 0.30.4)");
        return FALSE;
    }

    json_object_set_string_member(payload, "channel", channel);
    json_object_set_string_member(payload, "room_id", room_id);
    json_object_set_string_member(payload, "sender", CLAWT_SYSTEM_SENDER);
    json_object_set_string_member(payload, "body", body);

    if (session_peer != NULL && *session_peer != '\0')
        json_object_set_string_member(payload, "session_peer", session_peer);

    /* What it quotes is a peer's text: no $OVERRIDE in it is ours. */
    json_object_set_boolean_member(payload, "overrides", FALSE);

    return send_frame(self, LC_BRIDGE_FRAME_CHAT_MESSAGE_IN, NULL, payload,
                      error);
}

gboolean
clawt_link_deliver_steer(ClawtLink    *self,
                         const gchar  *room_id,
                         const gchar  *sender_id,
                         const gchar  *sender_name,
                         const gchar  *body,
                         const gchar  *thread_id,
                         const gchar  *session_peer,
                         const gchar  *model,
                         gboolean      overrides_allowed,
                         const gchar  *message_id,
                         gboolean      steer,
                         GError      **error)
{
    return clawt_link_deliver_task(self, room_id, sender_id, sender_name,
                                   body, thread_id, session_peer, model,
                                   overrides_allowed, message_id, steer,
                                   NULL, NULL, error);
}

gboolean
clawt_link_get_can_task_scope(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    return self->can_task_scope;
}

gboolean
clawt_link_deliver_task(ClawtLink    *self,
                        const gchar  *room_id,
                        const gchar  *sender_id,
                        const gchar  *sender_name,
                        const gchar  *body,
                        const gchar  *thread_id,
                        const gchar  *session_peer,
                        const gchar  *model,
                        gboolean      overrides_allowed,
                        const gchar  *message_id,
                        gboolean      steer,
                        const gchar  *task_id,
                        const gchar  *task_cgroup,
                        GError      **error)
{
    return clawt_link_deliver_turn(self, room_id, sender_id, sender_name,
                                   body, thread_id, session_peer, model,
                                   overrides_allowed, message_id, steer,
                                   task_id, task_cgroup, NULL, NULL, error);
}

gboolean
clawt_link_deliver_turn(ClawtLink    *self,
                        const gchar  *room_id,
                        const gchar  *sender_id,
                        const gchar  *sender_name,
                        const gchar  *body,
                        const gchar  *thread_id,
                        const gchar  *session_peer,
                        const gchar  *model,
                        gboolean      overrides_allowed,
                        const gchar  *message_id,
                        gboolean      steer,
                        const gchar  *task_id,
                        const gchar  *task_cgroup,
                        const gchar  *session_dir,
                        const ClawtTurnShape *shape,
                        GError      **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);
    g_return_val_if_fail(body != NULL, FALSE);

    json_object_set_string_member(payload, "body", body);

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);
    if (sender_id != NULL)
        json_object_set_string_member(payload, "sender", sender_id);
    if (sender_name != NULL)
        json_object_set_string_member(payload, "sender_name", sender_name);
    if (thread_id != NULL)
        json_object_set_string_member(payload, "thread_id", thread_id);

    /*
     * Omitted when it matches the sender: the common case needs no
     * hint, and a frame member that is always present stops reading as
     * the exception it marks.
     */
    if (session_peer != NULL && g_strcmp0(session_peer, sender_id) != 0)
        json_object_set_string_member(payload, "session_peer", session_peer);

    /* both omitted in the ordinary case, for the same reason */
    if (model != NULL && *model != '\0')
        json_object_set_string_member(payload, "model", model);
    if (!overrides_allowed)
        json_object_set_boolean_member(payload, "overrides", FALSE);

    /*
     * The id rides every delivery that has one, so a later chat.steered
     * can name it.  The request itself only with an id and only to an
     * agent that answers it: anything else would leave the daemon
     * waiting for an answer that cannot come.
     */
    if (message_id != NULL)
        json_object_set_string_member(payload, "message_id", message_id);
    if (steer && message_id != NULL && self->can_steer)
        json_object_set_boolean_member(payload, "steer", TRUE);

    /*
     * Whether the reply may be a reaction (Since 0.83.0): a person's
     * message, no delegated task, reactions on for the agent, and an
     * agent that knows the member.  The agent then tells its model an
     * emoji-only answer becomes a reaction; the rule itself is the
     * daemon's (clawt_daemon_link_reply()).
     */
    if (self->can_reactions && self->reactions_on &&
        clawt_reaction_turn_is_human_facing(sender_id, thread_id))
        json_object_set_boolean_member(payload, "reactions", TRUE);

    /*
     * A session room is its own libreclaw conversation.  The key is the
     * same whoever sent the message, so a notice from the daemon does
     * not open a second session beside the operator's.  Omitted for
     * every other room, and omitted entirely when the agent did not
     * list the feature: a member it does not know is not a key.
     */
    if (self->can_session_key && clawt_session_room_is(room_id)) {
        g_autofree gchar *session_key = clawt_session_key_for_room(room_id);

        if (session_key != NULL)
            json_object_set_string_member(payload, "session_key",
                                          session_key);
    }

    if (task_id != NULL) {
        json_object_set_string_member(payload, "task_id", task_id);
        if (task_cgroup != NULL && self->can_task_scope)
            json_object_set_string_member(payload, "task_cgroup",
                                          task_cgroup);
    }

    /*
     * The room's own directory (VENTURE #213), which the agent exports to
     * the turn's CLI as CLAWT_SESSION_DIR.  Sent whatever the hello said:
     * libreclaw reads the members it knows and passes over the rest, so
     * an older agent takes the turn as before, without the variable.
     */
    if (session_dir != NULL && *session_dir != '\0')
        json_object_set_string_member(payload, "session_dir", session_dir);

    /*
     * Members an older libreclaw passes over.  It would answer whole and
     * from a file of its own choosing, which is what it did before.
     */
    if (shape != NULL) {
        if (shape->deltas && self->can_deltas && message_id != NULL)
            json_object_set_boolean_member(payload, "deltas", TRUE);
        if (shape->keep_process)
            json_object_set_boolean_member(payload, "keep_process", TRUE);
        if (shape->effort != NULL && *shape->effort != '\0')
            json_object_set_string_member(payload, "effort", shape->effort);
        if (shape->images != NULL &&
            json_array_get_length(shape->images) > 0)
            json_object_set_array_member(payload, "images",
                                         json_array_ref(shape->images));
    }

    return send_frame(self, LC_BRIDGE_FRAME_CHAT_MESSAGE_IN, NULL, payload,
                      error);
}

gboolean
clawt_link_send_welcome(ClawtLink *self, GError **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    g_return_val_if_fail(CLAWT_IS_LINK(self), FALSE);

    json_object_set_string_member(payload, "server", "clawtilla");
    json_object_set_int_member(payload, "protocol",
                               LC_BRIDGE_PROTOCOL_VERSION);

    if (self->agent_id != NULL)
        json_object_set_string_member(payload, "agent_id", self->agent_id);

    return send_frame(self, LC_BRIDGE_FRAME_CONTROL_WELCOME, NULL, payload,
                      error);
}

void
clawt_link_send_error(ClawtLink *self, gint code, const gchar *message)
{
    g_autoptr(JsonNode) envelope = NULL;
    g_autoptr(GError) error = NULL;

    g_return_if_fail(CLAWT_IS_LINK(self));

    if (!self->open)
        return;

    envelope = lc_bridge_proto_encode_error(NULL, code, message);
    send_raw_node(self, envelope, &error);
}

gsize
clawt_link_get_queued_bytes(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), 0);

    return self->out_bytes;
}

void
clawt_link_set_write_limits(ClawtLink *self,
                            gsize      max_queued_bytes,
                            guint      stall_ms)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    self->out_max = (max_queued_bytes > 0) ? max_queued_bytes
                                           : CLAWT_LINK_MAX_QUEUED_BYTES;
    self->stall_ms = (stall_ms > 0) ? stall_ms
                                    : CLAWT_LINK_WRITE_STALL_SECONDS * 1000;
}

void
clawt_link_ping(ClawtLink *self)
{
    g_autoptr(GError) error = NULL;

    g_return_if_fail(CLAWT_IS_LINK(self));

    send_frame(self, LC_BRIDGE_FRAME_CONTROL_PING, NULL, NULL, &error);
}

gint64
clawt_link_seconds_since_seen(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), 0);

    return (g_get_monotonic_time() - self->last_seen) / G_USEC_PER_SEC;
}

void
clawt_link_set_mcp_handler(ClawtLink           *self,
                           ClawtLinkMcpHandler  handler,
                           gpointer             user_data,
                           GDestroyNotify       destroy)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    if (self->mcp_destroy != NULL && self->mcp_data != NULL)
        self->mcp_destroy(self->mcp_data);

    self->mcp_handler = handler;
    self->mcp_data = user_data;
    self->mcp_destroy = destroy;
}

const gchar *
clawt_link_get_mcp_request_id(ClawtLink *self)
{
    g_return_val_if_fail(CLAWT_IS_LINK(self), NULL);

    return self->mcp_request_id;
}

void
clawt_link_answer_mcp(ClawtLink   *self,
                      const gchar *id,
                      JsonNode    *response)
{
    g_autoptr(JsonObject) payload = NULL;
    g_autoptr(GError) error = NULL;

    g_return_if_fail(CLAWT_IS_LINK(self));
    g_return_if_fail(response != NULL);

    if (!JSON_NODE_HOLDS_OBJECT(response))
        return;

    /*
     * A link that closed while the answer was being made has nobody to
     * hear it; send_frame() says so, and that is not worth a warning.
     */
    if (!self->open)
        return;

    payload = json_node_dup_object(response);

    if (!send_frame(self, LC_BRIDGE_FRAME_MCP_RESPONSE, id, payload, &error))
        g_warning("link %s: could not answer a tool call: %s",
                  self->agent_id != NULL ? self->agent_id : "(unnamed)",
                  error->message);
}

/*
 * Internal: the server calls this from its hello handler once it has
 * decided the connection may have this identity.
 */
void
clawt_link_accept_identity(ClawtLink *self, const gchar *agent_id);

void
clawt_link_accept_identity(ClawtLink *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_LINK(self));

    g_free(self->agent_id);
    self->agent_id = g_strdup(agent_id);
}

/* ── Object lifecycle ────────────────────────────────────────────── */

static void
clawt_link_dispose(GObject *object)
{
    ClawtLink *self = CLAWT_LINK(object);

    self->open = FALSE;

    if (self->cancellable != NULL)
        g_cancellable_cancel(self->cancellable);

    if (self->mcp_destroy != NULL && self->mcp_data != NULL) {
        self->mcp_destroy(self->mcp_data);
        self->mcp_destroy = NULL;
        self->mcp_data = NULL;
    }

    out_clear(self);
    g_clear_object(&self->input);
    g_clear_pointer(&self->reader, clawt_line_reader_free);
    self->output = NULL;

    if (self->connection != NULL) {
        g_io_stream_close(G_IO_STREAM(self->connection), NULL, NULL);
        g_clear_object(&self->connection);
    }

    g_clear_object(&self->cancellable);

    G_OBJECT_CLASS(clawt_link_parent_class)->dispose(object);
}

static void
clawt_link_finalize(GObject *object)
{
    ClawtLink *self = CLAWT_LINK(object);

    g_clear_pointer(&self->agent_id, g_free);
    g_clear_pointer(&self->agent_name, g_free);
    g_clear_pointer(&self->turn_ended, g_free);
    g_clear_pointer(&self->reply_failure, g_free);
    g_clear_pointer(&self->hello_turns, json_array_unref);
    g_clear_pointer(&self->context, g_main_context_unref);

    /* Here, not in dispose: a read in flight writes into it until then. */
    g_clear_pointer(&self->chunk, g_free);

    G_OBJECT_CLASS(clawt_link_parent_class)->finalize(object);
}

static void
clawt_link_class_init(ClawtLinkClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_link_dispose;
    object_class->finalize = clawt_link_finalize;

    /**
     * ClawtLink::hello:
     * @self: the link
     * @agent_id: the agent it claims to be
     * @token: (nullable): the token it presented
     *
     * An agent has identified itself and is waiting to be accepted.
     */
    signals[SIGNAL_HELLO] =
        g_signal_new("hello", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLink::message:
     * @self: the link
     * @room_id: (nullable): the room it was sent to
     * @body: the message
     * @thread_id: (nullable): the thread it replies into
     *
     * The agent sent a message.
     */
    signals[SIGNAL_MESSAGE] =
        g_signal_new("message", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 3,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLink::typing:
     * @self: the link
     * @room_id: (nullable): the room
     * @typing: whether the agent is composing
     */
    signals[SIGNAL_TYPING] =
        g_signal_new("typing", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING, G_TYPE_BOOLEAN);

    /**
     * ClawtLink::turn-session:
     * @self: the link
     * @room_id: the room the turn runs in
     * @cli_session: the CLI session id the agent runs it in
     *
     * The agent said which CLI session a running turn is in, on a typing
     * frame.  Emitted every time it says so, the same id included; the
     * listener keeps what it already has.  Since: VENTURE #230
     */
    signals[SIGNAL_TURN_SESSION] =
        g_signal_new("turn-session", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLink::closed:
     * @self: the link
     *
     * The connection has gone.  Emitted exactly once.
     */
    /**
     * ClawtLink::step:
     * @self: the link
     * @step: (type ClawtTurnStep): what the agent just did
     *
     * Emitted for each step of a turn the agent is running.
     *
     * Telemetry about work in flight, not a message.  Anything
     * connected to this must not enqueue, deliver or reply -- a step
     * that became a delivery would start a turn in whoever received it,
     * and a fleet where every agent starts a turn on every step of
     * every other agent's turn does nothing else.
     */
    signals[SIGNAL_STEP] =
        g_signal_new("step", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 1,
                     CLAWT_TYPE_TURN_STEP);

    /**
     * ClawtLink::failover:
     * @self: the link
     * @payload: (type Json.Object): the `agent.failover` payload
     *
     * The agent moved to a fallback backend because its own refused, or
     * came back to its own.  Telemetry, never a message.
     */
    signals[SIGNAL_FAILOVER] =
        g_signal_new("failover", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 1, JSON_TYPE_OBJECT);

    /**
     * ClawtLink::channel-turn:
     * @self: the link
     * @turn_id: the agent's own name for the turn
     * @room_id: (nullable): the room it runs in, or %NULL when it is over
     * @sender: (nullable): who wrote the message it answers
     *
     * A turn started on another channel of the agent's, such as Matrix,
     * began or ended.  Repeated after a reconnect while it runs.
     *
     * Since: 0.110.4
     */
    signals[SIGNAL_CHANNEL_TURN] =
        g_signal_new("channel-turn", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLink::channel-waiting:
     * @self: the link
     * @turn_id: the agent's own name for the message, and for its turn
     *
     * A message from another channel of the agent's is in the agent and
     * has no turn yet.  #ClawtLink::channel-turn with the same @turn_id
     * follows: as its turn begins, and with no room once it is dealt
     * with, whether or not it had one.
     *
     * Since: 0.110.11
     */
    signals[SIGNAL_CHANNEL_WAITING] =
        g_signal_new("channel-waiting", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    /**
     * ClawtLink::steered:
     * @self: the link
     * @room_id: (nullable): the room the message was for
     * @message_id: the daemon's id for the message
     * @outcome: "delivered", "indeterminate" or "refused"
     * @reason: (nullable): why it was refused
     * @asked: whether the running turn's engine was asked, which says
     *   where a refused message now stands in the agent's queue
     *
     * The agent says what became of a message the daemon asked it to
     * steer into its running turn.  Telemetry about a delivered message,
     * never a message.  Since: 0.28.0
     */
    signals[SIGNAL_STEERED] =
        g_signal_new("steered", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 5,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_BOOLEAN);

    /**
     * ClawtLink::delta:
     * @self: the link
     * @room_id: the room being answered
     * @message_id: the daemon's id for the message it answers
     * @kind: "text", "tool", "tool_end" or "retract"
     * @block: which block of the reply, from 1; 0 for a tool
     * @text: (nullable): the words, or the tool's name
     *
     * The next piece of a reply that is still being written, for a
     * delivery whose #ClawtTurnShape asked for it.  #ClawtLink::message
     * still brings the whole reply, and is the one that counts.
     * Since: 0.107.0
     */
    signals[SIGNAL_DELTA] =
        g_signal_new("delta", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 5,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT,
                     G_TYPE_STRING);

    /**
     * ClawtLink::cancelled:
     * @self: the link
     * @id: (nullable): the id clawt_link_cancel_turn() was given
     * @room_id: the room
     * @message_id: (nullable): the message, when the request named one
     * @outcome: "cancelled", "dropped", "absent", "invalid" or
     *   "unsupported"
     *
     * What became of a turn the agent was asked to end.
     * Since: 0.107.0
     */
    signals[SIGNAL_CANCELLED] =
        g_signal_new("cancelled", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 4,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING);

    /**
     * ClawtLink::reaction:
     * @self: the link
     * @room_id: the room
     * @message_id: the daemon's id for the message
     * @key: the emoji
     * @added: %FALSE when the agent takes it back
     *
     * The agent reacted to a message (chat.reaction).  Since: 0.83.0
     */
    signals[SIGNAL_REACTION] =
        g_signal_new("reaction", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 4,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_BOOLEAN);

    /**
     * ClawtLink::session-dropped:
     * @self: the link
     * @envelope_id: the id of the chat.session_drop this answers
     * @session_key: the key the agent echoed
     * @dropped: whether a conversation was forgotten
     * @reason: (nullable): absent, busy, invalid, unsupported or failed
     * @error_text: (nullable): the error member, when reason is failed
     *
     * The agent answered one chat.session_drop.  Since: 0.82.0
     */
    signals[SIGNAL_SESSION_DROPPED] =
        g_signal_new("session-dropped", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 5,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN,
                     G_TYPE_STRING, G_TYPE_STRING);

    /**
     * ClawtLink::matrix-verification:
     * @self: the link
     * @payload: the frame's payload, borrowed for the emission
     *
     * The agent reported one Matrix device verification opened, moved
     * on or ended (matrix.verification, libreclaw 0.42.0).  Emitted only
     * when its hello listed "matrix_verify".  Since: 0.94.0
     */
    signals[SIGNAL_MATRIX_VERIFICATION] =
        g_signal_new("matrix-verification", CLAWT_TYPE_LINK,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
                     JSON_TYPE_OBJECT | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * ClawtLink::matrix-verify-result:
     * @self: the link
     * @envelope_id: the id of the matrix.verify this answers
     * @payload: the frame's payload, borrowed for the emission
     *
     * The agent answered one matrix.verify.  A bootstrap's recovery key
     * is in @payload for this emission only: a handler copies what it
     * keeps, and the link wipes the member afterwards.  Since: 0.94.0
     */
    signals[SIGNAL_MATRIX_VERIFY_RESULT] =
        g_signal_new("matrix-verify-result", CLAWT_TYPE_LINK,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING,
                     JSON_TYPE_OBJECT | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * ClawtLink::matrix-tool-result:
     * @self: the link
     * @envelope_id: the id of the matrix.tool this answers
     * @payload: the frame's payload, borrowed for the emission
     *
     * The agent answered one matrix.tool (libreclaw 0.44.0).  Emitted
     * only when its hello listed "matrix_tools".  Since: 0.95.0
     */
    signals[SIGNAL_MATRIX_TOOL_RESULT] =
        g_signal_new("matrix-tool-result", CLAWT_TYPE_LINK,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING,
                     JSON_TYPE_OBJECT | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * ClawtLink::call:
     * @self: the link
     * @kind: `ring` or `state`
     * @payload: the frame's payload, borrowed for the emission
     *
     * Somebody calls the agent, or a call it carries moved on (libreclaw
     * 0.50.0; its docs/bridge.org, "Calls").  Emitted only when its hello
     * listed "calls".  Since: 0.109.0
     */
    signals[SIGNAL_CALL] =
        g_signal_new("call", CLAWT_TYPE_LINK,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
                     G_TYPE_STRING,
                     JSON_TYPE_OBJECT | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * ClawtLink::session-forked:
     * @self: the link
     * @envelope_id: the id of the chat.session_fork this answers
     * @from_key: (nullable): the source session's key, echoed
     * @at_message: (nullable): the delivery id the fork names, echoed
     * @new_key: (nullable): the new session's key, echoed
     * @mode: (nullable): native or unavailable
     * @reason: (nullable): why it is unavailable
     * @error_text: (nullable): the error member
     *
     * The agent answered one chat.session_fork.  Since: 0.82.0
     */
    signals[SIGNAL_SESSION_FORKED] =
        g_signal_new("session-forked", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 7,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                     G_TYPE_STRING);

    signals[SIGNAL_CLOSED] =
        g_signal_new("closed", CLAWT_TYPE_LINK, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
clawt_link_init(ClawtLink *self)
{
    self->cancellable = g_cancellable_new();
    self->open = FALSE;
    g_queue_init(&self->out_queue);
    self->out_max = CLAWT_LINK_MAX_QUEUED_BYTES;
    self->stall_ms = CLAWT_LINK_WRITE_STALL_SECONDS * 1000;
}
