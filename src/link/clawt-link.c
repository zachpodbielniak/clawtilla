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

#include <string.h>

/*
 * A frame larger than this is refused rather than buffered.
 *
 * Without a bound, one agent sending an unterminated line makes the daemon
 * allocate until it is killed -- taking every other agent with it.  Eight
 * megabytes is far above any real message and far below trouble.
 */
#define MAX_FRAME_BYTES (8 * 1024 * 1024)

/*
 * The longest CLI session id a typing frame may name (VENTURE #230).
 * Real ones are UUIDs; the bound keeps an agent from parking a megabyte
 * of text in every turn record it has open.
 */
#define CLAWT_LINK_CLI_SESSION_MAX (256)

enum {
    SIGNAL_HELLO,
    SIGNAL_MESSAGE,
    SIGNAL_TYPING,
    SIGNAL_STEP,
    SIGNAL_FAILOVER,
    SIGNAL_STEERED,
    SIGNAL_REACTION,
    SIGNAL_SESSION_DROPPED,
    SIGNAL_SESSION_FORKED,
    SIGNAL_MATRIX_VERIFICATION,
    SIGNAL_MATRIX_VERIFY_RESULT,
    SIGNAL_TURN_SESSION,
    SIGNAL_CLOSED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

struct _ClawtLink {
    GObject parent_instance;

    GSocketConnection *connection;
    GDataInputStream  *input;
    GOutputStream     *output;
    GCancellable      *cancellable;

    gchar    *agent_id;
    gchar    *agent_name;

    /* The `failure` of the chat.message_out being emitted, if it failed. */
    gchar    *reply_failure;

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
    gboolean  can_matrix_verify; /* "matrix_verify": matrix.verify (#476) */
    gboolean  reactions_on;     /* the daemon's orchestration.reactions */

    ClawtLinkMcpHandler mcp_handler;
    gpointer            mcp_data;
    GDestroyNotify      mcp_destroy;
    const gchar        *mcp_request_id; /* the frame being handled, or NULL */
};

G_DEFINE_FINAL_TYPE(ClawtLink, clawt_link, G_TYPE_OBJECT)

static void start_read(ClawtLink *self);

/* ── Writing ─────────────────────────────────────────────────────── */

/*
 * Serialises and writes one frame.  With @wipe the serialised line is
 * overwritten before it is freed: a frame carrying a secret (the
 * cross-signing password of a matrix.verify bootstrap, VENTURE #476)
 * leaves no copy of it in memory this function owned.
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
    g_autoptr(JsonGenerator) generator = NULL;
    g_autofree gchar *line = NULL;
    gsize length = 0;
    gboolean ok;

    if (!self->open || self->output == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                            "the link is closed");
        return FALSE;
    }

    envelope = lc_bridge_proto_encode(kind, id, payload);
    generator = json_generator_new();
    json_generator_set_root(generator, envelope);
    line = json_generator_to_data(generator, &length);

    if (line == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                            "could not serialise a frame");
        return FALSE;
    }

    ok = g_output_stream_write_all(self->output, line, length, NULL,
                                   self->cancellable, error) &&
         g_output_stream_write_all(self->output, "\n", 1, NULL,
                                   self->cancellable, error);

    if (wipe)
        explicit_bzero(line, length);

    return ok;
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
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autofree gchar *line = NULL;
    gsize length = 0;

    if (!self->open || self->output == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_CONNECTED,
                            "the link is closed");
        return FALSE;
    }

    json_generator_set_root(generator, node);
    line = json_generator_to_data(generator, &length);

    if (!g_output_stream_write_all(self->output, line, length, NULL,
                                   self->cancellable, error))
        return FALSE;

    return g_output_stream_write_all(self->output, "\n", 1, NULL,
                                     self->cancellable, error);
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
    self->can_matrix_verify = FALSE;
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
            }
        }
    }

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

    g_signal_emit(self, signals[SIGNAL_TYPING], 0, room_id, typing);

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

            if (cli_session != NULL && *cli_session != '\0' &&
                strlen(cli_session) <= CLAWT_LINK_CLI_SESSION_MAX &&
                g_utf8_validate(cli_session, -1, NULL))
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

    case LC_BRIDGE_FRAME_CHAT_STEERED:
        handle_steered(self, frame->payload);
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

static void
on_line_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ClawtLink) self = user_data;   /* balances the ref in start_read */
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = NULL;
    gsize length = 0;

    self->reading = FALSE;

    line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
                                                result, &length, &error);

    if (error != NULL) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            g_debug("link %s: read failed: %s",
                    self->agent_id != NULL ? self->agent_id : "(anonymous)",
                    error->message);
            clawt_link_close(self, NULL);
        }
        return;
    }

    if (line == NULL) {
        /* Clean end of stream: the agent went away. */
        clawt_link_close(self, NULL);
        return;
    }

    if (length > MAX_FRAME_BYTES) {
        g_warning("link %s: refusing a %" G_GSIZE_FORMAT " byte frame",
                  self->agent_id != NULL ? self->agent_id : "(anonymous)",
                  length);
        clawt_link_send_error(self, 413, "frame too large");
        start_read(self);
        return;
    }

    if (length > 0) {
        g_autoptr(JsonParser) parser = json_parser_new();
        g_autoptr(GError) parse_error = NULL;

        if (json_parser_load_from_data(parser, line, (gssize)length,
                                       &parse_error)) {
            LcBridgeFrame frame;

            if (lc_bridge_proto_decode(json_parser_get_root(parser), &frame,
                                       &parse_error)) {
                handle_frame(self, &frame);

                /*
                 * The line a matrix.verify_result arrived in may hold a
                 * recovery key (VENTURE #476): wiped before it is freed,
                 * as the parsed copy was in the handler.
                 */
                if (frame.kind == LC_BRIDGE_FRAME_MATRIX_VERIFY_RESULT)
                    explicit_bzero(line, length);
            } else
                clawt_link_send_error(self, 400, parse_error->message);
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
     * callback, and on_line_read touches freed memory.
     */
    g_data_input_stream_read_line_async(self->input, G_PRIORITY_DEFAULT,
                                        self->cancellable, on_line_read,
                                        g_object_ref(self));
}

/* ── Public API ──────────────────────────────────────────────────── */

ClawtLink *
clawt_link_new(GSocketConnection *connection)
{
    ClawtLink *self;

    g_return_val_if_fail(G_IS_SOCKET_CONNECTION(connection), NULL);

    self = g_object_new(CLAWT_TYPE_LINK, NULL);
    self->connection = g_object_ref(connection);

    self->input = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(connection)));
    g_data_input_stream_set_newline_type(self->input,
                                         G_DATA_STREAM_NEWLINE_TYPE_LF);

    self->output = g_io_stream_get_output_stream(G_IO_STREAM(connection));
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
                                   task_id, task_cgroup, NULL, error);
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

    g_clear_object(&self->input);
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
    g_clear_pointer(&self->reply_failure, g_free);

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
}
