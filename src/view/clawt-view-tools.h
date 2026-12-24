/*
 * clawt-view-tools.h - remote view: which tools only look, and the
 * agent's fixed tool list
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Remote view (docs/remote-view.org) lets the agent in one room use
 * tools that run on the operator's own machine, served by the client
 * the operator turned it on in.  Whether a tool only *observes* or
 * *drives* is decided here, on the daemon's side, from one table: the
 * client cannot widen it, and a tool the table has never heard of is a
 * drive tool -- an endpoint that grows an input tool must not slip it
 * past an observe-only lease the next time somebody upgrades.
 *
 * The agent itself always sees the same six tools (`view_status`,
 * `view_context`, `view_screenshot`, `view_windows`, `view_list_tools`,
 * `view_call`), whether or not anything is offered: an MCP server's
 * tools are read when a session starts, so a list that changed with the
 * toggle would need a restart to be seen.
 */

#ifndef CLAWT_VIEW_TOOLS_H
#define CLAWT_VIEW_TOOLS_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>
#include "../clawt-enums.h"

G_BEGIN_DECLS

/**
 * CLAWT_VIEW_ENDPOINT_SCREEN:
 *
 * The client's own curated endpoint: context, pictures and window lists
 * through Point and Chat's capture backends.
 */
#define CLAWT_VIEW_ENDPOINT_SCREEN "screen"

/**
 * CLAWT_VIEW_ENDPOINT_GOWL:
 *
 * gowl's MCP server (`$XDG_RUNTIME_DIR/gowl-mcp.sock`), passed through.
 */
#define CLAWT_VIEW_ENDPOINT_GOWL "gowl"

/**
 * CLAWT_VIEW_ENDPOINT_CMACS:
 *
 * cmacs's MCP server (`$XDG_RUNTIME_DIR/cmacs-mcp-PID.sock`), passed
 * through.
 */
#define CLAWT_VIEW_ENDPOINT_CMACS "cmacs"

/**
 * CLAWT_VIEW_OFF_MESSAGE:
 *
 * What every remote-view tool answers while nothing is offered to the
 * caller.  The agent's skill quotes it, and a test asserts it, so an
 * agent knows the remedy is to ask the operator rather than to retry.
 */
#define CLAWT_VIEW_OFF_MESSAGE \
    "Remote view is off for this conversation. Ask the operator to turn " \
    "it on (the eye beside their message box) if you need to see their " \
    "screen."

/**
 * CLAWT_VIEW_WITHDRAWN_MESSAGE:
 *
 * What a call in flight is failed with when its lease ends: the toggle
 * turned off, the client gone, or the lease run out.
 */
#define CLAWT_VIEW_WITHDRAWN_MESSAGE \
    "Remote view was turned off while this call was running; it did not " \
    "finish."

/**
 * clawt_view_endpoint_count:
 *
 * Returns: how many endpoint kinds remote view knows
 */
guint clawt_view_endpoint_count(void);

/**
 * clawt_view_endpoint_nth:
 * @n: an index below clawt_view_endpoint_count()
 *
 * Returns: (transfer none) (nullable): the endpoint's name, or %NULL
 *   past the end
 */
const gchar *clawt_view_endpoint_nth(guint n);

/**
 * clawt_view_endpoint_is_known:
 * @name: (nullable): an endpoint name
 *
 * Returns: %TRUE for `screen`, `gowl` and `cmacs`
 */
gboolean clawt_view_endpoint_is_known(const gchar *name);

/**
 * clawt_view_observe_count:
 * @endpoint: an endpoint name
 *
 * How many of @endpoint's tools this table lists as observe-only.  For
 * `gowl` the answer comes from the desktop add-on's own table
 * (clawt_desktop_tool_is_observing()), which this does not copy, so it
 * is 0 here; walk that table's tools with clawt_view_tool_class().
 *
 * Returns: the number of rows
 */
guint clawt_view_observe_count(const gchar *endpoint);

/**
 * clawt_view_observe_nth:
 * @endpoint: an endpoint name
 * @n: an index below clawt_view_observe_count()
 *
 * Returns: (transfer none) (nullable): the tool's name
 */
