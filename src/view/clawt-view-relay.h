/*
 * clawt-view-relay.h - remote view: the agent's MCP server
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * `clawtilla view relay --agent ID` is the `clawtilla-view` entry in an
 * agent's .mcp.json: an MCP server on stdio that the agent's CLI starts.
 * It answers `initialize` and `tools/list` itself -- always the same six
 * tools -- and sends each `tools/call` to the daemon as `view.rpc` over
 * the agent's own socket, which decides whether remote view is on for
 * the conversation the call came from.  The line handling lives here,
 * in the library, so it can be tested without a process.
 */

#ifndef CLAWT_VIEW_RELAY_H
#define CLAWT_VIEW_RELAY_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include "../ipc/clawt-client.h"

G_BEGIN_DECLS

/**
 * CLAWT_VIEW_RELAY_TIMEOUT_SECONDS:
 *
 * How long the relay waits for the daemon's answer to one call.  Long,
 * because a drive call may wait for the operator to approve it; the
 * daemon bounds the call itself (remote_view.call_timeout_seconds) and
 * answers well before this when the client is merely slow.
 */
#define CLAWT_VIEW_RELAY_TIMEOUT_SECONDS (2 * 3600 + 60)

/**
 * clawt_view_relay_handle_line:
 * @client: (nullable): a connection to the daemon, on the agent's own
 *   socket; %NULL answers every call with an error saying so
 * @agent: the agent the relay serves
 * @room: (nullable): the conversation the CLI was started for
 *   (`CLAWTILLA_ROOM_ID`), sent with each call
 * @line: one JSON-RPC message from the CLI
 *
 * Answers one message.  A notification gets no answer.
 *
 * Returns: (transfer full) (nullable): the JSON-RPC answer, without a
 *   newline, or %NULL when none is owed
 */
gchar *clawt_view_relay_handle_line(ClawtClient *client,
                                    const gchar *agent,
                                    const gchar *room,
                                    const gchar *line);

G_END_DECLS

#endif /* CLAWT_VIEW_RELAY_H */
