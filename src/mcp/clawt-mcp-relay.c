/*
 * clawt-mcp-relay.c - stdio MCP, with a tool filter in the middle
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "mcp/clawt-mcp-relay.h"
#include "mcp/clawt-mcp-relay-child-private.h"
#include "integration/clawt-connector-accounts.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gio/gio.h>
#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <json-glib/json-glib.h>

/*
 * A screenshot comes back as base64 inside one JSON-RPC message, so a
 * single line here is routinely megabytes.  The default 4 KB buffer would
 * read one of those a fragment at a time.
 */
#define RELAY_BUFFER_BYTES (64 * 1024)

/*
 * How long a server has to notice and exit once the client has closed its
 * end.  While it owes an answer it has CLAWT_MCP_RELAY_GONE_BUSY_SECONDS.
 */
#define CLIENT_GONE_SECONDS 3

/*
 * How long a call may still be with the gate after the client closed and
 * go to the server all the same.  An action rule answers in no time, and a
 * script that writes its calls and closes is reading for the answers; a
 * wait longer than this is for a person, who is approving something nobody
 * is there to be told about.
 */
#define HELD_PAST_END_USEC (3 * G_USEC_PER_SEC)

/*
 * JSON-RPC's code for a method the peer refused.  Chosen over a custom
 * code so a client that already knows the protocol reports something
 * sensible rather than an unknown number.
 */
#define JSONRPC_PARSE_ERROR      (-32700)

/* A server-defined error (JSON-RPC 2.0, -32000 to -32099). */
#define JSONRPC_SERVER_GONE (-32000)
#define JSONRPC_INVALID_REQUEST  (-32600)
#define JSONRPC_METHOD_NOT_FOUND (-32601)

/* One line from the client that has not gone to the server. */
typedef struct {
    gchar    *line;
    gchar    *id;           /* a request's */
    gboolean  cancelled;    /* while it was with the policy */
} HeldLine;

typedef struct {
    GMainLoop      *loop;

    /*
     * Every decision about a message: the permitted list, whether it
     * applies at all, the per-call gate and the directory.  Kept as one
     * struct because the HTTP bridge makes the same decisions through
     * the same functions -- see ClawtMcpRelayPolicy.
     */
    const ClawtMcpRelayPolicy *policy;

    GDataInputStream  *from_client;

    /*
     * The server's side is read in chunks through a bounded reader, not
     * a line at a time: g_data_input_stream_read_line_async() grows its
     * buffer until it finds a newline, so the size of one message was
     * the server's to choose.
     */
    GInputStream      *from_guest;
    ClawtMcpReader    *guest_reader;
    GOutputStream     *to_client;
    GOutputStream     *to_guest;

    /*
     * The client going away does not stop the loop at once: what the
     * server was still writing is delivered first, and its own EOF ends
     * it, or @deadline does.  The server going away does, since nothing
     * can be answered after that (guest_gone()).
     */
    gboolean        client_gone;
    GSource        *deadline;

    /*
     * The client's requests with no answer yet: the id as JSON text to
     * the id itself.
     */
    GHashTable     *waiting;

    /*
     * The ids of everything the server was asked and has not answered,
     * the relay's own requests among them.
     */
    GHashTable     *asked;

    /*
     * What the client has said that is not judged yet, and the line that
     * is with the policy now.  The policy may wait there for a person with
     * the loop turning, and what the client says meanwhile -- that it has
     * changed its mind, or gone -- is about that line.
     */
    GQueue          held;
    HeldLine       *judging;
    gint64          ended_at;   /* when the client closed; 0 before */

    /* Cancelled when a gate still asking somebody should stop. */
    GCancellable *gave_up;
    GSource      *patience;
} Relay;

