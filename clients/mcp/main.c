/*
 * main.c - clawtilla-mcp-server: the fleet's tools, as an MCP server
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent runs an AI CLI, and the only way such a CLI can be given
 * tools is an --mcp-config naming a server to talk to.  clawtilla served
 * its orchestration tools over the agent's own link instead, as
 * mcp.request frames, which assumed something on the agent side would
 * relay them into the session.  Nothing did -- so an agent had a
 * mailbox, peers and a container it could not reach, and would tell you
 * so if asked.
 *
 * This is that server.  It speaks MCP over stdio to the CLI on one side
 * and clawtilla's IPC socket on the other, and is almost entirely a
 * pass-through: clawt_mcp_tools_call() already takes a JSON-RPC request
 * and returns a JSON-RPC response, so the tools have exactly one
 * implementation and this cannot drift from it.
 */

#include <clawtilla.h>

#include <gio/gio.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib/gstdio.h>

#include <stdlib.h>
#include <unistd.h>

/*
 * The MCP protocol version this speaks.
 *
 * Answered from here rather than echoed back from the client: echoing
 * agrees to whatever was asked for, including a version whose semantics
 * we do not implement.
 */
#define MCP_PROTOCOL_VERSION "2024-11-05"

static gchar    *opt_socket = NULL;
static gchar    *opt_agent = NULL;
static gchar    *opt_token_file = NULL;
static gchar    *opt_connector = NULL;

/*
 * The longest any tool call may take.  computer_exec's own ceiling is an
 * hour, counted from the command's start; before it can come an action
 * rule's ask (policy.ask_timeout_seconds, 600 by default) and a first-use
 * boot of the machine (up to fifteen minutes).  So two hours and a
 * margin.  This number was not enforced until the client's deadline
 * timer -- the bridge's context has only the reader on it -- and an
 * hour and a minute would now cut off an hour's command that followed an
 * ask or a boot.  An ask configured longer than the rest of the two hours
 * still ends here, as a tool error; the daemon then refuses it at its own
 * ask timeout, with nobody waiting.
 */
#define TOOL_RPC_TIMEOUT_SECONDS (2 * 3600 + 60)
static gboolean  opt_version = FALSE;
static gboolean  opt_license = FALSE;

static const GOptionEntry entries[] = {
    { "socket", 's', 0, G_OPTION_ARG_FILENAME, &opt_socket,
      "clawtilla daemon socket", "PATH" },
    { "agent", 'a', 0, G_OPTION_ARG_STRING, &opt_agent,
      "which agent these tools act as", "ID" },
    { "token-file", 't', 0, G_OPTION_ARG_FILENAME, &opt_token_file,
      "file holding that agent's link token", "PATH" },
    { "connector", 0, 0, G_OPTION_ARG_STRING, &opt_connector,
      "a rehearsal's copy only: be this connector, through the daemon",
      "NAME" },
    { "version", 0, 0, G_OPTION_ARG_NONE, &opt_version,
      "print the version and exit", NULL },
    { "license", 0, 0, G_OPTION_ARG_NONE, &opt_license,
      "print licensing information and exit", NULL },
    { NULL, 0, 0, 0, NULL, NULL, NULL }
};

static const gchar usage_text[] =
"clawtilla-mcp-server -- clawtilla's orchestration tools, over MCP\n"
"\n"
"Speaks MCP on stdin and stdout, and answers by asking the clawtilla\n"
"daemon.  Not meant to be run by hand: an agent's AI CLI starts it,\n"
"from the .mcp.json clawtilla writes into the agent's workspace.\n"
"\n"
"Examples:\n"
"  # What an agent's .mcp.json amounts to\n"
"  clawtilla-mcp-server --agent researcher \\\n"
"      --socket ~/.clawtilla/daemon.sock \\\n"
"      --token-file ~/.clawtilla/agents/researcher/token\n"
"\n"
"  # Check the tools an agent is offered, by hand\n"
"  echo '{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}' \\\n"
"      | clawtilla-mcp-server --agent researcher\n"
"\n"
"  # A rehearsal's copy reaching its live agent's connector (VENTURE\n"
"  # #148): every line goes to the daemon, which runs the real relay\n"
"  # outside the copy's sandbox and stubs every write\n"
"  clawtilla-mcp-server --agent rh1a2b3c4d-chief --connector github \\\n"
"      --token-file ~/.clawtilla/agents/rh1a2b3c4d-chief/token\n";

