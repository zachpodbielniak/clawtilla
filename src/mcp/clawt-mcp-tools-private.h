/*
 * clawt-mcp-tools-private.h - Posts made by a tool that answers later
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library: not in <clawtilla.h>, not scanned into the GIR.
 *
 * A tool an action rule made wait (VENTURE #361) runs when the answer
 * comes, and a delegation with a repository hands its work over once the
 * checkout exists -- both long after the request was dispatched, so the
 * daemon's capture around the request (clawt-daemon.c,
 * handle_request_saving()) is gone by then.  These hooks let the daemon
 * capture the posts the tool makes when it does run, and hold the tool's
 * answer until they are on disk.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "mcp/clawt-mcp-tools.h"

G_BEGIN_DECLS

/*
 * ClawtMcpToolsCaptureBegin:
 * @user_data: as given to clawt_mcp_tools_set_capture_funcs()
 *
 * Called just before a tool's deferred work runs on the main context.
 *
 * Returns: (nullable): an open capture, or %NULL for none
 */
typedef gpointer (*ClawtMcpToolsCaptureBegin)(gpointer user_data);

/*
 * ClawtMcpToolsCaptureEnd:
 * @capture: (transfer full): an open capture from the begin hook
 * @held: (transfer full) (nullable): posts already held for the same
 *   answer, or %NULL
 * @user_data: as given to clawt_mcp_tools_set_capture_funcs()
 *
 * Closes @capture, straight after the work it was opened for, and adds
 * its posts to @held.  A delegation whose checkouts open one by one
 * collects every step's posts this way before it answers.
 *
 * Returns: (transfer full) (nullable): the posts held for the answer
 */
typedef gpointer (*ClawtMcpToolsCaptureEnd)(gpointer  capture,
                                            gpointer  held,
                                            gpointer  user_data);

/*
 * ClawtMcpToolsCaptureFinish:
 * @held: (transfer full) (nullable): what the end hook returned
 * @request: (transfer none) (nullable): the tool call, for a refusal
 * @response: (transfer full) (nullable): the tool's answer
 * @outer: (transfer full) (nullable): the task to return @response (or a
 *   refusal) on, with g_task_return_pointer() and json_node_unref; %NULL
 *   when nobody is waiting and the posts only have to land
 * @user_data: as given to clawt_mcp_tools_set_capture_funcs()
 *
 * Returns @outer -- now when nothing is held, or once the held posts are
 * on disk -- never by blocking.
 */
typedef void (*ClawtMcpToolsCaptureFinish)(gpointer   held,
                                           JsonNode  *request,
                                           JsonNode  *response,
                                           GTask     *outer,
                                           gpointer   user_data);

/*
 * clawt_mcp_tools_set_capture_funcs:
 * @self: a #ClawtMcpTools
 * @begin: (nullable): the begin hook, or %NULL to remove all three
 * @end: (nullable): the end hook
 * @finish: (nullable): the finish hook
 * @user_data: for all three, not owned
 *
 * Installs the hooks around a tool's deferred work that posts from the
 * main context: a tool an action rule made wait, when it finally runs,
 * and a delegation whose checkout is made off the loop, when it hands
 * the work over.  The tools that wait on a command, a page or a service
 * run on their own paths and are not wrapped.
 */
void clawt_mcp_tools_set_capture_funcs(ClawtMcpTools              *self,
                                       ClawtMcpToolsCaptureBegin   begin,
                                       ClawtMcpToolsCaptureEnd     end,
                                       ClawtMcpToolsCaptureFinish  finish,
                                       gpointer                    user_data);

G_END_DECLS
