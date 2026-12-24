/*
 * clawt-view-tools.c - remote view: which tools only look, and the
 * agent's fixed tool list
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-view-tools.h"
#include "../clawt-error.h"
#include "../computer/clawt-desktop.h"
#include "../mcp/clawt-tool-arguments-private.h"

#include <string.h>

static const gchar *const endpoints[] = {
    CLAWT_VIEW_ENDPOINT_SCREEN,
    CLAWT_VIEW_ENDPOINT_GOWL,
    CLAWT_VIEW_ENDPOINT_CMACS,
    NULL
};

/*
 * The curated endpoint's tools.  All of them only look: the client
 * serves nothing else on `screen`, so a drive tool there would be a
 * client lying about itself, and the daemon still refuses it.
 */
static const gchar *const screen_observe[] = {
    "context", "screenshot", "windows", "selection", NULL
};

/*
 * cmacs's tools that only read.  Every other cmacs tool is drive, and
 * deliberately so: `eval`, `crispy_eval`, `bacon_eval`, `execute_command`
 * and `send_keys` run arbitrary code as the operator, and a tool cmacs
 * adds next year lands here as drive until somebody lists it.
 *
 * Names are cmacs's own, checked against its `tools/list`
 * (tests/fixtures/view/cmacs-tools.txt), and the gowl_ and gsurf_ tools are cmacs's
 * wrappers of those programs, not gowl's own server.
 */
static const gchar *const cmacs_observe[] = {
    "current_view", "list_buffers", "get_buffer_content",
    "get_org_content", "search_buffer", "list_windows", "list_frames",
    "recent_messages", "describe_function", "describe_variable",
    "describe_mode", "apropos", "completions", "list_hooks",
    "list_processes", "process_status", "backtrace", "memory_info",
    "project_root", "project_list_files", "project_find_files",
    "project_grep", "project_read_file", "context_current",
    "context_list", "gowl_list_clients", "gowl_focused_client",
    "gowl_list_monitors", "gowl_screenshot", "gowl_screen_text",
    "gowl_workspace_list", "gsurf_current", "gsurf_get_title",
    "gsurf_get_uri", "gsurf_list", "gsurf_extract_text",
    NULL
};

/*
 * What an observing cmacs call may carry; a tool with no row takes no
 * arguments.  From cmacs's frozen wire schema
 * (test/cmacs/data/mcp-wire-schema.json), less `gowl_screen_text`'s
 * `copy`, which writes the operator's clipboard and so is not looking.
 */
static const ClawtToolArguments cmacs_observe_arguments[] = {
    { "current_view", "include_content:bool" },
    { "get_buffer_content", "buffer:string start:int end:int" },
    { "get_org_content", "buffer:string match:string max_depth:int "
                         "include_body:bool include_properties:bool" },
    { "search_buffer", "buffer:string regexp:string" },
    { "recent_messages", "lines:int" },
    { "describe_function", "symbol:string" },
    { "describe_variable", "symbol:string" },
    { "apropos", "pattern:string" },
    { "completions", "prefix:string" },
    { "project_list_files", "directory:string" },
    { "project_find_files", "pattern:string" },
    { "project_grep", "regexp:string directory:string file_glob:string" },
    { "project_read_file", "path:string" },
    { "gowl_screenshot", "mode:string client:string by:string" },
    { "gowl_screen_text", "x:int y:int width:int height:int "
                          "language:string" },
    { "gsurf_get_title", "buffer:string" },
    { "gsurf_get_uri", "buffer:string" },
    { "gsurf_extract_text", "buffer:string" },
    { NULL, NULL }
};

guint
clawt_view_endpoint_count(void)
{
    return G_N_ELEMENTS(endpoints) - 1;
}

const gchar *
clawt_view_endpoint_nth(guint n)
{
    return n < clawt_view_endpoint_count() ? endpoints[n] : NULL;
}

gboolean
clawt_view_endpoint_is_known(const gchar *name)
{
    guint i;

    if (name == NULL)
        return FALSE;

    for (i = 0; endpoints[i] != NULL; i++) {
        if (strcmp(name, endpoints[i]) == 0)
            return TRUE;
    }
    return FALSE;
}

static const gchar *const *
observe_table(const gchar *endpoint)
{
    if (g_strcmp0(endpoint, CLAWT_VIEW_ENDPOINT_SCREEN) == 0)
        return screen_observe;
    if (g_strcmp0(endpoint, CLAWT_VIEW_ENDPOINT_CMACS) == 0)
        return cmacs_observe;
    return NULL;
}

guint
clawt_view_observe_count(const gchar *endpoint)
{
    const gchar *const *table = observe_table(endpoint);

    return table != NULL ? g_strv_length((gchar **)table) : 0;
}

const gchar *
clawt_view_observe_nth(const gchar *endpoint, guint n)
{
    const gchar *const *table = observe_table(endpoint);

    if (table == NULL || n >= clawt_view_observe_count(endpoint))
        return NULL;
    return table[n];
}

