/*
 * clawt-mcp-relay-child-private.h - The server a stdio relay runs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_MCP_RELAY_CHILD_PRIVATE_H
#define CLAWT_MCP_RELAY_CHILD_PRIVATE_H

#include <gio/gio.h>

G_BEGIN_DECLS

/*
 * A tool server and what it started, as one process group that ends
 * with the relay however the relay ends: by finishing, by SIGTERM, SIGINT
 * or SIGHUP, or by being killed outright.
 *
 * One at a time in a process, and only in one whose signals are its own
 * to handle: this is the relay's, not the daemon's.
 */
typedef struct _ClawtMcpRelayChild ClawtMcpRelayChild;

/*
 * Starts @argv with @envp added to the inherited environment.  @credential,
 * when it is not NULL, names the one in @envp that is a secret: a process
 * the server leaves in a session of its own ends with it when it still has
 * that, and is left running when it does not.  Its stdin
 * and stdout come back as streams the caller owns; stderr is inherited.
 * NULL with @error set when it could not be started.
 */
ClawtMcpRelayChild *clawt_mcp_relay_child_spawn(GStrv           argv,
                                                GStrv           envp,
                                                const gchar    *credential,
                                                GOutputStream **to_child,
                                                GInputStream  **from_child,
                                                GError        **error);

/*
 * Ends the group -- asked first, then killed -- and frees @self.  Returns
 * at once when it has all gone already, and within a couple of seconds
 * whatever it does.
 */
void clawt_mcp_relay_child_end(ClawtMcpRelayChild *self);

G_END_DECLS

#endif /* CLAWT_MCP_RELAY_CHILD_PRIVATE_H */