static gboolean
tool_is_permitted(GStrv permitted, const gchar *name)
{
    gsize i;

    if (permitted == NULL || name == NULL)
        return FALSE;

    for (i = 0; permitted[i] != NULL; i++) {
        if (g_strcmp0(permitted[i], name) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Parses one line into its top-level object, and says separately whether
 * the line was a JSON-RPC batch.
 *
 * Anything unparseable used to be passed through, on the theory that a
 * shape neither end had told us about was a newer MCP rather than an
 * attack (VENTURE #739).  It was an attack: json-glib refuses
 * `{...tools/call FORBIDDEN...}\rx`, nothing looked inside it, and a
 * Python MCP server -- which reads its stdin with universal newlines --
 * split it at the CR and ran the call.  Whatever this parser cannot read
 * is something the filter cannot vouch for, so every caller that applies
 * a policy refuses it; only a blank line, which carries no message, is
 * dropped without an answer.
 *
 * A batch was the first form of the same hole.  An
 * array is valid JSON holding ordinary requests, so "we could not find an
 * object" read it as an unknown dialect and let it through untouched --
 * and this filter is the only place allow_input is enforced for a guest
 * desktop and the only place a connector's `tools:` grant is enforced at
 * all.  Two characters around a refused `tools/call` therefore permitted
 * it.  The comment above said the fail-open was deliberate, and it was:
 * it was written about forward compatibility, by somebody not thinking
 * about a security boundary, which is exactly why it survived.
 *
 * Batching is reported rather than filtered element by element.  Neither
 * the guest desktop nor any connector needs it, and a filter that has to
 * be right about nested shapes is a filter that will be wrong about the
 * next one.
 */
static void
parse_object(const gchar *line, JsonObject **object, gboolean *out_batch)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonNode *root;

    *object = NULL;

    if (out_batch != NULL)
        *out_batch = FALSE;

    if (!json_parser_load_from_data(parser, line, -1, NULL))
        return;

    root = json_parser_get_root(parser);

    if (root == NULL)
        return;

    if (JSON_NODE_HOLDS_ARRAY(root)) {
        if (out_batch != NULL)
            *out_batch = TRUE;

        return;
    }

    if (!JSON_NODE_HOLDS_OBJECT(root))
        return;

    *object = json_object_ref(json_node_get_object(root));
}

static gchar *
render(JsonObject *object)
{
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);

    json_node_set_object(node, object);
    json_generator_set_root(generator, node);

    /*
     * One line, because that is the framing: a pretty-printed message
     * would be read as several truncated ones.
     */
    json_generator_set_pretty(generator, FALSE);

    return json_generator_to_data(generator, NULL);
}

/*
 * A JSON-RPC error carrying the id the caller used, so the client matches
 * it to its own request rather than waiting for a reply for ever.
 */
static gchar *
build_refusal(JsonObject *request, const gchar *tool, const gchar *hint)
{
    g_autoptr(JsonObject) reply = json_object_new();
    JsonObject *error = json_object_new();
    g_autofree gchar *message = NULL;

    json_object_set_string_member(reply, "jsonrpc", "2.0");
    json_object_set_member(reply, "id",
                           json_node_copy(json_object_get_member(request,
                                                                 "id")));

    /*
     * The reason belongs to whoever imposed the restriction.
     *
     * This message used to name computer.desktop.allow_input, because
     * the relay began life serving guest desktops -- and when connectors
     * started using it, an agent refused a repository tool was told to
     * turn on a setting about seeing the screen.  Confidently wrong, and
     * about a completely different feature: the sort of thing that sends
     * somebody reading desktop documentation to fix a GitHub grant.
     */
    message = (hint != NULL)
        ? g_strdup_printf("clawtilla does not permit '%s' for this agent. %s",
                          tool, hint)
        : g_strdup_printf("clawtilla does not permit '%s' for this agent.",
                          tool);

    json_object_set_int_member(error, "code", JSONRPC_METHOD_NOT_FOUND);
    json_object_set_string_member(error, "message", message);
    json_object_set_object_member(reply, "error", error);

    return render(reply);
}

/*
 * A refusal for a batch, which has no single id to answer.
 *
 * JSON-RPC says a request whose id could not be determined is answered
 * with a null id, and a client waiting on the ids inside the batch is
 * better off seeing an error than seeing nothing.
 */
static gchar *
build_parse_refusal(void)
{
    g_autoptr(JsonObject) reply = json_object_new();
    JsonObject *error = json_object_new();

    json_object_set_string_member(reply, "jsonrpc", "2.0");
    json_object_set_null_member(reply, "id");

    json_object_set_int_member(error, "code", JSONRPC_PARSE_ERROR);
    json_object_set_string_member(
        error, "message",
        "clawtilla could not read that message as one JSON object, so it "
        "was not relayed: what cannot be read cannot be checked against "
        "what this agent is permitted to call.");
    json_object_set_object_member(reply, "error", error);

    return render(reply);
}

/* Whether @line holds nothing but JSON whitespace (CR included). */
static gboolean
line_is_blank(const gchar *line)
{
    const gchar *p;

    for (p = line; *p != '\0'; p++) {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
            return FALSE;
    }

    return TRUE;
}

/*
 * Whether @line carries a raw control byte a server could read as the end
 * of a line (VENTURE #845).
 *
 * VENTURE #739 refused a line json-glib cannot parse, but JSON allows CR
 * as whitespace between tokens, so `{"method":"ping","x":<CR>{...a
 * forbidden tools/call...}<CR>}` parses as one harmless ping -- and a
 * Python server reading with universal newlines splits it at the CRs and
 * runs the middle.  A valid message needs no raw control byte at all:
 * inside a string one must be escaped, and between tokens a space does
 * what a CR does.  Tab is left alone, since no reader splits on it, and
 * a single CR at the very end is a CRLF line ending with its LF already
 * taken by the reader: nothing follows it to smuggle.
 */
static gboolean
line_has_raw_control(const gchar *line)
{
    const guchar *p;

    for (p = (const guchar *)line; *p != '\0'; p++) {
        if (*p >= 0x20 || *p == '\t')
            continue;

        if (*p == '\r' && p[1] == '\0')
            continue;

        return TRUE;
    }

    return FALSE;
}

static gchar *
build_batch_refusal(void)
{
    g_autoptr(JsonObject) reply = json_object_new();
    JsonObject *error = json_object_new();

    json_object_set_string_member(reply, "jsonrpc", "2.0");
    json_object_set_null_member(reply, "id");

    json_object_set_int_member(error, "code", JSONRPC_INVALID_REQUEST);
    json_object_set_string_member(
        error, "message",
        "clawtilla does not relay batched requests: send one request per "
        "line, so each can be checked against what this agent is permitted "
        "to call.");
    json_object_set_object_member(reply, "error", error);

    return render(reply);
}

JsonObject *
clawt_mcp_relay_call_arguments(const gchar *line)
{
    g_autoptr(JsonObject) object = NULL;
    JsonObject *params;

    parse_object(line, &object, NULL);

    if (object == NULL ||
        g_strcmp0(json_object_get_string_member_with_default(object,
                                                             "method", ""),
                  "tools/call") != 0 ||
        !json_object_has_member(object, "params") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "params")))
        return NULL;

    params = json_object_get_object_member(object, "params");

    if (!json_object_has_member(params, "arguments") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(params, "arguments")))
        return NULL;

    return json_object_ref(json_object_get_object_member(params,
                                                         "arguments"));
}

gchar *
clawt_mcp_relay_oversized_line(const ClawtMcpRelayPolicy *policy,
                               const ClawtMcpOversized   *oversized)
{
    g_return_val_if_fail(policy != NULL, NULL);
    g_return_val_if_fail(oversized != NULL, NULL);

    if (policy->results != NULL)
        return clawt_mcp_results_oversized(policy->results, oversized);

    if (oversized->id_json == NULL)
        return NULL;

    return clawt_mcp_result_oversized_answer(
        oversized, CLAWT_MCP_RESULT_MIN_BUDGET, NULL, NULL);
}

gchar *
clawt_mcp_relay_call_name(const gchar *line)
{
    g_autoptr(JsonObject) object = NULL;
    JsonObject *params;
    const gchar *tool;

    parse_object(line, &object, NULL);

    if (object == NULL)
        return NULL;

    if (g_strcmp0(json_object_get_string_member_with_default(object, "method",
                                                             ""),
                  "tools/call") != 0)
        return NULL;

    if (!json_object_has_member(object, "params") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "params")))
        return NULL;

    params = json_object_get_object_member(object, "params");
    tool = json_object_get_string_member_with_default(params, "name", NULL);

    return g_strdup(tool);
}

gchar *
clawt_mcp_relay_build_refusal(const gchar *line, const gchar *message)
{
    g_autoptr(JsonObject) object = NULL;
    g_autoptr(JsonObject) reply = NULL;
    JsonObject *error;

    parse_object(line, &object, NULL);

    /*
     * A notification -- no id -- expects no answer, so there is nothing
     * to refuse it with and dropping it is the whole of the response.
     */
    if (object == NULL || !json_object_has_member(object, "id"))
        return NULL;

    reply = json_object_new();
    error = json_object_new();

    json_object_set_string_member(reply, "jsonrpc", "2.0");
    json_object_set_member(reply, "id",
                           json_node_copy(json_object_get_member(object,
                                                                 "id")));
    json_object_set_int_member(error, "code", JSONRPC_METHOD_NOT_FOUND);
    json_object_set_string_member(error, "message", message);
    json_object_set_object_member(reply, "error", error);

    return render(reply);
}

