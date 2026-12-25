/*
 * clawt-connector-bridge.c - An HTTP MCP server, spoken to over stdio
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The agent's CLI speaks MCP over stdin and stdout; some services offer
 * it only over HTTP.  Rather than let the CLI dial those directly -- which
 * would mean putting the credential in a `headers` block of the agent's
 * own .mcp.json, the exact leak the connector relay exists to prevent --
 * each message is forwarded here, with the header added on the way past.
 *
 * One request per message, several at a time.  It used to be one at a
 * time, and that hangs on the protocol itself: a server may ask the client
 * something in the middle of answering it (elicitation, sampling, roots),
 * and the client's reply sat unread behind the answer that was waiting for
 * it.  A ping, a cancellation and every other call waited there too.
 */

#include "clawtilla.h"
#include "clawt-http.h"
#include "integration/clawt-connector-bridge-private.h"
#include "integration/clawt-mcp-auth.h"

#include "mcp/clawt-mcp-relay.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gio/gio.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <libsoup/soup.h>

#define USER_AGENT "clawtilla/" CLAWT_VERSION_STRING

/* A tool result carrying a file or an image is routinely megabytes. */
#define BRIDGE_BUFFER_BYTES (64 * 1024)

/*
 * How long a request may take to be under way: the name, the connection,
 * TLS.  Nothing has reached the server while this runs.
 */
#define CONNECT_TIMEOUT_MS (60 * 1000)

/*
 * How long a server may say nothing to a message of the relay's own, or
 * to one that wants no answer: a notification is taken note of, and the
 * next page of a list is not a job.  Everything the client says waits
 * behind the handshake, so one unanswered `initialized` held the connector
 * for as long as a report may take.
 */
#define NOTICE_TIMEOUT_MS (60 * 1000)

/*
 * How long a server may then say nothing at all.  A report, a deployment
 * or a media job answers in one piece after minutes of silence; the one
 * limit there used to be, two minutes for everything, turned each of those
 * into "could not reach its server" while the server went on and did it.
 * The client has a limit of its own, and a server that is gone ends the
 * connection, so this is only for one that vanished without saying so.
 */
#define REPLY_TIMEOUT_MS (60 * 60 * 1000)

/*
 * How long a stream is left open after it has carried what was asked for.
 * A server ends it there; one that does not holds a connection for nothing.
 */
#define ANSWERED_GRACE_MS (5 * 1000)

/*
 * How long what the client says next waits for the answer to its
 * `initialized`, once that has been sent.  A server that needs it answers
 * in a round trip, and some refuse a call that overtakes it; one that
 * never answers is not waited for.
 */
#define INITIALIZED_GRACE_MS 250

/* How long the client's unanswered requests have once it has closed. */
#define CLIENT_GONE_MS (CLAWT_MCP_RELAY_GONE_BUSY_SECONDS * 1000)

/*
 * Connections to the one server.  All but one may be requests waiting for
 * their answers: the last is kept for what cannot wait, the client's reply
 * to the server and its notifications.
 */
#define BRIDGE_CONNECTIONS 32

/*
 * How many requests of the relay's own one client request may lead to,
 * each asked for by the answer to the last.  The directory stops at its
 * own page limit; this is the backstop for a server that never does.
 */
#define BRIDGE_MAX_DEPTH 128

typedef enum {
    LINE_REQUEST,       /* expects an answer */
    LINE_NOTICE,        /* a notification */
    LINE_ANSWER         /* the client's reply to the server */
} LineKind;

/* One line from the client, not sent yet. */
typedef struct {
    gchar    *line;
    LineKind  kind;
    gboolean  handshake;    /* nothing overtakes it */
    gchar    *id;           /* a request's */
    gchar    *cancels;      /* the id a cancellation names */
    gboolean  cancelled;    /* withdrawn while the policy had it */
} ClientLine;

typedef struct _Exchange Exchange;

typedef struct {
    SoupSession               *session;
    ClawtConnectorPlan        *plan;
    const ClawtMcpRelayPolicy *policy;
    GMainContext              *context;
    GMainLoop                 *loop;
    GOutputStream             *out;

    /*
     * Whether every request goes out through the egress gate, so a
     * refusal can say which setting would let it through.
     */
    gboolean                   gated;

    /* The client's side, and what it said that has not been sent. */
    GDataInputStream          *in;
    GCancellable              *reading;
    gboolean                   reading_now;
    gboolean                   eof;
    gint64                     ended_at;    /* when it closed; 0 before */
    GSource                   *gone;
    GQueue                     queue;

    /* What is with the server now. */
    GList                     *live;
    guint                      requests;
    guint                      most_requests;
    GList                     *judging;     /* lines with the policy now */
    gboolean                   handshake;

    /*
     * The session, and the client's own `initialize` to open another with
     * when the server has forgotten it.  @parked are the requests that
     * found that out, sent again once it is open.
     */
    gchar                     *session_id;
    gchar                     *initialize;
    gboolean                   reopening;
    gchar                     *old_session;
    GQueue                     parked;

    /* What the answers arriving now hold in memory between them. */
    ClawtMcpMemory             memory;

    guint                      connect_ms;
    guint                      notice_ms;
    guint                      reply_ms;
    guint                      gone_ms;

    /* Cancelled when a gate still asking somebody should stop. */
    GCancellable              *gave_up;
} HttpBridge;

/* Why the bridge sent a message of its own accord. */
typedef enum {
    OWN_NONE,           /* the client's, or the policy's */
    OWN_INITIALIZE,     /* opening a session again */
    OWN_INITIALIZED
} OwnMessage;

/* One POST and what comes back for it. */
struct _Exchange {
    HttpBridge     *bridge;
    gchar          *line;
    LineKind        kind;
    guint           depth;      /* 0 for the client's own */
    OwnMessage      own;
    gboolean        opens;      /* an `initialize`: it gives the session */
    gboolean        handshake;
    gboolean        counted;    /* in @bridge->requests */
    gchar          *cancels;

    SoupMessage    *message;
    GInputStream   *response;
    GCancellable   *cancellable;
    GSource        *timer;
    GSource        *grace;      /* until nothing waits behind it */
    gboolean        let_go;     /* and nothing does */
    guint           waits_ms;   /* what the timer was last set to */
    gchar          *session;    /* the one it was sent in */
    gchar          *chunk;

    ClawtMcpReader *reader;
    gchar          *id;         /* NULL when no answer is owed */
    gchar          *refusal;    /* what an error naming no request said */

    gboolean        sent;       /* it is with the server, or was */
    gboolean        retried;
    gboolean        answered;
    gboolean        timed_out;
    gboolean        client_gone;    /* timed out because of that */
    gboolean        abandoned;  /* the client no longer wants it */
    gboolean        closing;    /* only the grace after its answer is left */
    gboolean        ended;      /* read to its end, so nothing is cut off */
};

static void pump(HttpBridge *bridge);
static void exchange_send(Exchange *self);
static void exchange_read(Exchange *self);
static void exchange_done(Exchange *self);
static void exchange_new(HttpBridge  *bridge,
                         const gchar *line,
                         LineKind     kind,
                         guint        depth,
                         OwnMessage   own,
                         gboolean     handshake,
                         gboolean     counted,
                         const gchar *cancels);

