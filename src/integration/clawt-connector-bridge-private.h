/*
 * clawt-connector-bridge-private.h - An HTTP MCP server, over stdio
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef CLAWT_CONNECTOR_BRIDGE_PRIVATE_H
#define CLAWT_CONNECTOR_BRIDGE_PRIVATE_H

#include "integration/clawt-connector-relay.h"

G_BEGIN_DECLS

/*
 * Serves one MCP client on @in and @out from the server at @plan's url,
 * deciding every message through @policy, until the client closes @in and
 * everything it asked has been answered.
 *
 * Runs a loop on the thread-default context, which has to be the one
 * @session was made under.  @gated: requests go out through the egress
 * gate, so a refusal can say which setting would let one through.
 */
gint clawt_connector_bridge_run(ClawtConnectorPlan        *plan,
                                const ClawtMcpRelayPolicy *policy,
                                SoupSession               *session,
                                gboolean                   gated,
                                GInputStream              *in,
                                GOutputStream             *out);

/* As above on stdin, stdout and a session of its own: the relay process. */
gint clawt_connector_bridge_run_stdio(ClawtConnectorPlan        *plan,
                                      const ClawtMcpRelayPolicy *policy);

G_END_DECLS

#endif /* CLAWT_CONNECTOR_BRIDGE_PRIVATE_H */