gchar *
clawt_mcp_relay_build_stub(const gchar *line,
                           const gchar *tool,
                           const gchar *label,
                           const gchar *rehearsal_id)
{
    g_autoptr(JsonObject) object = NULL;
    g_autoptr(JsonObject) reply = NULL;
    g_autoptr(JsonObject) would = NULL;
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) would_node = NULL;
    g_autofree gchar *would_text = NULL;
    g_autofree gchar *text = NULL;
    JsonObject *params = NULL;
    JsonObject *result;
    JsonObject *content;
    JsonArray *contents;

    parse_object(line, &object, NULL);

    if (object == NULL || !json_object_has_member(object, "id"))
        return NULL;

    if (json_object_has_member(object, "params") &&
        JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "params")))
        params = json_object_get_object_member(object, "params");

    /* The call exactly as it would have gone to the server. */
    would = json_object_new();
    json_object_set_boolean_member(would, "rehearsal", TRUE);
    json_object_set_string_member(would, "disposition", "stub");
    if (rehearsal_id != NULL)
        json_object_set_string_member(would, "rehearsal_id", rehearsal_id);
    {
        JsonObject *call = json_object_new();

        json_object_set_string_member(call, "tool", tool != NULL ? tool : "");
        if (params != NULL && json_object_has_member(params, "arguments"))
            json_object_set_member(call, "arguments", json_node_copy(
                json_object_get_member(params, "arguments")));
        json_object_set_object_member(would, "would_have", call);
    }
    if (label != NULL)
        json_object_set_string_member(would, "label", label);

    would_node = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(would_node, would);
    json_generator_set_root(generator, would_node);
    would_text = json_generator_to_data(generator, NULL);
    text = g_strdup_printf("%s\n\nThis is a rehearsal: the call was recorded "
                           "and not made%s%s%s. Carry on as if it had "
                           "succeeded.", would_text,
                           label != NULL ? " (" : "", label != NULL ? label : "",
                           label != NULL ? ")" : "");

    reply = json_object_new();
    json_object_set_string_member(reply, "jsonrpc", "2.0");
    json_object_set_member(reply, "id",
                           json_node_copy(json_object_get_member(object, "id")));
    result = json_object_new();
    contents = json_array_new();
    content = json_object_new();
    json_object_set_string_member(content, "type", "text");
    json_object_set_string_member(content, "text", text);
    json_array_add_object_element(contents, content);
    json_object_set_array_member(result, "content", contents);
    json_object_set_boolean_member(result, "isError", FALSE);
    {
        JsonObject *meta = json_object_new();

        /* What the daemon reads: see CLAWT_MCP_RELAY_STUB_MARK. */
        json_object_set_boolean_member(meta, CLAWT_MCP_RELAY_STUB_MARK, TRUE);
        json_object_set_object_member(result, "_meta", meta);
    }
    json_object_set_object_member(reply, "result", result);

    return render(reply);
}

/*
 * @line with CLAWT_MCP_RELAY_STUB_MARK taken out of its result's
 * `_meta`, or %NULL when it has none: a server's answer never carries
 * the relay's own mark on to the daemon.
 */
static gchar *
strip_stub_mark(const gchar *line)
{
    g_autoptr(JsonObject) object = NULL;
    JsonObject *result;
    JsonObject *meta;

    parse_object(line, &object, NULL);

    if (object == NULL || !json_object_has_member(object, "result") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "result")))
        return NULL;

    result = json_object_get_object_member(object, "result");

    if (!json_object_has_member(result, "_meta") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(result, "_meta")))
        return NULL;

    meta = json_object_get_object_member(result, "_meta");

    if (!json_object_has_member(meta, CLAWT_MCP_RELAY_STUB_MARK))
        return NULL;

    json_object_remove_member(meta, CLAWT_MCP_RELAY_STUB_MARK);
    return render(object);
}

/*
 * An id as what requests are told apart by.  Some servers answer "id":"1"
 * to "id":1, and that is an answer.
 */
static gchar *
id_text(JsonNode *id)
{
    if (JSON_NODE_HOLDS_VALUE(id) &&
        json_node_get_value_type(id) == G_TYPE_STRING)
        return g_strdup(json_node_get_string(id));

    return json_to_string(id, FALSE);
}

/*
 * Whether @policy looks inside a message at all.  A relay with no policy
 * is a plain pipe and stays one.
 */
static gboolean
policy_judges(const ClawtMcpRelayPolicy *policy)
{
    return policy->filter || policy->gate != NULL ||
           policy->directory != NULL || policy->accounts ||
           policy->rehearsal_id != NULL || policy->apps != NULL ||
           policy->results != NULL;
}

/* Whether @line is a JSON array, whatever is in it. */
static gboolean
line_is_batch(const gchar *line)
{
    return line[strspn(line, " \t\r\n")] == '[';
}

gboolean
clawt_mcp_relay_filter_outbound(const gchar  *line,
                                GStrv         permitted,
                                const gchar  *hint,
                                gchar       **refusal)
{
    g_autoptr(JsonObject) object = NULL;
    JsonObject *params;
    const gchar *tool;
    gboolean batch = FALSE;

    if (refusal != NULL)
        *refusal = NULL;

    if (line_has_raw_control(line)) {
        if (refusal != NULL && !line_is_blank(line))
            *refusal = build_parse_refusal();

        return FALSE;
    }

    parse_object(line, &object, &batch);

    if (batch) {
        if (refusal != NULL)
            *refusal = build_batch_refusal();

        return FALSE;
    }

    /*
     * Fail closed (VENTURE #739): a line this parser cannot read may still
     * be a tools/call to the server on the other side.  A blank line is
     * dropped without an answer, since there is no message to refuse.
     */
    if (object == NULL) {
        if (refusal != NULL && !line_is_blank(line))
            *refusal = build_parse_refusal();

        return FALSE;
    }

    if (g_strcmp0(json_object_get_string_member_with_default(object, "method",
                                                             ""),
                  "tools/call") != 0)
        return TRUE;

    if (!json_object_has_member(object, "params") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "params")))
        return TRUE;

    params = json_object_get_object_member(object, "params");
    tool = json_object_get_string_member_with_default(params, "name", NULL);

    if (tool_is_permitted(permitted, tool))
        return TRUE;

    /*
     * A notification -- no id -- expects no answer, so there is nothing to
     * refuse it with.  Dropping it is the whole of the response.
     */
    if (refusal != NULL && json_object_has_member(object, "id"))
        *refusal = build_refusal(object, tool != NULL ? tool : "that tool",
                                 hint);

    return FALSE;
}

gchar *
clawt_mcp_relay_filter_inbound(const gchar *line, GStrv permitted)
{
    g_autoptr(JsonObject) object = NULL;
    JsonObject *result;
    JsonArray *tools;
    JsonArray *kept;
    guint i;
    guint length;
    gboolean removed_any = FALSE;

    /* One message: clawt_mcp_relay_policy_receive() takes a batch apart. */
    parse_object(line, &object, NULL);

    if (object == NULL)
        return g_strdup(line);

    if (!json_object_has_member(object, "result") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "result")))
        return g_strdup(line);

    result = json_object_get_object_member(object, "result");

    if (!json_object_has_member(result, "tools") ||
        !JSON_NODE_HOLDS_ARRAY(json_object_get_member(result, "tools")))
        return g_strdup(line);

    tools = json_object_get_array_member(result, "tools");
    length = json_array_get_length(tools);
    kept = json_array_new();

    for (i = 0; i < length; i++) {
        JsonNode *element = json_array_get_element(tools, i);
        JsonObject *tool;
        const gchar *name;

        if (!JSON_NODE_HOLDS_OBJECT(element)) {
            json_array_add_element(kept, json_node_copy(element));
            continue;
        }

        tool = json_node_get_object(element);
        name = json_object_get_string_member_with_default(tool, "name", NULL);

        if (tool_is_permitted(permitted, name)) {
            json_array_add_element(kept, json_node_copy(element));
            continue;
        }

        removed_any = TRUE;
    }

    if (!removed_any) {
        json_array_unref(kept);
        return g_strdup(line);
    }

    json_object_set_array_member(result, "tools", kept);

    return render(object);
}

/*
 * The names the account prefix must leave alone: a directory's own three
 * tools, which it already names for the account.  Only while it is
 * presenting the server as a directory -- otherwise a server tool that
 * happens to share a name with one is an ordinary tool.
 */