/* ── Writing a reply ─────────────────────────────────────────────── */

/*
 * One JSON object per line, flushed immediately.
 *
 * MCP stdio framing is newline-delimited JSON.  The flush matters: the
 * CLI on the other end is waiting on this response before it does
 * anything else, so a buffered reply is a hang rather than a delay.
 */
static gboolean
write_line(GOutputStream *out, JsonNode *node)
{
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autofree gchar *text = NULL;
    g_autoptr(GError) error = NULL;
    gsize written = 0;

    json_generator_set_root(generator, node);
    text = json_generator_to_data(generator, NULL);

    if (text == NULL)
        return TRUE;

    if (!g_output_stream_write_all(out, text, strlen(text), &written, NULL,
                                   &error) ||
        !g_output_stream_write_all(out, "\n", 1, &written, NULL, &error)) {
        g_printerr("clawtilla-mcp-server: could not write a reply: %s\n",
                   error != NULL ? error->message : "unknown");
        return FALSE;
    }

    g_output_stream_flush(out, NULL, NULL);
    return TRUE;
}

static JsonNode *
make_error(JsonNode *id, gint code, const gchar *message)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");

    json_builder_set_member_name(builder, "id");

    if (id != NULL)
        json_builder_add_value(builder, json_node_ref(id));
    else
        json_builder_add_null_value(builder);

    json_builder_set_member_name(builder, "error");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "code");
    json_builder_add_int_value(builder, code);
    json_builder_set_member_name(builder, "message");
    json_builder_add_string_value(builder, message);
    json_builder_end_object(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/*
 * The handshake, answered here rather than forwarded.
 *
 * initialize is transport boilerplate: it says who both ends are and
 * what they can do.  The daemon has no opinion about it, and making it
 * grow one would be a second place for the protocol version to be
 * wrong.
 */
static JsonNode *
make_initialize_result(JsonNode *id)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");
    json_builder_set_member_name(builder, "id");

    if (id != NULL)
        json_builder_add_value(builder, json_node_ref(id));
    else
        json_builder_add_null_value(builder);

    json_builder_set_member_name(builder, "result");
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "protocolVersion");
    json_builder_add_string_value(builder, MCP_PROTOCOL_VERSION);

    json_builder_set_member_name(builder, "capabilities");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "tools");
    json_builder_begin_object(builder);
    json_builder_end_object(builder);
    json_builder_end_object(builder);

    json_builder_set_member_name(builder, "serverInfo");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, "clawtilla");
    json_builder_set_member_name(builder, "version");
    json_builder_add_string_value(builder, CLAWT_VERSION_STRING);
    json_builder_end_object(builder);

    json_builder_end_object(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/* ── Asking the daemon ───────────────────────────────────────────── */

typedef struct {
    ClawtClient      *client;
    GDataInputStream *in;
    GOutputStream    *out;
    GMainLoop        *loop;
    GPtrArray        *calls;    /* Call, not owned: every one in flight */
    gboolean          eof;      /* the CLI has closed our stdin */
    gint              status;
    gchar       *agent;
    gchar       *token;
    const gchar *room;   /* which conversation, from the environment */
    const gchar *channel; /* which of the agent's channels it is on */
    const gchar *peer;    /* and who it is with */
    const gchar *connector; /* --connector: a rehearsal's connector shim */
    gchar       *session;   /* this process's own relay, in the daemon */
} Bridge;

/*
 * One request sent to the daemon and not answered yet.
 *
 * Many at once, never one at a time: a call may wait on a person for the
 * whole of policy.ask_timeout_seconds or run a command for an hour, and
 * a CLI that made three calls together, or pings meanwhile, was left
 * without the other answers until that one was in.
 */
typedef struct {
    Bridge       *bridge;
    JsonNode     *id;          /* owned; NULL for a notification */
    gchar        *id_text;     /* the id as JSON, to match a cancel */
    const gchar  *missing;     /* what to say when "response" is absent */
    GCancellable *cancellable;
} Call;

static void
call_free(Call *call)
{
    g_clear_pointer(&call->id, json_node_unref);
    g_free(call->id_text);
    g_object_unref(call->cancellable);
    g_free(call);
}

/* Writes an answer; a CLI that is not there to read it ends the server. */
static void
bridge_answer(Bridge *bridge, JsonNode *node)
{
    if (write_line(bridge->out, node))
        return;

    bridge->status = EXIT_FAILURE;
    g_main_loop_quit(bridge->loop);
}

/* bridge_answer() for a node made for the purpose.  Takes @node. */
static void
bridge_answer_take(Bridge *bridge, JsonNode *node)
{
    bridge_answer(bridge, node);
    json_node_unref(node);
}

static void
on_call_answered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Call *call = user_data;
    Bridge *bridge = call->bridge;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *response = NULL;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);
    g_ptr_array_remove_fast(bridge->calls, call);

    /*
     * A cancelled call gets no answer, which is what the protocol asks.
     * One that failed is a JSON-RPC error rather than the end of this
     * server: the CLI has a whole conversation in flight, and a daemon
     * that was restarted should cost one tool call, not the session.
     */
    if (call->id != NULL && !g_cancellable_is_cancelled(call->cancellable)) {
        if (reply == NULL)
            bridge_answer_take(bridge, make_error(
                call->id, -32000,
                error != NULL ? error->message : "the daemon did not answer"));
        else if (!JSON_NODE_HOLDS_OBJECT(reply))
            bridge_answer_take(bridge, make_error(
                call->id, -32000, "the daemon sent a malformed reply"));
        else {
            response = json_object_get_member(json_node_get_object(reply),
                                              "response");

            if (response == NULL || JSON_NODE_HOLDS_NULL(response))
                bridge_answer_take(bridge, make_error(call->id, -32000,
                                                      call->missing));
            else
                bridge_answer(bridge, response);
        }
    }

    call_free(call);

    /* The CLI has gone and everything it asked for is answered. */
    if (bridge->eof && bridge->calls->len == 0)
        g_main_loop_quit(bridge->loop);
}