static const gchar *
connector_name(HttpBridge *bridge)
{
    return bridge->plan->name != NULL ? bridge->plan->name : "?";
}

/* ── The client's side, outbound ─────────────────────────────────── */

/* The client cannot be written to, so there is nobody left to serve. */
static void
client_lost(HttpBridge *bridge)
{
    bridge->eof = TRUE;
    g_main_loop_quit(bridge->loop);
}

static void
write_line(HttpBridge *bridge, const gchar *line)
{
    g_autofree gchar *framed = g_strconcat(line, "\n", NULL);

    if (!g_output_stream_write_all(bridge->out, framed, strlen(framed), NULL,
                                   NULL, NULL) ||
        !g_output_stream_flush(bridge->out, NULL, NULL))
        client_lost(bridge);
}

/*
 * Whether the answer to @id is wanted, and by which request.  Usually the
 * one it came back for.  A server that sends another's answer down this
 * stream has answered that one, which then waits for nothing.
 */
static gboolean
was_asked(const gchar *id, gpointer user_data)
{
    Exchange *self = user_data;
    GList *link;

    if (self->id != NULL && g_str_equal(self->id, id)) {
        gboolean first = !self->answered;

        self->answered = TRUE;
        return first;
    }

    for (link = self->bridge->live; link != NULL; link = link->next) {
        Exchange *other = link->data;

        if (other->id == NULL || other->own != OWN_NONE || other->opens ||
            other->answered || other->abandoned ||
            !g_str_equal(other->id, id))
            continue;

        other->answered = TRUE;
        other->abandoned = TRUE;
        g_cancellable_cancel(other->cancellable);
        return TRUE;
    }

    return FALSE;
}

/* What the policy made of one message: for the client, for the server. */
static void
on_judged(const gchar *to_client, const gchar *to_server, gpointer user_data)
{
    Exchange *self = user_data;
    HttpBridge *bridge = self->bridge;

    /* A plain pipe goes through unread, and nobody asked whose it was. */
    if (to_client != NULL && self->id != NULL && !self->answered &&
        clawt_mcp_relay_line_answers(to_client, self->id))
        self->answered = TRUE;

    if (to_client != NULL) {
        /*
         * An error the gateway sent is named as the gateway's, so the
         * agent and whoever reads its transcript can tell "AnythingMCP
         * refused it" from a refusal clawtilla made on the way.
         */
        g_autofree gchar *named = bridge->plan->gateway != NULL
            ? clawt_broker_annotate_reply(to_client, bridge->plan->gateway)
            : NULL;

        write_line(bridge, named != NULL ? named : to_client);
    }

    if (to_server != NULL && self->depth < BRIDGE_MAX_DEPTH)
        exchange_new(bridge, to_server, LINE_REQUEST, self->depth + 1,
                     OWN_NONE, FALSE, FALSE, NULL);
}

/*
 * Tells the client, on the bridge's own account, that @reply is what its
 * request came to.
 *
 * A request the relay made itself -- the next page of a tool list, a
 * view's source -- carries an id the client never saw.  Its failure goes
 * back through the policy, which knows whose request it was made for.
 */
static void
answer_client(Exchange *self, const gchar *reply)
{
    HttpBridge *bridge = self->bridge;
    g_autofree gchar *to_client = NULL;
    g_autofree gchar *to_server = NULL;

    if (reply == NULL || self->own != OWN_NONE || self->abandoned ||
        self->answered)
        return;

    self->answered = TRUE;

    if (self->depth == 0) {
        write_line(bridge, reply);
        return;
    }

    clawt_mcp_relay_policy_inbound(bridge->policy, reply, &to_client,
                                   &to_server);

    if (to_client != NULL)
        write_line(bridge, to_client);
}

/* As answer_client(), with a sentence for the agent. */
static void
answer_failure(Exchange *self, const gchar *said)
{
    g_autofree gchar *reply = clawt_connector_relay_failure_reply(self->line,
                                                                  said);

    answer_client(self, reply);
}

/* ── One exchange ────────────────────────────────────────────────── */

static void
exchange_disarm(Exchange *self)
{
    if (self->timer == NULL)
        return;

    g_source_destroy(self->timer);
    g_clear_pointer(&self->timer, g_source_unref);
}

static gboolean
on_exchange_timer(gpointer user_data)
{
    Exchange *self = user_data;

    self->timed_out = TRUE;
    g_cancellable_cancel(self->cancellable);

    return G_SOURCE_REMOVE;
}

/*
 * Bounds the wait that starts now, in place of the last one.
 *
 * Below the streams' priority: the loop may have been held in an approval
 * for longer than the limit, with the answer sitting there unread.
 */
static void
exchange_arm(Exchange *self, guint milliseconds)
{
    exchange_disarm(self);
    self->waits_ms = milliseconds;
    self->timer = g_timeout_source_new(milliseconds);
    g_source_set_priority(self->timer, G_PRIORITY_LOW);
    g_source_set_callback(self->timer, on_exchange_timer, self, NULL);
    g_source_attach(self->timer, self->bridge->context);
}

/*
 * How long the server may be silent about it.  As long as a job takes for
 * what the client asked, and no longer than a word takes for the rest.
 */
static guint
exchange_patience(Exchange *self)
{
    gboolean clients = self->kind == LINE_REQUEST && self->depth == 0 &&
                       self->own == OWN_NONE;

    return clients ? self->bridge->reply_ms : self->bridge->notice_ms;
}

/* The server has the request: from here nobody knows what it did with it. */
static void
on_wrote_headers(SoupMessage *message, gpointer user_data)
{
    Exchange *self = user_data;

    (void)message;

    self->sent = TRUE;
    exchange_arm(self, exchange_patience(self));
}

/* The handshake is over as far as the queue behind it is concerned. */
static void
exchange_release_handshake(Exchange *self)
{
    if (!self->handshake)
        return;

    self->handshake = FALSE;
    self->bridge->handshake = FALSE;
}

/*
 * Notes an error with a null id: a server that refuses before it reads the
 * request, a session it does not know for one.  The client cannot tell
 * which of its requests that was; here it is known.
 */
static void
note_refusal(Exchange *self, const gchar *message)
{
    g_autoptr(JsonNode) node = NULL;
    JsonObject *object;
    JsonNode *id;

    if (self->id == NULL || self->answered)
        return;

    node = json_from_string(message, NULL);

    if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
        return;

    object = json_node_get_object(node);
    id = json_object_get_member(object, "id");

    if ((id == NULL || JSON_NODE_HOLDS_NULL(id)) &&
        json_object_has_member(object, "error") &&
        JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "error"))) {
        g_free(self->refusal);
        self->refusal = g_strdup(json_object_get_string_member_with_default(
            json_object_get_object_member(object, "error"), "message",
            "it gave no reason"));
    }
}

/*
 * One message read off a response, whole or described.  A message too
 * big to hold becomes the budget's reply, which then goes through the
 * policy like any other.
 */