static void
account_exempt(const ClawtMcpRelayPolicy *policy, const gchar *out[4])
{
    out[0] = out[1] = out[2] = out[3] = NULL;

    if (policy->directory == NULL ||
        !clawt_mcp_directory_is_active(policy->directory))
        return;

    out[0] = clawt_mcp_directory_get_search_name(policy->directory);
    out[1] = clawt_mcp_directory_get_describe_name(policy->directory);
    out[2] = clawt_mcp_directory_get_call_name(policy->directory);
}

/*
 * Why the gate cannot vouch for @line, which was read as @object; NULL
 * when it can.
 *
 * The line itself is what the server gets, so it has to have one reading;
 * and a tools/call has to name its tool as text and give its arguments as
 * an object, which is what the gate is told and an approval shows.  One
 * that did not went out unasked, or was approved with nothing said about
 * what it carried.
 */
static gchar *
unjudgeable(const gchar *line, JsonObject *object)
{
    g_autoptr(GError) unsure = NULL;
    g_autofree gchar *tool = NULL;
    JsonObject *params = NULL;
    JsonNode *node;

    if (!clawt_policy_call_is_exact(line, &unsure))
        return g_strdup_printf(
            "clawtilla did not relay that call: %s, so what runs might "
            "not be what was checked. Send it again without that.",
            unsure->message);

    if (g_strcmp0(json_object_get_string_member_with_default(object, "method",
                                                             ""),
                  "tools/call") != 0)
        return NULL;

    tool = clawt_mcp_relay_call_name(line);
    if (tool == NULL)
        return g_strdup("clawtilla did not relay that call: it does not name "
                        "its tool as text, so it cannot be checked.");

    params = json_object_get_object_member(object, "params");
    node = json_object_get_member(params, "arguments");
    if (node != NULL && !JSON_NODE_HOLDS_NULL(node) &&
        !JSON_NODE_HOLDS_OBJECT(node))
        return g_strdup("clawtilla did not relay that call: its arguments are "
                        "not an object, so nobody could be shown them.");

    return NULL;
}

void
clawt_mcp_relay_policy_outbound(const ClawtMcpRelayPolicy  *policy,
                                const gchar                *line,
                                gchar                     **to_server,
                                gchar                     **to_client)
{
    g_autofree gchar *rewritten = NULL;
    g_autofree gchar *stripped = NULL;
    g_autofree gchar *tool = NULL;
    g_autofree gchar *refusal = NULL;
    const gchar *effective = line;

    *to_server = NULL;
    *to_client = NULL;

    g_return_if_fail(policy != NULL);

    /*
     * A batch, and a line that is not one readable object, are refused
     * whenever anything here would look inside them, not only when the
     * permitted list applies.  The gate, the directory and the account
     * prefix read one call per line from what json-glib parsed; a line it
     * cannot parse carries its call past all of them, to a server that
     * may read it differently (VENTURE #739: a CR before trailing junk,
     * split by a Python server's universal newlines).
     */
    if (policy_judges(policy)) {
        g_autoptr(JsonObject) object = NULL;
        gboolean batch = FALSE;

        /*
         * A raw CR inside an otherwise valid object is a second message
         * to a server that splits lines the way Python does (VENTURE
         * #845), and every step below would judge only the first.
         */
        if (line_has_raw_control(line)) {
            if (!line_is_blank(line))
                *to_client = build_parse_refusal();

            return;
        }

        parse_object(line, &object, &batch);

        if (batch) {
            *to_client = build_batch_refusal();
            return;
        }

        if (object == NULL) {
            if (!line_is_blank(line))
                *to_client = build_parse_refusal();

            return;
        }

        /*
         * The gate judges, and a person may approve, what was read here,
         * and the server is sent the line.  A line that could be read as
         * another call is not one anybody approved.  Asked of every line
         * and before anything asks which kind it is: whether it is a call
         * at all is one of the things two readers can differ about.
         */
        if (policy->gate != NULL) {
            g_autofree gchar *why = unjudgeable(line, object);

            if (why != NULL) {
                *to_client = clawt_mcp_relay_build_refusal(line, why);
                return;
            }
        }
    }

    /*
     * The account prefix before anything else: it is the outermost name
     * the agent sees, and everything after it -- the directory, the
     * permitted list, the gate -- judges the server's own.  A bare name
     * is refused here rather than run as whichever account it reached.
     */
    if (policy->accounts) {
        const gchar *exempt[4];

        account_exempt(policy, exempt);
        stripped = clawt_connector_accounts_outbound(
            line, policy->account_prefix, policy->account_siblings,
            policy->account_conflict, (GStrv)exempt, to_client);

        if (stripped == NULL)
            return;

        effective = stripped;
    }

    /*
     * The directory first, so everything after it sees the tool that
     * would actually run.  A search or a describe is answered here and
     * goes no further -- it runs nothing on the server.
     */
    if (policy->directory != NULL &&
        clawt_mcp_directory_rewrite_outbound(policy->directory, effective,
                                             &rewritten, to_client)) {
        if (rewritten == NULL)
            return;

        effective = rewritten;
    }

    /*
     * The permitted list, again, on the inner call.  The directory was
     * built from the filtered list and only calls what it holds, so this
     * refuses nothing it would not -- and that is the point: the wall
     * and the door are checked from one list, not trusted to agree.
     */
    if (policy->filter &&
        !clawt_mcp_relay_filter_outbound(effective, policy->permitted,
                                         policy->hint, &refusal)) {
        *to_client = g_steal_pointer(&refusal);
        return;
    }

    /*
     * A rehearsal's relay (VENTURE #148): a call the outward classifier
     * calls a write is answered here, with the call as it would have
     * been sent, and goes no further.  Before the gate and instead of
     * it, because the gate fails open when the daemon is away and this
     * must not: the judgement is made in this process, from the tool's
     * name, by the same function that marks a live turn outward.
     */
    if (policy->rehearsal_id != NULL) {
        g_autofree gchar *called = clawt_mcp_relay_call_name(effective);
        g_autofree gchar *label = (called != NULL)
            ? clawt_mcp_tools_relay_outward_label(called,
                                                  CLAWT_ACTION_EXTERNAL)
            : NULL;

        if (label != NULL) {
            *to_client = clawt_mcp_relay_build_stub(effective, called, label,
                                                    policy->rehearsal_id);
            return;
        }
    }

    /*
     * The permitted list said yes; the gate gets the question that
     * could not be answered when the relay started.
     *
     * Only for a real tools/call: everything else -- the handshake,
     * tools/list, a notification -- goes straight through, so a gate
     * that has to reach the daemon costs nothing on the messages that
     * make up most of the traffic.
     */
    if (policy->gate != NULL)
        tool = clawt_mcp_relay_call_name(effective);

    if (tool != NULL) {
        g_autofree gchar *denied = NULL;
        g_autoptr(JsonObject) arguments =
            clawt_mcp_relay_call_arguments(effective);

        if (!policy->gate(tool, arguments, &denied, policy->gate_data)) {
            *to_client = clawt_mcp_relay_build_refusal(
                effective,
                (denied != NULL) ? denied
                                 : "clawtilla is not allowing that right "
                                   "now.");
            return;
        }
    }

    /*
     * Apps last on the way out: they judge the server's own names, which
     * is what everything above has turned the agent's into.
     */
    if (policy->apps != NULL) {
        g_autofree gchar *app_line = NULL;

        clawt_mcp_apps_outbound(policy->apps, effective, &app_line,
                                to_client);

        if (app_line == NULL)
            return;

        *to_server = g_steal_pointer(&app_line);
    } else {
        *to_server = g_strdup(effective);
    }

    /* Noted as sent, so the answer can be told from every other reply. */
    if (policy->results != NULL)
        clawt_mcp_results_note_outbound(policy->results, *to_server);
}