/*
 * Sends one request to the daemon.  @payload is taken.
 *
 * Two hours (TOOL_RPC_TIMEOUT_SECONDS), not the client's default two
 * minutes: a tool call may be a research run, a command the agent gave
 * an hour to, or a call an action rule holds until a person answers.
 * Giving up first reports a timeout for work that is about to succeed --
 * or that the daemon then does with nobody listening.
 */
static void
bridge_send(Bridge *bridge, const gchar *kind, JsonNode *payload,
            JsonNode *id, const gchar *missing)
{
    Call *call = g_new0(Call, 1);

    call->bridge = bridge;
    call->id = id != NULL ? json_node_copy(id) : NULL;
    call->id_text = id != NULL ? json_to_string(id, FALSE) : NULL;
    call->missing = missing;
    call->cancellable = g_cancellable_new();
    g_ptr_array_add(bridge->calls, call);

    clawt_client_request_async_full(bridge->client, kind, payload,
                                    TOOL_RPC_TIMEOUT_SECONDS,
                                    call->cancellable, on_call_answered, call);
}

/*
 * notifications/cancelled: the CLI no longer wants the answer to one
 * request.  The daemon is not told -- it has no way to take a call back,
 * so a command already running runs to its end -- but nothing is written
 * for a request the CLI has forgotten.
 */
static void
bridge_cancel(Bridge *bridge, JsonObject *notice)
{
    JsonNode *params = json_object_get_member(notice, "params");
    JsonNode *id = params != NULL && JSON_NODE_HOLDS_OBJECT(params)
        ? json_object_get_member(json_node_get_object(params), "requestId")
        : NULL;
    g_autofree gchar *text = id != NULL ? json_to_string(id, FALSE) : NULL;
    guint i;

    for (i = 0; text != NULL && i < bridge->calls->len; i++) {
        Call *call = g_ptr_array_index(bridge->calls, i);

        if (g_strcmp0(call->id_text, text) == 0) {
            g_cancellable_cancel(call->cancellable);
            return;
        }
    }
}