static void
on_response_message(const gchar             *message,
                    gsize                    length,
                    const ClawtMcpOversized *oversized,
                    gpointer                 user_data)
{
    Exchange *self = user_data;
    g_autofree gchar *line = NULL;

    (void)length;

    if (self->abandoned)
        return;

    /*
     * One line, whatever the server's layout: a body may be printed over
     * several, and the client reads each line as a message.  A newline in
     * JSON is only ever between tokens, so a space is the same document.
     */
    line = (message != NULL)
        ? g_strdelimit(g_strdup(message), "\r\n", ' ')
        : clawt_mcp_relay_oversized_line(self->bridge->policy, oversized);

    if (line == NULL || line[strspn(line, " \t")] == '\0')
        return;

    /* The bridge's own handshake is nobody else's business. */
    if (self->own != OWN_NONE) {
        if (self->id != NULL && clawt_mcp_relay_line_answers(line, self->id))
            self->answered = TRUE;

        return;
    }

    note_refusal(self, line);
    clawt_mcp_relay_policy_receive(self->bridge->policy, line,
                                   message == NULL, was_asked, on_judged,
                                   self);
}

/*
 * Every request is answered.  What counts is an answer to this one: a
 * progress note, a blank body or half a message leaves the client waiting
 * on an id nothing will answer -- an agent sees a tool that hangs -- so it
 * gets the same tool error a request that never arrived does.
 */
static void
exchange_answer_if_owed(Exchange *self, gboolean failed)
{
    const gchar *name = connector_name(self->bridge);
    g_autofree gchar *said = NULL;

    if (self->id == NULL || self->answered || self->abandoned)
        return;

    if (self->refusal != NULL)
        said = g_strdup_printf(
            "The connector '%s' tool server refused the request: %s",
            name, self->refusal);
    else if (self->reader != NULL && clawt_mcp_reader_is_stopped(self->reader))
        said = g_strdup_printf(
            "The connector '%s' tool server sent more than %d MiB as one "
            "message and was stopped, so whether this was done is not "
            "known. Narrow the call.", name,
            CLAWT_MCP_RESULT_MESSAGE_MAX / (1024 * 1024));
    else if (failed)
        said = g_strdup_printf(
            "The connector '%s' tool server's answer broke off before "
            "it was complete, so nothing it said can be trusted to "
            "have run or not.", name);
    else
        said = g_strdup_printf(
            "The connector '%s' tool server ended its response without "
            "answering this request, so whether it was done is not "
            "known.", name);

    answer_failure(self, said);
}

/* Closed without waiting for the rest of it, which may never come. */
static void
on_response_closed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    (void)user_data;

    (void)g_input_stream_close_finish(G_INPUT_STREAM(source), result, NULL);
}

static void
exchange_drop_response(Exchange *self)
{
    if (self->response == NULL)
        return;

    /*
     * Letting go of a body that has not ended closes it, and libsoup
     * closes one by reading what is left -- blocking, and for ever on a
     * stream whose server keeps it open.  Cancelled before it starts, the
     * close drops the connection instead.  One read to its end is simply
     * let go, and its connection kept for the next request.
     */
    if (!self->ended && !g_input_stream_is_closed(self->response)) {
        g_autoptr(GCancellable) at_once = g_cancellable_new();

        g_cancellable_cancel(at_once);
        g_input_stream_close_async(self->response, G_PRIORITY_DEFAULT,
                                   at_once, on_response_closed, NULL);
    }

    g_clear_object(&self->response);
}

static void
exchange_free(Exchange *self)
{
    exchange_disarm(self);

    if (self->grace != NULL) {
        g_source_destroy(self->grace);
        g_source_unref(self->grace);
    }

    exchange_drop_response(self);

    if (self->message != NULL)
        g_signal_handlers_disconnect_by_data(self->message, self);

    g_clear_object(&self->message);
    g_clear_object(&self->cancellable);
    clawt_mcp_reader_free(self->reader);
    g_free(self->line);
    g_free(self->cancels);
    g_free(self->session);
    g_free(self->chunk);
    g_free(self->id);
    g_free(self->refusal);
    g_free(self);
}

static void
maybe_finish(HttpBridge *bridge)
{
    if (bridge->eof && bridge->live == NULL && bridge->judging == NULL &&
        g_queue_is_empty(&bridge->queue))
        g_main_loop_quit(bridge->loop);
}

/*
 * Drops the client's request @id, which it has cancelled: the server has
 * been told, and the client will not read an answer.  Held for one, the
 * request kept a connection until the server got round to it.
 */
static void
abandon_request(HttpBridge *bridge, const gchar *id)
{
    GList *link;

    for (link = bridge->live; link != NULL; link = link->next) {
        Exchange *one = link->data;

        if (one->depth == 0 && one->own == OWN_NONE && one->id != NULL &&
            !one->handshake && g_strcmp0(one->id, id) == 0) {
            one->abandoned = TRUE;
            g_cancellable_cancel(one->cancellable);
        }
    }
}

/*
 * The session is open again, or is not to be had: every request that found
 * the old one gone goes out in the new one, or is answered.
 *
 * On failure the old id is kept: the next request finds the same 404 and
 * tries again, by when the server may be back.
 */
static void
reopen_finished(HttpBridge *bridge, gboolean open)
{
    GQueue parked = bridge->parked;
    Exchange *one;

    g_queue_init(&bridge->parked);
    bridge->reopening = FALSE;

    if (open) {
        g_clear_pointer(&bridge->old_session, g_free);
        g_printerr("clawtilla: the tool server of connector '%s' had "
                   "forgotten this session; a new one is open\n",
                   connector_name(bridge));
    } else {
        g_free(bridge->session_id);
        bridge->session_id = g_steal_pointer(&bridge->old_session);
    }

    while ((one = g_queue_pop_head(&parked)) != NULL) {
        if (open && !one->abandoned) {
            exchange_send(one);
            continue;
        }

        if (!one->abandoned) {
            g_autofree gchar *said = g_strdup_printf(
                "The connector '%s' tool server has forgotten this session "
                "(HTTP 404) and did not open a new one, so nothing ran.",
                connector_name(bridge));

            answer_failure(one, said);
        }

        exchange_done(one);
    }
}

/*
 * The server answered 404 to a session it had given out, which is how it
 * says the session is gone: it restarted, or let it expire.  The client
 * did its handshake once and will not do it again, so without this every
 * later call failed until the agent's CLI was started afresh.
 */
static void
exchange_reopen(Exchange *self)
{
    HttpBridge *bridge = self->bridge;

    exchange_disarm(self);
    exchange_drop_response(self);
    self->retried = TRUE;
    self->sent = FALSE;

    self->ended = FALSE;

    /* Another request found it out first, and it is open by now. */
    if (!bridge->reopening &&
        g_strcmp0(self->session, bridge->session_id) != 0) {
        exchange_send(self);
        return;
    }

    g_queue_push_tail(&bridge->parked, self);

    if (bridge->reopening)
        return;

    bridge->reopening = TRUE;
    bridge->old_session = g_steal_pointer(&bridge->session_id);
    exchange_new(bridge, bridge->initialize, LINE_REQUEST, 0, OWN_INITIALIZE,
                 FALSE, FALSE, NULL);
}