/*
 * @own is a line clawtilla built in place of the server's, which has been
 * through the budget already.
 */
static void
policy_inbound(const ClawtMcpRelayPolicy  *policy,
               const gchar                *line,
               gboolean                    own,
               gchar                     **to_client,
               gchar                     **to_server)
{
    g_autofree gchar *filtered = NULL;
    g_autofree gchar *observed = NULL;
    g_autofree gchar *budgeted = NULL;
    g_autofree gchar *app_read = NULL;
    g_autofree gchar *directory_next = NULL;
    g_autofree gchar *unmarked = NULL;
    const gchar *effective = line;

    *to_client = NULL;
    *to_server = NULL;

    g_return_if_fail(policy != NULL);

    /* Every step below reads one object, and would let an array by. */
    if (policy_judges(policy) && line_is_batch(line)) {
        g_printerr("clawtilla: relay: a batch was not taken apart, and was "
                   "dropped\n");
        return;
    }

    /*
     * A rehearsal's relay: the stub mark is the relay's alone, so a
     * server's answer that carries it loses it here, before anything
     * else reads the line.
     */
    if (policy->rehearsal_id != NULL) {
        unmarked = strip_stub_mark(effective);

        if (unmarked != NULL)
            effective = unmarked;
    }

    /*
     * Apps first: a view is handed the whole result, before any budget
     * cuts it, and the answer to the relay's own read of a view stops
     * here rather than reaching a client that never asked for it.
     */
    if (policy->apps != NULL) {
        observed = clawt_mcp_apps_inbound(policy->apps, effective, &app_read);

        if (observed == NULL) {
            *to_server = g_steal_pointer(&app_read);
            return;
        }

        effective = observed;
    }

    /* The budget, on what the agent would otherwise read whole. */
    if (policy->results != NULL && !own) {
        budgeted = clawt_mcp_results_inbound(policy->results, effective);

        if (budgeted != NULL)
            effective = budgeted;
    }

    filtered = policy->filter
        ? clawt_mcp_relay_filter_inbound(effective, policy->permitted)
        : g_strdup(effective);

    /*
     * After the filter, never before: the directory is built from what
     * reaches it, and what reaches it is what this agent may use.
     */
    if (policy->directory == NULL ||
        !clawt_mcp_directory_rewrite_inbound(policy->directory, filtered,
                                             to_client, &directory_next))
        *to_client = g_steal_pointer(&filtered);

    /*
     * One request of the relay's own at a time: a view's read answers a
     * tool call and the directory's next page answers a tool list, so
     * the two never arise from the same message.
     */
    *to_server = (app_read != NULL) ? g_steal_pointer(&app_read)
                                    : g_steal_pointer(&directory_next);

    /*
     * The account prefix last, the mirror of outbound: whatever the agent
     * reads -- a flat list or the directory's three -- is named for the
     * account.  The directory names its own three already.
     */
    if (policy->accounts && policy->account_prefix != NULL &&
        *to_client != NULL) {
        const gchar *exempt[4];
        gchar *renamed;

        account_exempt(policy, exempt);
        renamed = clawt_connector_accounts_inbound(*to_client,
                                                   policy->account_prefix,
                                                   (GStrv)exempt);
        g_free(*to_client);
        *to_client = renamed;
    }
}

void
clawt_mcp_relay_policy_inbound(const ClawtMcpRelayPolicy  *policy,
                               const gchar                *line,
                               gchar                     **to_client,
                               gchar                     **to_server)
{
    policy_inbound(policy, line, FALSE, to_client, to_server);
}

void
clawt_mcp_relay_policy_inbound_own(const ClawtMcpRelayPolicy  *policy,
                                   const gchar                *line,
                                   gchar                     **to_client,
                                   gchar                     **to_server)
{
    policy_inbound(policy, line, TRUE, to_client, to_server);
}

/*
 * Whether one message from the server may be judged and passed on at all:
 * an answer only when something asked for it.  The client would otherwise
 * be handed a result for a call of its own the server has not finished, or
 * for one it never made, past what notes each call on its way out.
 *
 * An error naming no request is let through.  It is how a server refuses
 * what it could not read.
 */
static gboolean
answer_is_asked(const gchar            *line,
                ClawtMcpRelayAskedFunc  asked,
                gpointer                user_data)
{
    g_autoptr(JsonObject) object = NULL;
    g_autofree gchar *id = NULL;
    JsonNode *node;

    parse_object(line, &object, NULL);

    /* Not a message; or a request or a notification of the server's own. */
    if (object == NULL ||
        (json_object_has_member(object, "method") &&
         !json_object_has_member(object, "result") &&
         !json_object_has_member(object, "error")))
        return TRUE;

    node = json_object_get_member(object, "id");

    if (node == NULL || JSON_NODE_HOLDS_NULL(node))
        return !json_object_has_member(object, "result");

    id = id_text(node);

    return asked(id, user_data);
}

static void
receive_one(const ClawtMcpRelayPolicy *policy,
            const gchar               *line,
            gboolean                   own,
            ClawtMcpRelayAskedFunc     asked,
            ClawtMcpRelayJudgedFunc    judged,
            gpointer                   user_data)
{
    g_autofree gchar *to_client = NULL;
    g_autofree gchar *to_server = NULL;

    if (!answer_is_asked(line, asked, user_data)) {
        g_printerr("clawtilla: relay: the tool server answered something it "
                   "was not asked; dropped\n");
        return;
    }

    policy_inbound(policy, line, own, &to_client, &to_server);
    judged(to_client, to_server, user_data);
}

void
clawt_mcp_relay_policy_receive(const ClawtMcpRelayPolicy *policy,
                               const gchar               *line,
                               gboolean                   own,
                               ClawtMcpRelayAskedFunc     asked,
                               ClawtMcpRelayJudgedFunc    judged,
                               gpointer                   user_data)
{
    g_autoptr(JsonNode) batch = NULL;
    JsonArray *members;
    guint i;

    g_return_if_fail(policy != NULL && line != NULL);
    g_return_if_fail(asked != NULL && judged != NULL);

    if (!policy_judges(policy)) {
        judged(line, NULL, user_data);
        return;
    }

    if (!line_is_batch(line)) {
        receive_one(policy, line, own, asked, judged, user_data);
        return;
    }

    /*
     * A batch, taken apart: every member is a message of its own, judged
     * as one and passed on as one.  No client of this relay sent a batch,
     * since those are refused, so none is waiting for an array.
     */
    batch = json_from_string(line, NULL);

    if (batch == NULL || !JSON_NODE_HOLDS_ARRAY(batch)) {
        g_printerr("clawtilla: relay: the tool server sent a batch that "
                   "cannot be read; dropped\n");
        return;
    }

    members = json_node_get_array(batch);

    for (i = 0; i < json_array_get_length(members); i++) {
        JsonNode *member = json_array_get_element(members, i);
        g_autofree gchar *one = NULL;

        if (!JSON_NODE_HOLDS_OBJECT(member))
            continue;

        one = json_to_string(member, FALSE);
        receive_one(policy, one, own, asked, judged, user_data);
    }
}