/*
 * A rehearsal's connector shim (VENTURE #148): one MCP message, sent
 * whole to the daemon, which hands it to a relay of its own running
 * outside this sandbox.  Everything is forwarded, the handshake
 * included, so the server the copy talks to is the real one; the relay
 * stubs every write before the server can see it.  A notification has
 * no answer and the daemon sends none.
 */
static void
forward_connector(Bridge *bridge, JsonNode *message, JsonNode *id)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder, bridge->agent);
    json_builder_set_member_name(builder, "connector");
    json_builder_add_string_value(builder, bridge->connector);
    json_builder_set_member_name(builder, "session");
    json_builder_add_string_value(builder, bridge->session);
    if (bridge->room != NULL) {
        json_builder_set_member_name(builder, "room");
        json_builder_add_string_value(builder, bridge->room);
    }
    if (bridge->token != NULL) {
        json_builder_set_member_name(builder, "token");
        json_builder_add_string_value(builder, bridge->token);
    }
    json_builder_set_member_name(builder, "message");
    json_builder_add_value(builder, json_node_ref(message));
    json_builder_end_object(builder);

    bridge_send(bridge, "rehearsal.connector", json_builder_get_root(builder),
                id, "the connector sent no response");
}

/*
 * Forwards one request; its answer is written when it comes.
 *
 * The request goes across whole and the response comes back whole:
 * clawt_mcp_tools_call() speaks JSON-RPC at both ends, so the tools have
 * one implementation and this cannot drift from it.
 */
static void
forward(Bridge *bridge, JsonNode *request, JsonNode *id)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder, bridge->agent);

    /*
     * Which of the agent's conversations this call belongs to.
     *
     * An agent runs a turn per room and this server is named once per
     * *workspace*, so the connection cannot say on its own -- and the
     * daemon was left resolving an agent's hop depth, its turn origin
     * and the task new work is parented on by folding across every turn
     * it had running.
     *
     * libreclaw puts it in the environment of the CLI that spawns this,
     * one room per session, refreshed before each turn.  Absent means an
     * older runtime or a path that does not set it, and the daemon falls
     * back to the fold: this is the answer when there is one, never a
     * guess dressed as one.
     */
    if (bridge->room != NULL) {
        json_builder_set_member_name(builder, "room");
        json_builder_add_string_value(builder, bridge->room);
    }

    /*
     * And which channel that room is on and whose conversation it is,
     * when the runtime says (libreclaw 0.30.4).  A room on the agent's
     * Matrix channel is not one the daemon has, and these are what let
     * it start a turn there later -- to hand back an answer to something
     * asked from that conversation.
     */
    if (bridge->room != NULL && bridge->channel != NULL) {
        json_builder_set_member_name(builder, "channel");
        json_builder_add_string_value(builder, bridge->channel);

        if (bridge->peer != NULL) {
            json_builder_set_member_name(builder, "peer");
            json_builder_add_string_value(builder, bridge->peer);
        }
    }

    if (bridge->token != NULL) {
        json_builder_set_member_name(builder, "token");
        json_builder_add_string_value(builder, bridge->token);
    }

    json_builder_set_member_name(builder, "request");
    json_builder_add_value(builder, json_node_ref(request));
    json_builder_end_object(builder);

    bridge_send(bridge, "tool.rpc", json_builder_get_root(builder), id,
                "the daemon sent no response");
}

/* ── The loop ────────────────────────────────────────────────────── */