const gchar *clawt_view_observe_nth(const gchar *endpoint, guint n);

/**
 * clawt_view_tool_class:
 * @endpoint: (nullable): an endpoint name
 * @tool: (nullable): a tool name on it
 *
 * Whether calling @tool on @endpoint only observes.  Anything unknown
 * -- an endpoint, a tool, a %NULL -- is %CLAWT_VIEW_CLASS_DRIVE.
 *
 * Returns: the class
 */
ClawtViewClass clawt_view_tool_class(const gchar *endpoint,
                                     const gchar *tool);

/**
 * clawt_view_check_observe_arguments:
 * @endpoint: an endpoint name
 * @tool: a tool name on it
 * @arguments: (nullable): the call's arguments
 * @error: return location for a #GError
 *
 * Whether an observing passthrough call carries only arguments that
 * observe.  gowl's and cmacs's tools are handed what the agent wrote, so
 * each one's arguments are listed by name and type and anything else is
 * refused.  %TRUE for a drive tool, whose gate is Drive, and for
 * `screen`, whose arguments clawtilla reads itself.
 *
 * Returns: %TRUE when the arguments may be passed on
 *
 * Since: 0.102.0
 */
gboolean clawt_view_check_observe_arguments(const gchar  *endpoint,
                                            const gchar  *tool,
                                            JsonObject   *arguments,
                                            GError      **error);

/**
 * clawt_view_policy_tool_name:
 * @endpoint: an endpoint name
 * @tool: a tool name
 *
 * The name a `policy.rules` entry matches for this call:
 * `view:ENDPOINT.TOOL`, so `view:*=ask` covers every remote-view call
 * and `view:gowl.send_*=deny` a family.
 *
 * Returns: (transfer full): the name
 */
gchar *clawt_view_policy_tool_name(const gchar *endpoint,
                                   const gchar *tool);

/**
 * clawt_view_relay_tool_count:
 *
 * Returns: how many tools the agent's relay offers (always the same)
 */
guint clawt_view_relay_tool_count(void);

/**
 * clawt_view_relay_tool_nth:
 * @n: an index below clawt_view_relay_tool_count()
 *
 * Returns: (transfer none) (nullable): the tool's name, e.g. `view_call`
 */
const gchar *clawt_view_relay_tool_nth(guint n);

/**
 * clawt_view_relay_tools_list:
 *
 * The relay's `tools/list` result: `{"tools":[...]}` with each tool's
 * name, description and input schema.  The same every time, whatever is
 * offered -- that is what lets the toggle work without a restart.
 *
 * Returns: (transfer full): the result object
 */
JsonNode *clawt_view_relay_tools_list(void);

/**
 * clawt_view_relay_route:
 * @tool: a relay tool name
 * @arguments: (nullable): the call's arguments
 * @endpoint: (out) (transfer full) (optional): the endpoint to call
 * @inner_tool: (out) (transfer full) (optional): the tool on it
 * @inner_arguments: (out) (transfer full) (optional): its arguments
 * @error: return location for a #GError
 *
 * Where a relay tool goes.  `view_context`, `view_screenshot` and
 * `view_windows` become `context`, `screenshot` and `windows` on the
 * `screen` endpoint, with their arguments unchanged; `view_call` names
 * its own endpoint and tool.  `view_status` and `view_list_tools` are
 * answered by the daemon and return %FALSE with
 * %CLAWT_ERROR_NOT_FOUND, which the caller treats as "answer it here".
 *
 * Returns: %TRUE when the call goes to a client endpoint
 */
gboolean clawt_view_relay_route(const gchar  *tool,
                                JsonObject   *arguments,
                                gchar       **endpoint,
                                gchar       **inner_tool,
                                JsonObject  **inner_arguments,
                                GError      **error);

/**
 * clawt_view_screen_tools_list:
 *
 * The `screen` endpoint's own `tools/list` result, which the client's
 * curated server serves and the daemon lists for `view_list_tools`.
 *
 * Returns: (transfer full): the result object
 */
JsonNode *clawt_view_screen_tools_list(void);

G_END_DECLS

#endif /* CLAWT_VIEW_TOOLS_H */