/* Takes it off the bridge's books and frees it.  Nothing is called. */
static void
exchange_retire(Exchange *self)
{
    HttpBridge *bridge = self->bridge;
    g_autofree gchar *cancels = g_steal_pointer(&self->cancels);

    exchange_release_handshake(self);
    bridge->live = g_list_remove(bridge->live, self);

    if (self->counted)
        bridge->requests--;

    exchange_free(self);

    if (cancels != NULL)
        abandon_request(bridge, cancels);
}

/* It is over, answered or not. */
static void
exchange_done(Exchange *self)
{
    HttpBridge *bridge = self->bridge;
    OwnMessage own = self->own;
    gboolean opened = self->answered;
    gboolean let_go = self->let_go;

    exchange_retire(self);

    if (own == OWN_INITIALIZE && opened)
        exchange_new(bridge,
                     "{\"jsonrpc\":\"2.0\","
                     "\"method\":\"notifications/initialized\"}",
                     LINE_NOTICE, 0, OWN_INITIALIZED, FALSE, FALSE, NULL);
    else if (own != OWN_NONE && !let_go)
        reopen_finished(bridge, own == OWN_INITIALIZED);

    pump(bridge);
    maybe_finish(bridge);
}

/*
 * Takes the credential from its file again before a request goes out.
 *
 * The daemon renews a token by writing the file, and a relay lives as
 * long as the CLI that started it -- which for a persistent one is days
 * over an hour-long token.  Read once at the start, every call after the
 * first renewal went out with the dead one and was told the sign-in had
 * expired.  A small file on this machine, before a request over the
 * network: not worth remembering its mtime for.
 */
static void
refresh_credential(ClawtConnectorPlan *plan)
{
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(GError) error = NULL;

    if (plan->credential_binding == NULL)
        return;

    token = clawt_connector_load_token(plan->credential_binding,
                                       plan->credential_dir, &error);

    if (token == NULL) {
        /*
         * Withdrawn, or no longer for this server: send nothing.  A file
         * that merely could not be read just now keeps what was sent
         * last, which the server judges.
         */
        if (!g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND) &&
            !g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_AUTH) &&
            !g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            return;
    }

    if (plan->header_value != NULL)
        memset((void *volatile)plan->header_value, 0,
               strlen(plan->header_value));

    g_clear_pointer(&plan->header_value, g_free);

    if (token != NULL)
        plan->header_value = clawt_connector_format_credential(
            plan->credential_info, token->access_token);
}

/* @line as a POST to the connector's server; NULL when its URL is not one. */
static SoupMessage *
bridge_message(HttpBridge *bridge, const gchar *line)
{
    g_autoptr(SoupMessage) message = NULL;
    g_autoptr(GBytes) request = NULL;
    SoupMessageHeaders *headers;

    message = clawt_http_message_new("POST", bridge->plan->url,
                                     CLAWT_HTTP_CARRIES_CREDENTIALS);

    if (message == NULL)
        return NULL;

    request = g_bytes_new(line, strlen(line));
    soup_message_set_request_body_from_bytes(message, "application/json",
                                             request);

    headers = soup_message_get_request_headers(message);

    soup_message_headers_replace(headers, "Accept",
                                 "application/json, text/event-stream");

    refresh_credential(bridge->plan);

    if (bridge->plan->header_value != NULL)
        soup_message_headers_replace(headers, bridge->plan->header_name,
                                     bridge->plan->header_value);

    /*
     * A streamable-HTTP server hands out a session id on initialize and
     * refuses every later request that does not carry it back.  Without
     * this the relay works exactly once per process, which reads as the
     * server being broken after the handshake.
     */
    if (bridge->session_id != NULL)
        soup_message_headers_replace(headers, "Mcp-Session-Id",
                                     bridge->session_id);

    return g_steal_pointer(&message);
}

/* What was said of a request that came to nothing at all. */
static void
exchange_no_response(Exchange *self, const GError *error, gboolean refused)
{
    HttpBridge *bridge = self->bridge;
    ClawtConnectorPlan *plan = bridge->plan;
    g_autofree gchar *why = NULL;

    if (self->client_gone)
        why = g_strdup_printf("it had not answered %u seconds after the "
                              "client closed", bridge->gone_ms / 1000);
    else if (self->timed_out && self->sent)
        why = g_strdup_printf("it said nothing for %u seconds",
                              self->waits_ms / 1000);
    else if (self->timed_out)
        why = g_strdup_printf("no connection within %u seconds",
                              self->waits_ms / 1000);
    else
        why = g_strdup(error->message);

    g_printerr("clawtilla: the request to the tool server failed: %s\n", why);

    /*
     * With the server, and no answer.  It may well have done what it was
     * asked, so this must not read as a server that was never reached: an
     * agent told that sends the request again, and the order is placed
     * twice.
     */
    if (self->sent && !refused) {
        g_autofree gchar *who = plan->gateway != NULL
            ? g_strdup_printf("%s, the integration broker clawtilla runs,",
                              plan->gateway)
            : g_strdup_printf("The connector '%s' tool server",
                              connector_name(bridge));
        g_autofree gchar *said = g_strdup_printf(
            "%s was sent this request but did not answer it (%s), so whether "
            "it was done is not known. Check before asking for it again.",
            who, why);

        answer_failure(self, said);
        return;
    }

    /*
     * A gateway that is not answering gets a reply naming it; any other
     * server one naming the connector.  Without one the client waits on a
     * request id nothing will ever answer, which an agent sees as a tool
     * that hangs.
     */
    if (plan->gateway != NULL) {
        g_autofree gchar *reply = clawt_broker_refusal_reply(
            self->line, plan->gateway, connector_name(bridge), 0, why);

        answer_client(self, reply);
    } else {
        g_autofree gchar *said = g_strdup_printf(
            "The connector '%s' could not reach its tool server at "
            "%s: %s.%s", connector_name(bridge), plan->url, why,
            bridge->gated
                ? " This agent's network is gated, so the request went "
                  "through clawtilla's egress gate; a server on this "
                  "machine or the local network is reachable only when "
                  "the person adds its address to egress.allow."
                : "");

        answer_failure(self, said);
    }
}

/*
 * Whether @body is a JSON-RPC message of the server's own, which is
 * passed through whatever the status: plenty of servers send a JSON-RPC
 * error with a 400 or a 500, and it says more than anything said here.
 */
static gboolean
is_jsonrpc(const gchar *content_type, const gchar *body)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonNode *root;

    if (body == NULL || *body == '\0')
        return FALSE;

    if (content_type != NULL && strstr(content_type, "text/event-stream"))
        return strstr(body, "data:") != NULL;

    parser = json_parser_new();

    if (!json_parser_load_from_data(parser, body, -1, NULL))
        return FALSE;

    root = json_parser_get_root(parser);

    return root != NULL && JSON_NODE_HOLDS_OBJECT(root) &&
           json_object_has_member(json_node_get_object(root), "jsonrpc");
}

/* The response has ended, or will not be read further. */
static void
exchange_end_of_response(Exchange *self, gboolean failed)
{
    /*
     * What an answered request's stream broke off in is not passed on;
     * neither is anything of one the client gave up.
     */
    if (!self->abandoned && !clawt_mcp_reader_finish(self->reader))
        failed = TRUE;

    exchange_answer_if_owed(self, failed);
    exchange_done(self);
}