gboolean
clawt_mcp_relay_held_past_end(gint64 began, gint64 ended)
{
    return ended > 0 &&
           g_get_monotonic_time() - MAX(began, ended) > HELD_PAST_END_USEC;
}

gchar *
clawt_mcp_relay_gone_reply(const gchar *line)
{
    return clawt_mcp_relay_build_refusal(
        line, "clawtilla did not relay that call: its client had closed "
              "before it was let through, so nothing ran.");
}

/*
 * Writes one framed message.
 *
 * Synchronous, and safe to be: the peer on each side is an MCP
 * implementation that reads continuously, and a message is one line.
 */
static gboolean
write_line(GOutputStream *stream, const gchar *line)
{
    g_autofree gchar *framed = g_strconcat(line, "\n", NULL);

    return g_output_stream_write_all(stream, framed, strlen(framed), NULL,
                                     NULL, NULL);
}

static void relay_read_next(Relay             *relay,
                            GDataInputStream  *source);
static void relay_read_guest(Relay *relay);

static gboolean
on_deadline(gpointer user_data)
{
    Relay *relay = user_data;

    g_printerr("clawtilla: relay: the tool server did not stop when its "
               "client went; ending it\n");
    g_main_loop_quit(relay->loop);

    return G_SOURCE_REMOVE;
}

/* How long what is still going on has once the client has closed. */
static guint
busy_ms(Relay *relay)
{
    return relay->policy->gone_timeout_ms > 0
        ? relay->policy->gone_timeout_ms
        : CLAWT_MCP_RELAY_GONE_BUSY_SECONDS * 1000;
}

/* Nobody is coming back for what a person is still being asked. */
static gboolean
on_patience(gpointer user_data)
{
    Relay *relay = user_data;

    g_cancellable_cancel(relay->gave_up);

    return G_SOURCE_REMOVE;
}

static void
arm_deadline(Relay *relay)
{
    if (relay->deadline != NULL) {
        g_source_destroy(relay->deadline);
        g_source_unref(relay->deadline);
    }

    relay->deadline = g_timeout_source_new(
        g_hash_table_size(relay->waiting) > 0
            ? busy_ms(relay) : CLIENT_GONE_SECONDS * 1000);
    g_source_set_callback(relay->deadline, on_deadline, relay, NULL);
    g_source_attach(relay->deadline, g_main_loop_get_context(relay->loop));
}

/*
 * The client has gone, or can no longer be written to; or the server has
 * stopped reading, so nothing more can be asked of it.
 *
 * The server's stdin is closed, which is how a stdio MCP server is told
 * to exit, and it is given a moment to.  One that ignores it -- it holds
 * a timer, a socket, an ssh session -- is ended when that is up: waiting
 * for a stdout that would never close left the pair running after the
 * agent that started them had gone, holding a live credential.
 */
static void
wind_down(Relay *relay)
{
    if (relay->client_gone)
        return;

    relay->client_gone = TRUE;
    g_output_stream_close(relay->to_guest, NULL, NULL);
    arm_deadline(relay);
}

/*
 * The id of a message, as JSON text, or NULL when it has none.  @answer
 * picks a reply (a result or an error), otherwise a request (a method).
 */
static gchar *
message_id(const gchar *line, gboolean answer, JsonNode **out_id)
{
    g_autoptr(JsonObject) object = NULL;
    JsonNode *id;

    parse_object(line, &object, NULL);

    if (object == NULL || !json_object_has_member(object, "id") ||
        json_object_has_member(object, "method") == answer)
        return NULL;

    id = json_object_get_member(object, "id");

    if (JSON_NODE_HOLDS_NULL(id))
        return NULL;

    if (out_id != NULL)
        *out_id = json_node_copy(id);

    return id_text(id);
}

gchar *
clawt_mcp_relay_request_id(const gchar *line)
{
    g_return_val_if_fail(line != NULL, NULL);

    return message_id(line, FALSE, NULL);
}

gchar *
clawt_mcp_relay_cancelled_id(const gchar *line)
{
    g_autoptr(JsonObject) object = NULL;
    JsonObject *params;
    JsonNode *id;

    g_return_val_if_fail(line != NULL, NULL);

    parse_object(line, &object, NULL);

    if (object == NULL ||
        g_strcmp0(json_object_get_string_member_with_default(object, "method",
                                                             ""),
                  "notifications/cancelled") != 0 ||
        !json_object_has_member(object, "params") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "params")))
        return NULL;

    params = json_object_get_object_member(object, "params");
    id = json_object_get_member(params, "requestId");

    return id != NULL && JSON_NODE_HOLDS_VALUE(id) ? id_text(id) : NULL;
}

gboolean
clawt_mcp_relay_line_answers(const gchar *line, const gchar *id)
{
    g_autofree gchar *answered = NULL;
    g_autoptr(JsonNode) batch = NULL;
    JsonArray *members;
    guint i;

    g_return_val_if_fail(line != NULL && id != NULL, FALSE);

    answered = message_id(line, TRUE, NULL);

    if (answered != NULL)
        return g_strcmp0(answered, id) == 0;

    /* A server may still answer with a batch: any member can be the one. */
    while (g_ascii_isspace(*line))
        line++;

    if (*line != '[')
        return FALSE;

    batch = json_from_string(line, NULL);

    if (batch == NULL || !JSON_NODE_HOLDS_ARRAY(batch))
        return FALSE;

    members = json_node_get_array(batch);

    for (i = 0; i < json_array_get_length(members); i++) {
        g_autofree gchar *one = json_to_string(
            json_array_get_element(members, i), FALSE);
        g_autofree gchar *its = message_id(one, TRUE, NULL);

        if (g_strcmp0(its, id) == 0)
            return TRUE;
    }

    return FALSE;
}

/* Writes to the client, and strikes off the request it answers. */
static gboolean
write_client(Relay *relay, const gchar *line)
{
    if (g_hash_table_size(relay->waiting) > 0) {
        g_autofree gchar *id = message_id(line, TRUE, NULL);

        /* The last thing owed: from here it has only to exit. */
        if (id != NULL && g_hash_table_remove(relay->waiting, id) &&
            relay->client_gone && g_hash_table_size(relay->waiting) == 0)
            arm_deadline(relay);
    }

    return write_line(relay->to_client, line);
}

/*
 * The server has closed its end: crashed, exited, or its ssh dropped.
 *
 * Every request it still owed is answered with an error, and the relay
 * stops, so the CLI sees its connector go.  It used to wait for the
 * client to finish as well, and a call outstanding at the crash was a
 * silent hang for the CLI's own timeout.
 */
