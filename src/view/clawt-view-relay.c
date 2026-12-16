/*
 * clawt-view-relay.c - remote view: the agent's MCP server
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "view/clawt-view-relay.h"
#include "clawt-version.h"

#define RELAY_PROTOCOL_VERSION "2025-06-18"

/*
 * Read by the CLI's model at session start.  It says the one thing a
 * model needs before it calls anything: these tools do nothing until the
 * operator turns them on, and "off" is an answer, not a fault.
 */
#define RELAY_INSTRUCTIONS \
    "Remote view: the operator can let you see their own screen (and, if " \
    "they allow it, act on it) for this conversation by turning on the eye " \
    "beside their message box. Until they do, every tool here answers that " \
    "remote view is off -- ask them rather than retrying. Call view_status " \
    "first. Prefer view_context to a screenshot when text will do."

static gchar *
to_line(JsonNode *node)
{
    g_autoptr(JsonGenerator) generator = json_generator_new();

    json_generator_set_root(generator, node);
    return json_generator_to_data(generator, NULL);
}

static JsonNode *
rpc_result(JsonNode *id, JsonNode *result)
{
    JsonObject *object = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);

    json_object_set_string_member(object, "jsonrpc", "2.0");
    json_object_set_member(object, "id", id != NULL ? json_node_copy(id)
                                                    : json_node_new(JSON_NODE_NULL));
    json_object_set_member(object, "result", result);
    json_node_take_object(node, object);
    return node;
}

static JsonNode *
rpc_error(JsonNode *id, gint code, const gchar *message)
{
    JsonObject *object = json_object_new();
    JsonObject *error = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);

    json_object_set_int_member(error, "code", code);
    json_object_set_string_member(error, "message", message);
    json_object_set_string_member(object, "jsonrpc", "2.0");
    json_object_set_member(object, "id", id != NULL ? json_node_copy(id)
                                                    : json_node_new(JSON_NODE_NULL));
    json_object_set_object_member(object, "error", error);
    json_node_take_object(node, object);
    return node;
}

/* A tool result that says something went wrong, in words. */
static JsonNode *
text_result(const gchar *text)
{
    JsonObject *result = json_object_new();
    JsonArray *content = json_array_new();
    JsonObject *item = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);

    json_object_set_string_member(item, "type", "text");
    json_object_set_string_member(item, "text", text);
    json_array_add_object_element(content, item);
    json_object_set_array_member(result, "content", content);
    json_object_set_boolean_member(result, "isError", TRUE);
    json_node_take_object(node, result);
    return node;
}

static JsonNode *
initialize_result(JsonObject *params)
{
    JsonObject *result = json_object_new();
    JsonObject *capabilities = json_object_new();
    JsonObject *info = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);
    const gchar *asked = params != NULL
        ? json_object_get_string_member_with_default(params, "protocolVersion",
                                                     NULL)
        : NULL;

    json_object_set_string_member(result, "protocolVersion",
                                  asked != NULL ? asked : RELAY_PROTOCOL_VERSION);
    json_object_set_object_member(capabilities, "tools", json_object_new());
    json_object_set_object_member(result, "capabilities", capabilities);
    json_object_set_string_member(info, "name", "clawtilla-view");
    json_object_set_string_member(info, "version", CLAWT_VERSION_STRING);
    json_object_set_object_member(result, "serverInfo", info);
    json_object_set_string_member(result, "instructions", RELAY_INSTRUCTIONS);
    json_node_take_object(node, result);
    return node;
}

static JsonNode *
forward_call(ClawtClient *client, const gchar *agent, const gchar *room,
             JsonNode *message, JsonNode *id)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    JsonObject *payload;
    JsonNode *response;

    if (client == NULL)
        return rpc_result(id, text_result(
            "The clawtilla daemon could not be reached, so remote view is "
            "unavailable."));

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder, agent);
    if (room != NULL && *room != '\0') {
        json_builder_set_member_name(builder, "room");
        json_builder_add_string_value(builder, room);
    }
    json_builder_set_member_name(builder, "request");
    json_builder_add_value(builder, json_node_copy(message));
    json_builder_end_object(builder);

    reply = clawt_client_request_full(client, "view.rpc",
                                      json_builder_get_root(builder),
                                      CLAWT_VIEW_RELAY_TIMEOUT_SECONDS, &error);
    if (reply == NULL) {
        g_autofree gchar *text = g_strdup_printf(
            "The clawtilla daemon did not answer: %s",
            error != NULL ? error->message : "no reply");

        return rpc_result(id, text_result(text));
    }

    payload = JSON_NODE_HOLDS_OBJECT(reply) ? json_node_get_object(reply) : NULL;
    response = payload != NULL ? json_object_get_member(payload, "response")
                               : NULL;
    if (response == NULL || !JSON_NODE_HOLDS_OBJECT(response))
        return rpc_result(id, text_result("The clawtilla daemon's answer had "
                                          "no response in it."));

    return json_node_copy(response);
}

gchar *
clawt_view_relay_handle_line(ClawtClient *client,
                             const gchar *agent,
                             const gchar *room,
                             const gchar *line)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(JsonNode) answer = NULL;
    JsonNode *root;
    JsonObject *message;
    JsonNode *id;
    JsonNode *params_node;
    JsonObject *params;
    const gchar *method;

    g_return_val_if_fail(agent != NULL, NULL);
    g_return_val_if_fail(line != NULL, NULL);

    if (!json_parser_load_from_data(parser, line, -1, NULL) ||
        (root = json_parser_get_root(parser)) == NULL ||
        !JSON_NODE_HOLDS_OBJECT(root) ||
        (message = json_node_get_object(root)) == NULL) {
        answer = rpc_error(NULL, -32700, "not a JSON-RPC message");
        return to_line(answer);
    }

    id = json_object_get_member(message, "id");
    method = json_object_get_string_member_with_default(message, "method", NULL);
    params_node = json_object_get_member(message, "params");
    params = (params_node != NULL && JSON_NODE_HOLDS_OBJECT(params_node))
                 ? json_node_get_object(params_node) : NULL;

    /* A notification, or a stray response: nothing is owed. */
    if (id == NULL || method == NULL)
        return NULL;

    if (g_strcmp0(method, "initialize") == 0)
        answer = rpc_result(id, initialize_result(params));
    else if (g_strcmp0(method, "ping") == 0) {
        /* json_node_init_object() takes a reference of its own. */
        g_autoptr(JsonObject) empty = json_object_new();

        answer = rpc_result(id, json_node_init_object(json_node_alloc(),
                                                      empty));
    }
    else if (g_strcmp0(method, "tools/list") == 0)
        answer = rpc_result(id, clawt_view_relay_tools_list());
    else if (g_strcmp0(method, "tools/call") == 0)
        answer = forward_call(client, agent, room, root, id);
    else
        answer = rpc_error(id, -32601, "remote view has no such method");

    return to_line(answer);
}