static void
on_chunk(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Exchange *self = user_data;
    g_autoptr(GError) error = NULL;
    gssize got = g_input_stream_read_finish(G_INPUT_STREAM(source), result,
                                            &error);

    if (got < 0) {
        /* Not news when it is only the grace after an answer running out. */
        if (!self->abandoned && !self->answered)
            g_printerr("clawtilla: reading the tool server's answer "
                       "failed: %s\n",
                       self->timed_out ? "it said nothing for too long"
                                       : error->message);

        exchange_end_of_response(self, TRUE);
        return;
    }

    if (got == 0) {
        self->ended = TRUE;
        exchange_end_of_response(self, FALSE);
        return;
    }

    clawt_mcp_reader_feed(self->reader, self->chunk, (gsize)got);

    if (clawt_mcp_reader_is_stopped(self->reader)) {
        exchange_end_of_response(self, TRUE);
        return;
    }

    /* The bridge asked for this one, and has what it asked for. */
    if (self->own != OWN_NONE && self->answered) {
        exchange_done(self);
        return;
    }

    if (self->answered && self->handshake) {
        exchange_release_handshake(self);
        pump(self->bridge);
    }

    exchange_read(self);
}

static void
exchange_read(Exchange *self)
{
    /*
     * The wait starts again with every byte -- a server that is working
     * says so with comments or progress -- until the answer is in.  From
     * there it is once, whatever else is sent.
     */
    if (self->kind == LINE_REQUEST && !self->answered) {
        exchange_arm(self, exchange_patience(self));
    } else if (!self->closing) {
        self->closing = TRUE;
        exchange_arm(self, ANSWERED_GRACE_MS);
    }

    g_input_stream_read_async(self->response, self->chunk,
                              BRIDGE_BUFFER_BYTES, G_PRIORITY_DEFAULT,
                              self->cancellable, on_chunk, self);
}

/*
 * A streamable-HTTP server may answer either with one JSON object or
 * with an SSE stream carrying several.  Both are handled, because which
 * one arrives is the server's choice per request and not a property of
 * the server -- a client that understands only JSON works until the
 * first tool call that streams.
 *
 * Read a chunk at a time through a bounded reader.  The bridge used to
 * read the whole body and look at it afterwards, so a server answering
 * with a gigabyte had it held in memory before anything here could say
 * it was too big -- a limit applied after the read.
 */
static void
exchange_read_response(Exchange *self, const gchar *head, gsize head_length)
{
    HttpBridge *bridge = self->bridge;
    ClawtMcpFraming framing = CLAWT_MCP_FRAMING_WHOLE;
    SoupMessageHeaders *headers =
        soup_message_get_response_headers(self->message);
    const gchar *type = soup_message_headers_get_content_type(headers, NULL);
    const gchar *fresh = soup_message_headers_get_one(headers,
                                                      "Mcp-Session-Id");

    /*
     * Only an `initialize` gives a session.  Servers repeat the id on
     * every answer, and one that was slow arrives after its session has
     * been replaced -- or while the next is being opened, when there is
     * none to compare it with, and it brought the dead one back.
     */
    if (fresh != NULL && self->opens &&
        (bridge->session_id == NULL ||
         g_strcmp0(self->session, bridge->session_id) == 0)) {
        gchar *copy = g_strdup(fresh);

        g_free(bridge->session_id);
        bridge->session_id = copy;
    }

    /*
     * A notification is delivered once the server has said anything: it
     * has no id, and gets 202 with nothing in it.  The reader delivers
     * nothing for an empty body, so no empty line goes on the wire for a
     * message the client never asked for.
     */
    if (self->id == NULL && self->handshake) {
        exchange_release_handshake(self);
        pump(bridge);
    }

    if (type != NULL && strstr(type, "text/event-stream"))
        framing = CLAWT_MCP_FRAMING_SSE;

    self->reader = clawt_mcp_reader_new(
        framing, CLAWT_MCP_RESULT_HOLD_MAX,
        (bridge->policy->results != NULL && self->own == OWN_NONE)
            ? clawt_mcp_results_get_spill_dir(bridge->policy->results)
            : NULL,
        on_response_message, self);
    clawt_mcp_reader_share_memory(self->reader, &bridge->memory);

    if (self->chunk == NULL)
        self->chunk = g_malloc(BRIDGE_BUFFER_BYTES);

    /* What was already read to judge the answer goes first. */
    if (head != NULL && head_length > 0)
        clawt_mcp_reader_feed(self->reader, head, head_length);

    exchange_read(self);
}

/* A failure status, judged on the first buffer of its body. */
static void
exchange_refused(Exchange *self, const gchar *body, gsize length)
{
    HttpBridge *bridge = self->bridge;
    ClawtConnectorPlan *plan = bridge->plan;
    const gchar *name = connector_name(bridge);
    guint status = soup_message_get_status(self->message);
    SoupMessageHeaders *headers =
        soup_message_get_response_headers(self->message);
    const gchar *gate = soup_message_headers_get_one(headers,
                                                     "X-Clawtilla-Egress");
    g_autofree gchar *said = NULL;

    /*
     * Anything a gateway refuses, a 401 included: there is no sign-in to
     * offer for a broker's connector, only a key to store, and the
     * refusal says which `clawtilla broker key` stores it.
     */
    if (plan->gateway != NULL) {
        g_autofree gchar *reason = clawt_broker_reason_from_body(body);
        g_autofree gchar *reply = clawt_broker_refusal_reply(
            self->line, plan->gateway, name, status, reason);

        answer_client(self, reply);
        g_printerr("clawtilla: %s answered %u for connector '%s'\n",
                   plan->gateway, status, name);
        exchange_done(self);
        return;
    }

    if (is_jsonrpc(soup_message_headers_get_content_type(headers, NULL),
                   body)) {
        exchange_read_response(self, body, length);
        return;
    }

    /*
     * A refusal that is not the server's own JSON-RPC -- the egress
     * gate's 403, a proxy's 502, an HTML error page -- is answered here.
     * Passed through, it is not a message the client can parse, and the
     * request it belonged to was never answered at all.
     *
     * The gate's own answer carries its reason in a header.  Only a 403
     * is a decision egress.allow can change; a 502 is the gate failing to
     * reach a server it was allowed to.
     */
    if (gate != NULL && status == 403)
        said = g_strdup_printf(
            "clawtilla's egress gate refused the connector '%s' "
            "(%s): %s. This agent's network is gated; if %s is "
            "meant to be reachable, the person adds its address to "
            "egress.allow.", name, plan->url, gate, plan->url);
    else if (gate != NULL)
        said = g_strdup_printf(
            "clawtilla's egress gate could not reach the connector "
            "'%s' tool server (%s): %s.", name, plan->url, gate);
    else
        said = g_strdup_printf(
            "The connector '%s' tool server answered HTTP %u, so "
            "nothing ran.", name, status);

    answer_failure(self, said);

    g_printerr("clawtilla: %s answered %u for connector '%s'%s%s\n",
               plan->url, status, name, gate != NULL ? ": " : "",
               gate != NULL ? gate : "");
    exchange_done(self);
}