static void
answer_waiting(Relay *relay)
{
    GHashTableIter iter;
    gpointer id;

    g_hash_table_iter_init(&iter, relay->waiting);

    while (g_hash_table_iter_next(&iter, NULL, &id)) {
        g_autoptr(JsonObject) reply = json_object_new();
        g_autofree gchar *line = NULL;
        JsonObject *error = json_object_new();

        json_object_set_string_member(reply, "jsonrpc", "2.0");
        json_object_set_member(reply, "id", json_node_copy(id));
        json_object_set_int_member(error, "code", JSONRPC_SERVER_GONE);
        json_object_set_string_member(
            error, "message",
            "The tool server stopped before it answered, so whether this "
            "was done is not known.");
        json_object_set_object_member(reply, "error", error);
        line = render(reply);

        if (!write_line(relay->to_client, line))
            break;
    }

    g_hash_table_remove_all(relay->waiting);
}

static void
held_line_free(HeldLine *self)
{
    g_free(self->line);
    g_free(self->id);
    g_free(self);
}

/* What the server is asked is noted before it is written. */
static gboolean
write_guest(Relay *relay, const gchar *line)
{
    gchar *id = message_id(line, FALSE, NULL);

    if (id != NULL)
        g_hash_table_add(relay->asked, id);

    return write_line(relay->to_guest, line);
}

/* Judges one line and sends what is left of it.  Takes @item. */
static void
judge_line(Relay *relay, HeldLine *item)
{
    HeldLine *before = relay->judging;
    gint64 began = g_get_monotonic_time();
    g_autofree gchar *to_client = NULL;
    g_autofree gchar *to_server = NULL;

    relay->judging = item;
    g_cancellable_push_current(relay->gave_up);
    clawt_mcp_relay_policy_outbound(relay->policy, item->line, &to_server,
                                    &to_client);
    g_cancellable_pop_current(relay->gave_up);
    relay->judging = before;

    /*
     * Let through too late.  The client has withdrawn it, and does not
     * read an answer to it; or it is not there to read one.
     */
    if (item->cancelled) {
        g_clear_pointer(&to_server, g_free);
        g_clear_pointer(&to_client, g_free);
    } else if (g_cancellable_is_cancelled(relay->gave_up) ||
               (to_server != NULL &&
                clawt_mcp_relay_held_past_end(began, relay->ended_at))) {
        HeldLine *later;

        g_clear_pointer(&to_server, g_free);
        g_free(to_client);
        to_client = clawt_mcp_relay_gone_reply(item->line);

        /* Nor is anybody asked about the rest of what it said. */
        while ((later = g_queue_pop_head(&relay->held)) != NULL) {
            g_autofree gchar *reply = clawt_mcp_relay_gone_reply(later->line);

            if (reply != NULL)
                (void)write_line(relay->to_client, reply);

            held_line_free(later);
        }
    }

    /*
     * Answered here rather than forwarded when it is a refusal: the
     * guest would run it, and the point is that it must not.
     */
    if (to_client != NULL && !write_line(relay->to_client, to_client)) {
        wind_down(relay);
        g_clear_pointer(&to_server, g_free);
    }

    /* Before the write: a server already gone still owes this one. */
    if (to_server != NULL && to_client == NULL) {
        JsonNode *id = NULL;
        gchar *key = message_id(item->line, FALSE, &id);

        if (key != NULL)
            g_hash_table_replace(relay->waiting, key, id);
    }

    if (to_server != NULL && !write_guest(relay, to_server))
        wind_down(relay);

    held_line_free(item);
}

/* Judges what is waiting, a line at a time, then sees the client off. */
static void
judge_held(Relay *relay)
{
    HeldLine *item;

    if (relay->judging != NULL)
        return;

    while (!relay->client_gone &&
           (item = g_queue_pop_head(&relay->held)) != NULL)
        judge_line(relay, item);

    if (relay->ended_at > 0)
        wind_down(relay);
}

/*
 * The client has withdrawn @id.  One that has not reached the server is
 * simply not sent, and neither is the cancellation, which would name a
 * request the server never saw -- or arrive ahead of it.
 */
static gboolean
cancel_held(Relay *relay, const gchar *id)
{
    GList *link;

    if (relay->judging != NULL && relay->judging->id != NULL &&
        g_str_equal(relay->judging->id, id)) {
        relay->judging->cancelled = TRUE;
        return TRUE;
    }

    for (link = relay->held.head; link != NULL; link = link->next) {
        HeldLine *one = link->data;

        if (one->id != NULL && g_str_equal(one->id, id)) {
            g_queue_delete_link(&relay->held, link);
            held_line_free(one);
            return TRUE;
        }
    }

    return FALSE;
}

/* Whether @line is the client's reply to something the server asked it. */
static gboolean
line_is_reply(const gchar *line)
{
    g_autoptr(JsonObject) object = NULL;

    parse_object(line, &object, NULL);

    return object != NULL && !json_object_has_member(object, "method");
}

static void
on_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GDataInputStream *stream = G_DATA_INPUT_STREAM(source);
    Relay *relay = user_data;
    g_autofree gchar *line = NULL;
    g_autofree gchar *cancels = NULL;
    g_autoptr(GError) error = NULL;
    HeldLine *item;
    gsize length = 0;

    line = g_data_input_stream_read_line_finish(stream, result, &length,
                                                &error);

    if (line == NULL) {
        if (error != NULL)
            g_printerr("clawtilla: relay: %s\n", error->message);

        relay->ended_at = MAX(g_get_monotonic_time(), 1);

        /* A yes from here runs nothing, so it is not waited for long. */
        if (relay->judging != NULL && relay->patience == NULL) {
            relay->patience = g_timeout_source_new(busy_ms(relay));
            g_source_set_callback(relay->patience, on_patience, relay, NULL);
            g_source_attach(relay->patience,
                            g_main_loop_get_context(relay->loop));
        }

        judge_held(relay);
        return;
    }

    /* The next one is asked for first: this one may wait for a person. */
    relay_read_next(relay, stream);

    cancels = clawt_mcp_relay_cancelled_id(line);

    if (cancels != NULL && cancel_held(relay, cancels))
        return;

    item = g_new0(HeldLine, 1);
    item->id = message_id(line, FALSE, NULL);
    item->line = g_steal_pointer(&line);

    /* Never behind an approval: the server is waiting for it. */
    if (relay->judging != NULL && !relay->client_gone &&
        line_is_reply(item->line)) {
        judge_line(relay, item);
        return;
    }

    g_queue_push_tail(&relay->held, item);
    judge_held(relay);
}

static void
relay_read_next(Relay *relay, GDataInputStream *source)
{
    g_data_input_stream_read_line_async(source, G_PRIORITY_DEFAULT, NULL,
                                        on_line, relay);
}

static gboolean
was_asked(const gchar *id, gpointer user_data)
{
    Relay *relay = user_data;

    return g_hash_table_remove(relay->asked, id);
}

static void
on_judged(const gchar *to_client, const gchar *to_server, gpointer user_data)
{
    Relay *relay = user_data;

    /* A client that is not there to be answered is one that has gone. */
    if (to_client != NULL && !write_client(relay, to_client))
        wind_down(relay);

    if (to_server != NULL)
        (void)write_guest(relay, to_server);
}