ClawtViewClass
clawt_view_tool_class(const gchar *endpoint, const gchar *tool)
{
    const gchar *const *table;
    guint i;

    if (endpoint == NULL || tool == NULL)
        return CLAWT_VIEW_CLASS_DRIVE;

    /*
     * gowl's own server is the desktop add-on's table, not a copy: the
     * same tool must not be observe-only for an agent's own screen and
     * drive for the operator's, or the other way round.
     */
    if (strcmp(endpoint, CLAWT_VIEW_ENDPOINT_GOWL) == 0)
        return clawt_desktop_tool_is_observing(tool)
                   ? CLAWT_VIEW_CLASS_OBSERVE
                   : CLAWT_VIEW_CLASS_DRIVE;

    table = observe_table(endpoint);
    if (table == NULL)
        return CLAWT_VIEW_CLASS_DRIVE;

    for (i = 0; table[i] != NULL; i++) {
        if (strcmp(tool, table[i]) == 0)
            return CLAWT_VIEW_CLASS_OBSERVE;
    }
    return CLAWT_VIEW_CLASS_DRIVE;
}

gboolean
clawt_view_check_observe_arguments(const gchar *endpoint, const gchar *tool,
                                   JsonObject *arguments, GError **error)
{
    if (clawt_view_tool_class(endpoint, tool) != CLAWT_VIEW_CLASS_OBSERVE)
        return TRUE;
    if (strcmp(endpoint, CLAWT_VIEW_ENDPOINT_GOWL) == 0)
        return clawt_desktop_check_observe_arguments(tool, arguments, error);
    if (strcmp(endpoint, CLAWT_VIEW_ENDPOINT_CMACS) == 0)
        return clawt_tool_arguments_check(cmacs_observe_arguments, tool,
                                          arguments, error);
    return TRUE;
}

gchar *
clawt_view_policy_tool_name(const gchar *endpoint, const gchar *tool)
{
    return g_strdup_printf("view:%s.%s",
                           endpoint != NULL ? endpoint : "",
                           tool != NULL ? tool : "");
}

/* ── The relay's fixed tools ─────────────────────────────────────── */

typedef struct {
    const gchar *name;
    const gchar *description;
    const gchar *schema;     /* JSON */
} RelayTool;

/*
 * Written for an agent that has never heard of remote view: when it
 * works, what it reaches, and that the paths are the operator's.  The
 * "while it is on" sentence is the one that keeps an agent from
 * treating "off" as a fault to retry.
 */
#define WHERE \
    " It runs on the operator's own machine, and only while they have " \
    "turned remote view on for this conversation; otherwise it answers " \
    "that remote view is off. Paths and window ids are the operator's, " \
    "not your computer's."

static const RelayTool relay_tools[] = {
    { "view_status",
      "Whether remote view is on for this conversation: until when, which "
      "endpoints the operator offered, and whether you may drive (input, "
      "launching apps) or only observe. Cheap; call it first.",
      "{\"type\":\"object\",\"properties\":{}}" },
    { "view_context",
      "What the operator is looking at, as text: the focused application, "
      "window title, workspace and selected text. No picture. Use it to "
      "decide whether a screenshot is worth taking." WHERE,
      "{\"type\":\"object\",\"properties\":{}}" },
    { "view_screenshot",
      "A picture of the operator's screen. target: \"screen\" (a whole "
      "monitor), \"focused\" (the focused window), \"window\" (one window "
      "by window_id, from view_windows; gowl only) or \"pointer\" (around "
      "the pointer). Windows on the operator's privacy list are refused."
      WHERE,
      "{\"type\":\"object\",\"properties\":{"
      "\"target\":{\"type\":\"string\",\"enum\":[\"screen\",\"focused\","
      "\"window\",\"pointer\"]},"
      "\"window_id\":{\"type\":\"string\"},"
      "\"monitor\":{\"type\":\"string\"}}}" },
    { "view_windows",
      "The operator's open windows and workspaces (exact under gowl, best "
      "effort elsewhere)." WHERE,
      "{\"type\":\"object\",\"properties\":{}}" },
    { "view_list_tools",
      "The tools each offered endpoint has (screen, gowl, cmacs), and "
      "which of them only observe. Use before view_call." WHERE,
      "{\"type\":\"object\",\"properties\":{"
      "\"endpoint\":{\"type\":\"string\"}}}" },
    { "view_call",
      "Call one tool on an endpoint the operator offered (see "
      "view_list_tools). A tool that acts -- input, launching, running "
      "code -- needs the operator to have allowed driving, and may ask "
      "them first; never retry one that was refused." WHERE,
      "{\"type\":\"object\",\"properties\":{"
      "\"endpoint\":{\"type\":\"string\"},"
      "\"tool\":{\"type\":\"string\"},"
      "\"arguments\":{\"type\":\"object\"}},"
      "\"required\":[\"endpoint\",\"tool\"]}" },
};

guint
clawt_view_relay_tool_count(void)
{
    return G_N_ELEMENTS(relay_tools);
}

const gchar *
clawt_view_relay_tool_nth(guint n)
{
    return n < G_N_ELEMENTS(relay_tools) ? relay_tools[n].name : NULL;
}