static void
on_refusal_body(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Exchange *self = user_data;
    g_autofree gchar *body = g_steal_pointer(&self->chunk);
    gsize got = 0;

    /* As much as came; a refusal cut short is still a refusal. */
    (void)g_input_stream_read_all_finish(G_INPUT_STREAM(source), result, &got,
                                         NULL);
    body[got] = '\0';

    if (self->abandoned) {
        exchange_done(self);
        return;
    }

    exchange_refused(self, body, got);
}

static void
on_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Exchange *self = user_data;
    HttpBridge *bridge = self->bridge;
    ClawtConnectorPlan *plan = bridge->plan;
    g_autoptr(GError) error = NULL;
    gboolean refused = FALSE;
    guint status;

    self->response = soup_session_send_finish(SOUP_SESSION(source), result,
                                              &error);

    if (self->abandoned) {
        exchange_done(self);
        return;
    }

    /*
     * The body as a stream, so it is bounded while it is read; the
     * redirect refusal clawt_http_send_and_read() makes is made here
     * too, on the headers, before a byte of the body is taken.
     */
    if (self->response != NULL &&
        !clawt_http_check_redirect(self->message, &error)) {
        exchange_drop_response(self);
        refused = TRUE;
    }

    if (self->response == NULL) {
        exchange_no_response(self, error, refused);
        exchange_done(self);
        return;
    }

    status = soup_message_get_status(self->message);

    /* The bridge's own handshake: opened, or not. */
    if (self->own != OWN_NONE &&
        (self->own == OWN_INITIALIZED || status < 200 || status >= 300)) {
        exchange_done(self);
        return;
    }

    /*
     * A 404 to a request that carried a session id: the session is gone.
     * A new one is opened and the request sent in it, once.  Not for the
     * client's answer to the server: what it answers went with the old
     * session, or the server has merely stopped waiting for it.
     */
    if (status == SOUP_STATUS_NOT_FOUND && self->session != NULL &&
        bridge->initialize != NULL && !self->retried &&
        self->kind != LINE_ANSWER) {
        exchange_reopen(self);
        return;
    }

    /*
     * A 401 is answered here rather than passed through.  Passed through,
     * it starts the agent CLI's own sign-in, which cannot work -- the
     * relay holds the credential, not the CLI -- and the CLI reports only
     * that the server failed.  A server that lists tools to anybody and
     * refuses only tool calls made this invisible until the first call;
     * so a refused tools/call becomes a tool error naming the connector
     * and the sign-in, and the daemon is told so a client can offer one.
     */
    if (status == SOUP_STATUS_UNAUTHORIZED && plan->gateway == NULL) {
        g_autofree gchar *challenge = g_strdup(soup_message_headers_get_one(
            soup_message_get_response_headers(self->message),
            "WWW-Authenticate"));
        g_autofree gchar *reply = clawt_mcp_auth_unauthorized_reply(
            self->line, connector_name(bridge), plan->header_value != NULL);

        answer_client(self, reply);
        g_printerr("clawtilla: %s answered 401; the connector '%s' needs "
                   "a sign-in\n", plan->url, connector_name(bridge));

        /*
         * Over and off the books before the daemon is told, which turns
         * the loop; and told before the next line goes, which may wait
         * for a person.
         */
        exchange_retire(self);

        if (plan->unauthorized != NULL)
            plan->unauthorized(plan->name, challenge,
                               plan->header_value != NULL,
                               plan->unauthorized_data);

        pump(bridge);
        maybe_finish(bridge);
        return;
    }

    /*
     * A failure status is judged on its first buffer, read bounded: a
     * JSON-RPC error is a sentence, and an HTML error page or a gate's
     * refusal is answered without reading the rest of it.  A success is
     * never read here -- it goes straight to the bounded reader.
     */
    if (status >= 400) {
        self->chunk = g_malloc0(BRIDGE_BUFFER_BYTES + 1);
        exchange_arm(self, bridge->connect_ms);
        g_input_stream_read_all_async(self->response, self->chunk,
                                      BRIDGE_BUFFER_BYTES, G_PRIORITY_DEFAULT,
                                      self->cancellable, on_refusal_body,
                                      self);
        return;
    }

    exchange_read_response(self, NULL, 0);
}

/* A client that has closed does not wait for one of those to be answered. */
static void
drop_let_go(HttpBridge *bridge)
{
    GList *link;

    for (link = bridge->live; link != NULL; link = link->next) {
        Exchange *one = link->data;

        if (one->let_go) {
            one->abandoned = TRUE;
            g_cancellable_cancel(one->cancellable);
        }
    }
}

/*
 * The server has had its `initialized` for long enough.  The exchange goes
 * on until its own limit; it only stops being waited for.
 */
static gboolean
on_initialized_grace(gpointer user_data)
{
    Exchange *self = user_data;
    HttpBridge *bridge = self->bridge;

    self->let_go = TRUE;
    exchange_release_handshake(self);

    /* Nothing of @self from here: either of these may turn the loop. */
    if (self->own == OWN_INITIALIZED)
        reopen_finished(bridge, TRUE);

    pump(bridge);

    if (bridge->eof)
        drop_let_go(bridge);

    return G_SOURCE_REMOVE;
}

static void
on_wrote_initialized(SoupMessage *message, gpointer user_data)
{
    Exchange *self = user_data;

    (void)message;

    if (self->grace != NULL || self->let_go)
        return;

    self->grace = g_timeout_source_new(INITIALIZED_GRACE_MS);
    g_source_set_callback(self->grace, on_initialized_grace, self, NULL);
    g_source_attach(self->grace, self->bridge->context);
}

/* Sends it, for the first time or in a new session. */
static void
exchange_send(Exchange *self)
{
    HttpBridge *bridge = self->bridge;

    if (self->message != NULL)
        g_signal_handlers_disconnect_by_data(self->message, self);

    g_clear_object(&self->message);
    self->message = bridge_message(bridge, self->line);

    if (self->message == NULL) {
        g_autofree gchar *said = g_strdup_printf(
            "The connector '%s' has a url that cannot be dialled: '%s'. It "
            "must be a whole one, https:// included; the person corrects it "
            "on the connector.", connector_name(bridge), bridge->plan->url);

        /* Answered, or the client waits on its initialize for ever. */
        answer_failure(self, said);
        g_printerr("clawtilla: '%s' is not a URL that can be dialled\n",
                   bridge->plan->url);
        exchange_done(self);
        return;
    }

    g_free(self->session);
    self->session = g_strdup(bridge->session_id);
    g_signal_connect(self->message, "wrote-headers",
                     G_CALLBACK(on_wrote_headers), self);

    if (self->kind == LINE_NOTICE &&
        (self->handshake || self->own == OWN_INITIALIZED))
        g_signal_connect(self->message, "wrote-body",
                         G_CALLBACK(on_wrote_initialized), self);

    exchange_arm(self, bridge->connect_ms);
    soup_session_send_async(bridge->session, self->message,
                            G_PRIORITY_DEFAULT, self->cancellable, on_sent,
                            self);
}