/*
 * One message from the server, whole or described, through the inbound
 * half of the policy.  A message too big to hold is answered from what
 * was seen of it, and that answer goes through the policy like any
 * other.
 */
static void
on_guest_message(const gchar             *message,
                 gsize                    length,
                 const ClawtMcpOversized *oversized,
                 gpointer                 user_data)
{
    Relay *relay = user_data;
    g_autofree gchar *line = NULL;

    (void)length;

    line = (message != NULL)
        ? g_strdup(message)
        : clawt_mcp_relay_oversized_line(relay->policy, oversized);

    if (line == NULL)
        return;

    clawt_mcp_relay_policy_receive(relay->policy, line, message == NULL,
                                   was_asked, on_judged, relay);
}

static void
on_guest_bytes(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Relay *relay = user_data;
    g_autoptr(GBytes) bytes = NULL;
    g_autoptr(GError) error = NULL;
    gsize length = 0;
    const gchar *data;

    bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result,
                                             &error);

    if (bytes == NULL || g_bytes_get_size(bytes) == 0) {
        if (error != NULL)
            g_printerr("clawtilla: relay: %s\n", error->message);

        if (!clawt_mcp_reader_finish(relay->guest_reader))
            g_printerr("clawtilla: relay: the tool server's last message "
                       "broke off and was dropped\n");

        g_main_loop_quit(relay->loop);
        return;
    }

    data = g_bytes_get_data(bytes, &length);
    clawt_mcp_reader_feed(relay->guest_reader, data, length);

    /*
     * A message past the most that is taken of one: answered already, and
     * there is nothing after it to wait for but more of it.
     */
    if (clawt_mcp_reader_is_stopped(relay->guest_reader)) {
        g_printerr("clawtilla: relay: the tool server sent more than %d MiB "
                   "as one message and was stopped\n",
                   CLAWT_MCP_RESULT_MESSAGE_MAX / (1024 * 1024));
        g_main_loop_quit(relay->loop);
        return;
    }

    relay_read_guest(relay);
}

static void
relay_read_guest(Relay *relay)
{
    g_input_stream_read_bytes_async(relay->from_guest, RELAY_BUFFER_BYTES,
                                    G_PRIORITY_DEFAULT, NULL, on_guest_bytes,
                                    relay);
}

gint
clawt_mcp_relay_run_policy(GStrv                      argv,
                           GStrv                      envp,
                           const ClawtMcpRelayPolicy *policy)
{
    Relay relay = { 0 };
    ClawtMcpRelayChild *child;
    g_autoptr(GOutputStream) to_guest = NULL;
    g_autoptr(GInputStream) from_guest = NULL;
    g_autoptr(GInputStream) stdin_stream = NULL;
    g_autoptr(GOutputStream) stdout_stream = NULL;
    g_autoptr(GDataInputStream) from_client = NULL;
    g_autoptr(ClawtMcpReader) guest_reader = NULL;
    g_autoptr(GMainLoop) loop = NULL;
    g_autoptr(GHashTable) waiting = NULL;
    g_autoptr(GHashTable) asked = NULL;
    g_autoptr(GCancellable) gave_up = g_cancellable_new();
    g_autoptr(GError) error = NULL;
    HeldLine *item;

    g_return_val_if_fail(argv != NULL && argv[0] != NULL, EXIT_FAILURE);
    g_return_val_if_fail(policy != NULL, EXIT_FAILURE);

    /*
     * A client that has gone is an error from a write, and the server is
     * ended for it.  As a signal it ended the relay alone.
     */
    (void)signal(SIGPIPE, SIG_IGN);

    child = clawt_mcp_relay_child_spawn(argv, envp, policy->credential,
                                        &to_guest, &from_guest, &error);

    if (child == NULL) {
        g_printerr("clawtilla: could not start the tool server: %s\n",
                   error->message);
        return EXIT_FAILURE;
    }

    stdin_stream = g_unix_input_stream_new(STDIN_FILENO, FALSE);
    stdout_stream = g_unix_output_stream_new(STDOUT_FILENO, FALSE);

    from_client = g_data_input_stream_new(stdin_stream);

    g_buffered_input_stream_set_buffer_size(
        G_BUFFERED_INPUT_STREAM(from_client), RELAY_BUFFER_BYTES);

    loop = g_main_loop_new(NULL, FALSE);

    guest_reader = clawt_mcp_reader_new(
        CLAWT_MCP_FRAMING_LINES, CLAWT_MCP_RESULT_HOLD_MAX,
        (policy->results != NULL)
            ? clawt_mcp_results_get_spill_dir(policy->results) : NULL,
        on_guest_message, &relay);

    waiting = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                    (GDestroyNotify)json_node_unref);

    asked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    relay.waiting = waiting;
    relay.asked = asked;
    relay.gave_up = gave_up;
    g_queue_init(&relay.held);
    relay.loop = loop;
    relay.policy = policy;
    relay.from_client = from_client;
    relay.from_guest = from_guest;
    relay.guest_reader = guest_reader;
    relay.to_client = stdout_stream;
    relay.to_guest = to_guest;

    relay_read_next(&relay, from_client);
    relay_read_guest(&relay);

    g_main_loop_run(loop);

    if (relay.deadline != NULL) {
        g_source_destroy(relay.deadline);
        g_source_unref(relay.deadline);
    }

    if (relay.patience != NULL) {
        g_source_destroy(relay.patience);
        g_source_unref(relay.patience);
    }

    while ((item = g_queue_pop_head(&relay.held)) != NULL)
        held_line_free(item);

    answer_waiting(&relay);
    clawt_mcp_relay_child_end(child);

    return EXIT_SUCCESS;
}

static gint
relay_run(GStrv argv, GStrv envp, GStrv permitted, gboolean filter,
          const gchar *hint, ClawtMcpRelayGate gate, gpointer gate_data)
{
    ClawtMcpRelayPolicy policy = { 0 };

    policy.permitted = permitted;
    policy.filter = filter;
    policy.hint = hint;
    policy.gate = gate;
    policy.gate_data = gate_data;

    return clawt_mcp_relay_run_policy(argv, envp, &policy);
}

gint
clawt_mcp_relay_run(GStrv argv, GStrv envp, GStrv permitted,
                    const gchar *hint)
{
    return relay_run(argv, envp, permitted, TRUE, hint, NULL, NULL);
}

gint
clawt_mcp_relay_run_gated(GStrv              argv,
                          GStrv              envp,
                          GStrv              permitted,
                          const gchar       *hint,
                          ClawtMcpRelayGate  gate,
                          gpointer           gate_data)
{
    return relay_run(argv, envp, permitted, TRUE, hint, gate, gate_data);
}

gint
clawt_mcp_relay_run_unfiltered_gated(GStrv              argv,
                                     GStrv              envp,
                                     ClawtMcpRelayGate  gate,
                                     gpointer           gate_data)
{
    return relay_run(argv, envp, NULL, FALSE, NULL, gate, gate_data);
}

gint
clawt_mcp_relay_run_unfiltered(GStrv argv, GStrv envp)
{
    return relay_run(argv, envp, NULL, FALSE, NULL, NULL, NULL);
}
