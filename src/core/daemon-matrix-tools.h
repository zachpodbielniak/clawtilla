/*
 * daemon-matrix-tools.h - Matrix tools for agents, through their link
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #735.  Private to the daemon: daemon-matrix-tools.c holds the
 * requests waiting on agents; clawt-daemon.c wires it to the link server
 * and to the MCP tools.  In a header of its own, as daemon-matrix-verify
 * is, so only the files that touch it see it.
 */

#pragma once

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

G_BEGIN_DECLS

/* Every tool's name starts with this; the rest is the wire's action. */
#define CLAWT_MATRIX_TOOLS_PREFIX "clawtilla_matrix_"

/*
 * How long a call waits for the agent's answer.  The agent's own steps
 * are bounded by libreclaw (the homeserver, a 100 MiB file at most), so
 * this is the backstop for an agent that never answers.
 */
#define CLAWT_MATRIX_TOOLS_TIMEOUT_SECONDS (300)

/* The event a send, an upload and a reaction each publish. */
#define CLAWT_MATRIX_TOOLS_EVENT "matrix.sent"

void clawt_daemon_matrix_tools_setup(ClawtDaemon *self);
void clawt_daemon_matrix_tools_teardown(ClawtDaemon *self);

/* The link server's matrix-tool-result, relayed with its agent. */
void clawt_daemon_on_matrix_tool_result(ClawtLinkServer *server,
                                        const gchar     *agent_id,
                                        const gchar     *envelope_id,
                                        JsonObject      *payload,
                                        gpointer         user_data);

/*
 * The agent linked (again): when it now has the tools, the tool list in
 * its TOOLS.org is refreshed, since the one written at start was written
 * before its hello said so.
 */
void clawt_daemon_matrix_tools_link_added(ClawtDaemon *self,
                                          const gchar *agent_id);

/* Its link is gone: every call waiting on it is answered as failed. */
void clawt_daemon_matrix_tools_link_lost(ClawtDaemon *self,
                                         const gchar *agent_id);

/*
 * Whether @agent_id may use the tools now, and when not, why (transfer
 * full, for the refusal).  A rehearsal copy is judged as the agent it
 * copies, so its calls are offered and then stubbed, never sent.
 */
gboolean clawt_daemon_matrix_tools_available(ClawtDaemon  *self,
                                             const gchar  *agent_id,
                                             gchar       **why);

/* A test hook: how long a call waits for its answer, in milliseconds. */
void clawt_daemon_matrix_tools_set_timeout_ms(ClawtDaemon *self,
                                              guint        milliseconds);

G_END_DECLS