static void
exchange_new(HttpBridge  *bridge,
             const gchar *line,
             LineKind     kind,
             guint        depth,
             OwnMessage   own,
             gboolean     handshake,
             gboolean     counted,
             const gchar *cancels)
{
    Exchange *self = g_new0(Exchange, 1);

    self->bridge = bridge;
    self->line = g_strdup(line);
    self->kind = kind;
    self->depth = depth;
    self->own = own;
    self->opens = kind == LINE_REQUEST &&
                  (handshake || own == OWN_INITIALIZE);
    self->handshake = handshake;
    self->counted = counted;
    self->cancels = g_strdup(cancels);
    self->id = clawt_mcp_relay_request_id(line);
    self->cancellable = g_cancellable_new();
    bridge->live = g_list_append(bridge->live, self);

    exchange_send(self);
}

/* ── The client's side, inbound ──────────────────────────────────── */

static void
client_line_free(ClientLine *self)
{
    g_free(self->line);
    g_free(self->id);
    g_free(self->cancels);
    g_free(self);
}

/*
 * What kind of message @line is, for deciding when it goes.  Nothing is
 * refused here: a line this cannot read is a request like any other, and
 * the policy judges it when its turn comes.
 */
static ClientLine *
client_line_new(const gchar *line)
{
    ClientLine *self = g_new0(ClientLine, 1);
    g_autoptr(JsonNode) node = json_from_string(line, NULL);
    JsonObject *object;
    const gchar *method;

    self->line = g_strdup(line);
    self->id = clawt_mcp_relay_request_id(line);
    self->kind = LINE_REQUEST;

    if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
        return self;

    object = json_node_get_object(node);

    if (!json_object_has_member(object, "method")) {
        self->kind = LINE_ANSWER;
        return self;
    }

    method = json_object_get_string_member_with_default(object, "method", "");

    if (json_object_has_member(object, "id") &&
        !json_object_get_null_member(object, "id")) {
        self->handshake = g_strcmp0(method, "initialize") == 0;
        return self;
    }

    self->kind = LINE_NOTICE;
    self->handshake = g_strcmp0(method, "notifications/initialized") == 0;
    self->cancels = clawt_mcp_relay_cancelled_id(line);

    return self;
}

/*
 * A cancellation of something that has not gone to the server: neither of
 * the two is sent.  One that is with the policy, waiting perhaps for a
 * person, is marked, and dropped when it comes back whatever was decided.
 */
static gboolean
cancel_unsent(HttpBridge *bridge, const gchar *id)
{
    GList *link;

    for (link = bridge->judging; link != NULL; link = link->next) {
        ClientLine *one = link->data;

        if (one->id != NULL && g_str_equal(one->id, id)) {
            one->cancelled = TRUE;
            return TRUE;
        }
    }

    for (link = bridge->queue.head; link != NULL; link = link->next) {
        ClientLine *one = link->data;

        if (one->id != NULL && g_str_equal(one->id, id)) {
            g_queue_delete_link(&bridge->queue, link);
            client_line_free(one);
            return TRUE;
        }
    }

    return FALSE;
}

/* The client is gone: nothing it has queued is judged, or asked about. */
static void
refuse_queue(HttpBridge *bridge)
{
    ClientLine *item;

    while ((item = g_queue_pop_head(&bridge->queue)) != NULL) {
        g_autofree gchar *reply = clawt_mcp_relay_gone_reply(item->line);

        if (reply != NULL)
            write_line(bridge, reply);

        client_line_free(item);
    }
}

/* Judges one line and sends what is left of it.  Takes @item. */
static void
send_line(HttpBridge *bridge, ClientLine *item)
{
    g_autofree gchar *to_server = NULL;
    g_autofree gchar *to_client = NULL;
    gboolean counted = item->kind == LINE_REQUEST;
    gint64 began = g_get_monotonic_time();

    /*
     * Before the policy is asked: it may wait there for an approval, with
     * the loop turning, and the next line must not overtake a handshake.
     */
    if (item->handshake)
        bridge->handshake = TRUE;

    if (counted)
        bridge->requests++;

    /*
     * The same decision the stdio relay makes, gate included.  This loop
     * used to apply the permitted list and nothing else, so an action
     * rule on a connector reached over HTTP was never asked.
     */
    bridge->judging = g_list_prepend(bridge->judging, item);
    g_cancellable_push_current(bridge->gave_up);
    clawt_mcp_relay_policy_outbound(bridge->policy, item->line, &to_server,
                                    &to_client);
    g_cancellable_pop_current(bridge->gave_up);
    bridge->judging = g_list_remove(bridge->judging, item);

    /*
     * Let through too late.  The client has withdrawn it, and does not
     * read an answer to it; or it is not there to read one.
     */
    if (item->cancelled) {
        g_clear_pointer(&to_server, g_free);
        g_clear_pointer(&to_client, g_free);
    } else if (g_cancellable_is_cancelled(bridge->gave_up) ||
               (to_server != NULL &&
                clawt_mcp_relay_held_past_end(began, bridge->ended_at))) {
        g_clear_pointer(&to_server, g_free);
        g_free(to_client);
        to_client = clawt_mcp_relay_gone_reply(item->line);
        refuse_queue(bridge);
    }

    if (to_client != NULL)
        write_line(bridge, to_client);

    if (to_server != NULL) {
        /*
         * The client's handshake is kept, and starts without an old
         * session: it is what a forgotten one is opened again with.
         */
        if (item->handshake && item->kind == LINE_REQUEST) {
            g_free(bridge->initialize);
            bridge->initialize = g_strdup(to_server);
            g_clear_pointer(&bridge->session_id, g_free);
        }

        exchange_new(bridge, to_server, item->kind, 0, OWN_NONE,
                     item->handshake, counted, item->cancels);
    } else {
        if (item->handshake)
            bridge->handshake = FALSE;

        if (counted)
            bridge->requests--;
    }

    client_line_free(item);
}

/*
 * The next line that may go now, in the order they came.
 *
 * Nothing overtakes the handshake, whose answer carries the session every
 * later message belongs to.  Requests wait for a connection to be free; a
 * notification does not wait behind them, or a cancellation would arrive
 * after what it cancels.
 */
static ClientLine *
next_line(HttpBridge *bridge)
{
    GList *link;

    if (bridge->handshake || bridge->reopening)
        return NULL;

    for (link = bridge->queue.head; link != NULL; link = link->next) {
        ClientLine *one = link->data;

        /* A handshake waits for what came before it, and is waited for. */
        if (one->handshake && link != bridge->queue.head)
            return NULL;

        /*
         * Nor while another is with the policy, which may be waiting for a
         * person in a loop of its own: a second wait inside that one would
         * hold the first call back after it was approved.
         */
        if (one->kind == LINE_REQUEST &&
            (bridge->judging != NULL ||
             bridge->requests >= bridge->most_requests))
            continue;

        g_queue_delete_link(&bridge->queue, link);

        return one;
    }

    return NULL;
}

static void
pump(HttpBridge *bridge)
{
    ClientLine *item;

    while ((item = next_line(bridge)) != NULL)
        send_line(bridge, item);
}

/* Whatever the client still waits for has had long enough. */
static gboolean
on_client_gone_long(gpointer user_data)
{
    HttpBridge *bridge = user_data;
    GList *link;

    refuse_queue(bridge);

    /* Nor is a person's answer waited for: a yes would run nothing. */
    g_cancellable_cancel(bridge->gave_up);

    for (link = bridge->live; link != NULL; link = link->next) {
        Exchange *one = link->data;

        one->timed_out = TRUE;
        one->client_gone = TRUE;
        g_cancellable_cancel(one->cancellable);
    }

    maybe_finish(bridge);

    return G_SOURCE_REMOVE;
}