static JsonNode *
parse_schema(const gchar *text)
{
    g_autoptr(JsonParser) parser = json_parser_new();

    /* The schemas are constants; one that does not parse is a bug here. */
    if (!json_parser_load_from_data(parser, text, -1, NULL))
        g_error("view: a built-in tool schema does not parse: %s", text);
    return json_node_copy(json_parser_get_root(parser));
}

static JsonNode *
tools_list(const RelayTool *tools, guint count)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint i;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "tools");
    json_builder_begin_array(builder);
    for (i = 0; i < count; i++) {
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(builder, tools[i].name);
        json_builder_set_member_name(builder, "description");
        json_builder_add_string_value(builder, tools[i].description);
        json_builder_set_member_name(builder, "inputSchema");
        json_builder_add_value(builder, parse_schema(tools[i].schema));
        json_builder_end_object(builder);
    }
    json_builder_end_array(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

JsonNode *
clawt_view_relay_tools_list(void)
{
    return tools_list(relay_tools, G_N_ELEMENTS(relay_tools));
}

/*
 * The curated endpoint's own list.  Its arguments are the relay tools'
 * arguments unchanged, which is why view_context and friends can be
 * routed without rewriting anything.
 */
static const RelayTool screen_tools[] = {
    { "context",
      "The focused application, window title, workspace and selected "
      "text, without a picture.",
      "{\"type\":\"object\",\"properties\":{}}" },
    { "screenshot",
      "A PNG of a monitor, the focused window, one window or the area "
      "around the pointer.",
      "{\"type\":\"object\",\"properties\":{"
      "\"target\":{\"type\":\"string\",\"enum\":[\"screen\",\"focused\","
      "\"window\",\"pointer\"]},"
      "\"window_id\":{\"type\":\"string\"},"
      "\"monitor\":{\"type\":\"string\"}}}" },
    { "windows",
      "The open windows and workspaces.",
      "{\"type\":\"object\",\"properties\":{}}" },
    { "selection",
      "The text selected in the focused window.",
      "{\"type\":\"object\",\"properties\":{}}" },
};

JsonNode *
clawt_view_screen_tools_list(void)
{
    return tools_list(screen_tools, G_N_ELEMENTS(screen_tools));
}

gboolean
clawt_view_relay_route(const gchar  *tool,
                       JsonObject   *arguments,
                       gchar       **endpoint,
                       gchar       **inner_tool,
                       JsonObject  **inner_arguments,
                       GError      **error)
{
    const gchar *target_endpoint = NULL;
    const gchar *target_tool = NULL;
    JsonObject *target_arguments = arguments;

    if (g_strcmp0(tool, "view_context") == 0) {
        target_endpoint = CLAWT_VIEW_ENDPOINT_SCREEN;
        target_tool = "context";
    } else if (g_strcmp0(tool, "view_screenshot") == 0) {
        target_endpoint = CLAWT_VIEW_ENDPOINT_SCREEN;
        target_tool = "screenshot";
    } else if (g_strcmp0(tool, "view_windows") == 0) {
        target_endpoint = CLAWT_VIEW_ENDPOINT_SCREEN;
        target_tool = "windows";
    } else if (g_strcmp0(tool, "view_call") == 0) {
        JsonNode *inner;

        if (arguments == NULL ||
            !json_object_has_member(arguments, "endpoint") ||
            !json_object_has_member(arguments, "tool") ||
            json_node_get_value_type(json_object_get_member(arguments, "endpoint")) != G_TYPE_STRING ||
            json_node_get_value_type(json_object_get_member(arguments, "tool")) != G_TYPE_STRING) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "view_call needs \"endpoint\" and \"tool\" "
                                "strings; view_list_tools names both");
            return FALSE;
        }
        target_endpoint = json_object_get_string_member(arguments, "endpoint");
        target_tool = json_object_get_string_member(arguments, "tool");
        if (!clawt_view_endpoint_is_known(target_endpoint)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "there is no remote-view endpoint called \"%s\"; "
                        "it is one of screen, gowl or cmacs",
                        target_endpoint);
            return FALSE;
        }
        inner = json_object_get_member(arguments, "arguments");
        target_arguments = (inner != NULL && JSON_NODE_HOLDS_OBJECT(inner))
                               ? json_node_get_object(inner)
                               : NULL;
    } else if (g_strcmp0(tool, "view_status") == 0 ||
               g_strcmp0(tool, "view_list_tools") == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "%s is answered by the daemon", tool);
        return FALSE;
    } else {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "remote view has no tool called \"%s\"",
                    tool != NULL ? tool : "");
        return FALSE;
    }

    if (endpoint != NULL)
        *endpoint = g_strdup(target_endpoint);
    if (inner_tool != NULL)
        *inner_tool = g_strdup(target_tool);
    if (inner_arguments != NULL)
        *inner_arguments = target_arguments != NULL
                               ? json_object_ref(target_arguments)
                               : json_object_new();
    return TRUE;
}