/* A result with one member: an empty array, or nothing when @member is NULL. */
static JsonNode *
make_empty_result(JsonNode *id, const gchar *member)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");
    json_builder_set_member_name(builder, "id");
    json_builder_add_value(builder, json_node_ref(id));
    json_builder_set_member_name(builder, "result");
    json_builder_begin_object(builder);
    if (member != NULL) {
        json_builder_set_member_name(builder, member);
        json_builder_begin_array(builder);
        json_builder_end_array(builder);
    }
    json_builder_end_object(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/*
 * What the daemon does not implement, answered here.
 *
 * Clients ask for the lists as a matter of course, and an error for one
 * reads as a broken server rather than one with nothing in it.  Each list
 * has its own member -- a templates list answered with "resources" does
 * not decode -- and the methods that fetch one thing have no empty
 * answer at all, so they are errors.
 */
static JsonNode *
make_unserved(JsonNode *id, const gchar *method)
{
    if (g_strcmp0(method, "resources/list") == 0)
        return make_empty_result(id, "resources");
    if (g_strcmp0(method, "resources/templates/list") == 0)
        return make_empty_result(id, "resourceTemplates");
    if (g_strcmp0(method, "prompts/list") == 0)
        return make_empty_result(id, "prompts");
    if (g_strcmp0(method, "resources/read") == 0)
        return make_error(id, -32002, "Resource not found: this server has "
                                      "no resources");
    if (g_strcmp0(method, "prompts/get") == 0)
        return make_error(id, -32602, "Unknown prompt: this server has no "
                                      "prompts");

    return make_error(id, -32601, "Method not found");
}

static void
handle_line(Bridge *bridge, const gchar *line)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GError) error = NULL;
    JsonNode *root;
    JsonObject *request;
    JsonNode *id = NULL;
    const gchar *method;

    if (!json_parser_load_from_data(parser, line, -1, &error)) {
        bridge_answer_take(bridge, make_error(NULL, -32700, "Parse error"));
        return;
    }

    root = json_parser_get_root(parser);

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        bridge_answer_take(bridge, make_error(NULL, -32600,
                                              "Invalid request"));
        return;
    }

    request = json_node_get_object(root);

    if (json_object_has_member(request, "id"))
        id = json_object_get_member(request, "id");

    method = json_object_get_string_member_with_default(
        request, "method", NULL);

    if (id == NULL && g_strcmp0(method, "notifications/cancelled") == 0)
        bridge_cancel(bridge, request);

    /* A rehearsal's connector shim: everything goes to the daemon. */
    if (bridge->connector != NULL) {
        forward_connector(bridge, root, id);
        return;
    }

    if (method == NULL) {
        bridge_answer_take(bridge, make_error(id, -32600, "Invalid request"));
        return;
    }

    /*
     * A notification has no id and takes no reply.  Answering one is a
     * protocol error, and some clients treat the stray response as the
     * answer to whatever they ask next.
     */
    if (id == NULL)
        return;

    if (g_strcmp0(method, "initialize") == 0)
        bridge_answer_take(bridge, make_initialize_result(id));
    else if (g_strcmp0(method, "ping") == 0)
        bridge_answer_take(bridge, make_empty_result(id, NULL));
    else if (g_strcmp0(method, "tools/list") == 0 ||
             g_strcmp0(method, "tools/call") == 0)
        forward(bridge, root, id);
    else
        bridge_answer_take(bridge, make_unserved(id, method));
}

static void
on_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Bridge *bridge = user_data;
    g_autofree gchar *line = NULL;
    g_autoptr(GError) error = NULL;
    gsize length = 0;

    line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
                                                result, &length, &error);

    if (line == NULL) {
        if (error != NULL) {
            g_printerr("clawtilla-mcp-server: read failed: %s\n",
                       error->message);
            bridge->status = EXIT_FAILURE;
        }

        /* Clean end of stdin: the CLI finished.  What it asked is answered. */
        bridge->eof = TRUE;
        if (error != NULL || bridge->calls->len == 0)
            g_main_loop_quit(bridge->loop);
        return;
    }

    /* Re-armed before the line is handled, which may answer it at once. */
    g_data_input_stream_read_line_async(bridge->in, G_PRIORITY_DEFAULT, NULL,
                                        on_line, bridge);

    if (length > 0)
        handle_line(bridge, line);
}