static void read_client(HttpBridge *bridge);

static void
on_client_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
    HttpBridge *bridge = user_data;
    g_autofree gchar *line = NULL;
    ClientLine *item;

    line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
                                                result, NULL, NULL);
    bridge->reading_now = FALSE;

    if (line == NULL) {
        if (bridge->eof)
            return;

        /* What it asked before it closed is still answered. */
        bridge->eof = TRUE;
        bridge->ended_at = MAX(g_get_monotonic_time(), 1);
        bridge->gone = g_timeout_source_new(bridge->gone_ms);
        g_source_set_callback(bridge->gone, on_client_gone_long, bridge,
                              NULL);
        g_source_attach(bridge->gone, bridge->context);
        drop_let_go(bridge);
        maybe_finish(bridge);
        return;
    }

    item = client_line_new(line);

    /* The next one is asked for first: this one may wait for a person. */
    read_client(bridge);

    if (item->kind == LINE_ANSWER) {
        /*
         * Never behind anything: the server is holding an answer open
         * until it has this.
         */
        send_line(bridge, item);
    } else if (item->cancels != NULL && cancel_unsent(bridge, item->cancels)) {
        client_line_free(item);
    } else {
        g_queue_push_tail(&bridge->queue, item);
        pump(bridge);
    }

    maybe_finish(bridge);
}

static void
read_client(HttpBridge *bridge)
{
    bridge->reading_now = TRUE;
    g_data_input_stream_read_line_async(bridge->in, G_PRIORITY_DEFAULT,
                                        bridge->reading, on_client_line,
                                        bridge);
}

/* ── Running it ──────────────────────────────────────────────────── */

gint
clawt_connector_bridge_run(ClawtConnectorPlan        *plan,
                           const ClawtMcpRelayPolicy *policy,
                           SoupSession               *session,
                           gboolean                   gated,
                           GInputStream              *in,
                           GOutputStream             *out)
{
    HttpBridge bridge = { 0 };
    g_autoptr(GDataInputStream) reader = NULL;
    g_autoptr(GMainContext) context = g_main_context_ref_thread_default();
    g_autoptr(GMainLoop) loop = g_main_loop_new(context, FALSE);
    g_autoptr(GCancellable) reading = g_cancellable_new();
    g_autoptr(GCancellable) gave_up = g_cancellable_new();
    ClientLine *item;
    GList *link;
    gint per_host = 0;

    reader = g_data_input_stream_new(in);
    g_buffered_input_stream_set_buffer_size(
        G_BUFFERED_INPUT_STREAM(reader), BRIDGE_BUFFER_BYTES);
    g_filter_input_stream_set_close_base_stream(
        G_FILTER_INPUT_STREAM(reader), FALSE);

    g_object_get(session, "max-conns-per-host", &per_host, NULL);

    bridge.session = session;
    bridge.plan = plan;
    bridge.policy = policy;
    bridge.context = context;
    bridge.loop = loop;
    bridge.out = out;
    bridge.gated = gated;
    bridge.in = reader;
    bridge.reading = reading;
    bridge.gave_up = gave_up;
    bridge.most_requests = (guint)MAX(per_host - 1, 1);
    bridge.connect_ms = plan->connect_timeout_ms > 0
        ? plan->connect_timeout_ms : CONNECT_TIMEOUT_MS;
    bridge.reply_ms = plan->reply_timeout_ms > 0
        ? plan->reply_timeout_ms : REPLY_TIMEOUT_MS;
    bridge.notice_ms = MIN(bridge.reply_ms, plan->notice_timeout_ms > 0
        ? plan->notice_timeout_ms : NOTICE_TIMEOUT_MS);
    bridge.gone_ms = plan->gone_timeout_ms > 0
        ? plan->gone_timeout_ms : CLIENT_GONE_MS;
    bridge.memory.limit = CLAWT_MCP_RESULT_HOLD_MAX;
    g_queue_init(&bridge.queue);
    g_queue_init(&bridge.parked);

    read_client(&bridge);
    g_main_loop_run(loop);

    /*
     * Nothing is left that would call back into this frame.  A client that
     * went while requests were out leaves them here: each ends when its
     * cancellation arrives.
     */
    bridge.eof = TRUE;

    while ((item = g_queue_pop_head(&bridge.queue)) != NULL)
        client_line_free(item);

    for (link = bridge.live; link != NULL; link = link->next) {
        Exchange *one = link->data;

        one->abandoned = TRUE;
        g_cancellable_cancel(one->cancellable);
    }

    g_cancellable_cancel(reading);

    while (bridge.live != NULL || bridge.reading_now)
        g_main_context_iteration(context, TRUE);

    /* The closes that were started and only have to be dispatched. */
    while (g_main_context_iteration(context, FALSE))
        ;

    if (bridge.gone != NULL) {
        g_source_destroy(bridge.gone);
        g_source_unref(bridge.gone);
    }

    g_free(bridge.session_id);
    g_free(bridge.old_session);
    g_free(bridge.initialize);

    return EXIT_SUCCESS;
}

gint
clawt_connector_bridge_run_stdio(ClawtConnectorPlan        *plan,
                                 const ClawtMcpRelayPolicy *policy)
{
    g_autoptr(GInputStream) stdin_stream = NULL;
    g_autoptr(GOutputStream) stdout_stream = NULL;
    g_autoptr(SoupSession) session = NULL;
    gboolean gated = FALSE;

    /* A client that has gone is an error from a write, not a signal. */
    (void)signal(SIGPIPE, SIG_IGN);

    /*
     * No timeout of libsoup's own: it has one, for the connection and for
     * every read alike, and those are not the same wait.  The bridge
     * bounds each itself.
     */
    session = clawt_http_session_new_with_options(
        "user-agent", USER_AGENT, "timeout", 0,
        "max-conns", BRIDGE_CONNECTIONS,
        "max-conns-per-host", BRIDGE_CONNECTIONS, NULL);

    /*
     * A gated box has no route but the egress gate, and the relay is in
     * the box.  Every request goes through it, set here rather than left
     * to HTTPS_PROXY: whether libsoup reads that depends on which GIO
     * proxy module the machine has, and NO_PROXY names 127.0.0.1 -- which
     * in this namespace is the box's own loopback, not the host's the
     * connector's URL means.  The gate then decides, as it does for
     * everything else the agent reaches.
     */
    {
        const gchar *gate = g_getenv(CLAWT_EGRESS_PROXY_ENV);

        if (gate != NULL && *gate != '\0') {
            g_autoptr(GProxyResolver) resolver =
                g_simple_proxy_resolver_new(gate, NULL);

            soup_session_set_proxy_resolver(session, resolver);
            gated = TRUE;
        }
    }

    stdin_stream = g_unix_input_stream_new(STDIN_FILENO, FALSE);
    stdout_stream = g_unix_output_stream_new(STDOUT_FILENO, FALSE);

    return clawt_connector_bridge_run(plan, policy, session, gated,
                                      stdin_stream, stdout_stream);
}