int
main(int argc, char *argv[])
{
    g_autoptr(GOptionContext) context = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GDataInputStream) in = NULL;
    g_autoptr(GOutputStream) out = NULL;
    g_autoptr(GInputStream) raw_in = NULL;
    g_autoptr(GMainLoop) loop = NULL;
    g_autoptr(GPtrArray) calls = NULL;
    Bridge bridge = { 0 };

    context = g_option_context_new("- clawtilla's tools over MCP");
    g_option_context_add_main_entries(context, entries, NULL);
    g_option_context_set_description(context, usage_text);

    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("clawtilla-mcp-server: %s\n", error->message);
        return EXIT_FAILURE;
    }

    if (opt_version) {
        g_print("clawtilla-mcp-server %s\n", CLAWT_VERSION_STRING);
        return EXIT_SUCCESS;
    }

    if (opt_license) {
        g_print("clawtilla is free software under the GNU Affero General "
                "Public License,\nversion 3 or later. See the LICENSE "
                "file.\n");
        return EXIT_SUCCESS;
    }

    if (opt_agent == NULL) {
        g_printerr("clawtilla-mcp-server: --agent is required\n");
        g_printerr("%s", usage_text);
        return EXIT_FAILURE;
    }

    /*
     * The token is read once, at start.  It does not change while the
     * daemon is up -- it is written when the agent's files are first
     * rendered and left alone -- and re-reading it per call would put a
     * file read in the path of every tool the agent uses.
     */
    if (opt_token_file != NULL) {
        g_autofree gchar *expanded = clawt_expand_path(opt_token_file);

        if (!g_file_get_contents(expanded, &bridge.token, NULL, &error)) {
            g_printerr("clawtilla-mcp-server: could not read %s: %s\n",
                       expanded, error->message);
            return EXIT_FAILURE;
        }

        g_strstrip(bridge.token);
    }

    client = clawt_client_new(opt_socket);

    if (!clawt_client_connect(client, &error)) {
        g_printerr("clawtilla-mcp-server: could not reach the daemon%s%s: "
                   "%s\n",
                   opt_socket != NULL ? " at " : "",
                   opt_socket != NULL ? opt_socket : "",
                   error->message);
        return EXIT_FAILURE;
    }

    bridge.client = client;
    bridge.agent = opt_agent;
    bridge.connector = opt_connector;
    bridge.session = g_uuid_string_random();

    /*
     * Read once, not per call: this process serves one CLI, that CLI is
     * one libreclaw session, and a session is one room.  Read per call it
     * would still be the same string, and a getenv() in the hot path
     * would suggest it might not be.
     *
     * Empty is the same as absent -- an environment variable set to
     * nothing is how a shell wrapper clears one, and a room named "" is
     * a room nothing was ever delivered into.
     */
    bridge.room = g_getenv("CLAWTILLA_ROOM_ID");

    if (bridge.room != NULL && *bridge.room == '\0')
        bridge.room = NULL;

    bridge.channel = g_getenv("CLAWTILLA_CHANNEL_ID");
    bridge.peer = g_getenv("CLAWTILLA_SESSION_PEER");

    if (bridge.channel != NULL && *bridge.channel == '\0')
        bridge.channel = NULL;
    if (bridge.peer != NULL && *bridge.peer == '\0')
        bridge.peer = NULL;

    raw_in = g_unix_input_stream_new(STDIN_FILENO, FALSE);
    in = g_data_input_stream_new(raw_in);
    g_data_input_stream_set_newline_type(in, G_DATA_STREAM_NEWLINE_TYPE_ANY);
    out = g_unix_output_stream_new(STDOUT_FILENO, FALSE);

    loop = g_main_loop_new(NULL, FALSE);
    calls = g_ptr_array_new();
    bridge.in = in;
    bridge.out = out;
    bridge.loop = loop;
    bridge.calls = calls;
    bridge.status = EXIT_SUCCESS;

    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, on_line,
                                        &bridge);
    g_main_loop_run(loop);

    g_free(bridge.token);
    g_free(bridge.session);

    return bridge.status;
}
