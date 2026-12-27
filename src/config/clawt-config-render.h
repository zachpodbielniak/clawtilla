/*
 * clawt-config-render.h - Rendering an agent's libreclaw configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "config/clawt-config.h"

G_BEGIN_DECLS

struct _ClawtFilePlan;

/**
 * clawt_config_agent_state_dir:
 * @config: the fleet configuration
 * @agent_id: the agent
 *
 * Where everything belonging to one agent lives: its rendered config, its
 * mailbox, its sessions, its credentials.
 *
 * Returns: (transfer full): the expanded directory path
 */
gchar *clawt_config_agent_state_dir(ClawtConfig *config,
                                    const gchar *agent_id);

/**
 * clawt_config_daemon_socket_path:
 * @config: the fleet configuration
 *
 * Where the operator's IPC socket is bound: `daemon.socket`, or
 * `$XDG_RUNTIME_DIR/clawtilla/daemon.sock` when that key is unset.
 * One spelling, so the daemon and the mount guard cannot disagree.
 *
 * Returns: (transfer full): the expanded socket path
 */
gchar *clawt_config_daemon_socket_path(ClawtConfig *config);

/**
 * clawt_config_link_socket_path:
 * @config: the fleet configuration
 *
 * Where agents dial the daemon: `agents.sock` in `daemon.state_dir`
 * (its default included). The directory of this path is the link
 * socket's directory.
 *
 * Returns: (transfer full): the expanded socket path
 */
gchar *clawt_config_link_socket_path(ClawtConfig *config);

/**
 * clawt_config_agent_socket_dir:
 * @config: the fleet configuration
 *
 * The directory that holds every agent's own socket: `agent-sockets`
 * beside `daemon.socket`.  The daemon makes it 0700 and owns everything
 * in it; no box is granted the directory, only an agent's own socket.
 *
 * Returns: (transfer full): the expanded directory path
 */
gchar *clawt_config_agent_socket_dir(ClawtConfig *config);

/**
 * clawt_config_agent_socket_path:
 * @config: the fleet configuration
 * @agent_id: the agent
 *
 * Where the daemon listens for one agent's own IPC connections:
 * `agent-sockets/<agent>.sock` beside `daemon.socket` (its default
 * included).
 *
 * What clawtilla-mcp-server, the policy hook and the connector and
 * desktop relays are pointed at, and the one daemon socket an agent's
 * bwrap box binds.  A connection there is that agent and serves only the
 * agent verbs (docs/security.org, "The agent socket"); the operator's
 * `daemon.socket` is never bound into a box.
 *
 * Returns: (transfer full): the expanded socket path
 */
gchar *clawt_config_agent_socket_path(ClawtConfig *config,
                                      const gchar *agent_id);

/**
 * clawt_config_computer_socket_dir:
 * @config: the fleet configuration
 * @agent_id: the agent
 *
 * The directory that `computer.agent_socket: read` puts into an agent's
 * container: `computer-sockets/<agent>` beside `daemon.socket`.  It holds
 * the read-only socket, `daemon.sock`, and the client, `clawtilla`, and
 * nothing of any other agent's.  A directory rather than the socket
 * itself, so a container that outlived its daemon sees the next one's.
 *
 * Returns: (transfer full): the expanded directory path
 *
 * Since: 0.110.4
 */
gchar *clawt_config_computer_socket_dir(ClawtConfig *config,
                                        const gchar *agent_id);

/**
 * clawt_config_is_fleet_matrix_user:
 * @config: the fleet configuration
 * @user_id: (nullable): a Matrix user
 *
 * Returns: whether @user_id is the Matrix account of one of the fleet's
 *   agents, and so not a person's
 *
 * Since: 0.110.4
 */
gboolean clawt_config_is_fleet_matrix_user(ClawtConfig *config,
                                           const gchar *user_id);

/**
 * clawt_config_display_dir:
 * @config: (nullable): the fleet configuration, or %NULL for the default
 * @agent_id: the agent
 *
 * Where a display computer's server keeps its logs, its framebuffer and
 * gowl's runtime directory: `<state_dir>/displays/<agent>` (since
 * 0.51.4).  %NULL, or a config with `daemon.state_dir` unset, uses
 * `~/.clawtilla`.  The factory's no-fleet fallback calls this, so that
 * directory and the one a mount guard refuses cannot diverge.
 * Deliberately not under clawt_config_agent_state_dir(), which an
 * agent's bwrap box has writable: from there an agent could reach
 * gowl's control sockets, whose `spawn` runs outside the box, and plant
 * a symlink where the unconfined daemon opens a log.  No box is granted
 * this directory; only a screen's socket is bound in, by itself.
 *
 * Returns: (transfer full): the expanded directory path
 */
gchar *clawt_config_display_dir(ClawtConfig *config, const gchar *agent_id);

/**
 * clawt_config_render_agent:
 * @config: the fleet configuration
 * @agent: the agent to render
 * @link_socket: the daemon's agent socket, which this agent dials
 * @state_dir: the agent's state directory
 * @error: (out) (optional): return location for a #GError
 *
 * Renders the libreclaw `config.yaml` this agent runs against.
 *
 * clawtilla.yaml is the source of truth and this file is derived from it,
 * so it carries a header saying so.  Hand-editing it would be lost on the
 * next start, and silently -- which is exactly the kind of thing that
 * costs an afternoon.
 *
 * The output is deterministic: same input, same bytes.  That is what lets
 * the daemon rewrite it on every start without churning mtimes or
 * restarting agents whose configuration did not actually change.
 *
 * Returns: (transfer full) (nullable): the YAML, or %NULL on error
 */
gchar *clawt_config_render_agent(ClawtConfig       *config,
                                 ClawtAgentConfig  *agent,
                                 const gchar       *link_socket,
                                 const gchar       *state_dir,
                                 GError           **error);

/**
 * clawt_config_agent_wants_matrix_glib:
 * @config: the fleet configuration
 * @agent: the agent
 *
 * Whether @agent's Matrix channel is libreclaw's matrix-glib channel:
 * its matrix integration sets `encryption: true` or `backend:
 * matrix-glib` (clawt_integration_matrix_wants_glib()), or its
 * `libreclaw:` passthrough sets either under `channels.matrix`.
 *
 * That channel exists only in the `libreclaw` executable built with
 * `make MATRIX_GLIB=1` (VENTURE #475, decision 0b6f1393), so an agent
 * for which this is %TRUE and whose `runtime.type` is embedded is refused
 * by clawt_config_render_agent().  Reads configuration only; no I/O.
 *
 * Since: 0.93.0
 *
 * Returns: %TRUE when the agent asks for the matrix-glib channel
 */
gboolean clawt_config_agent_wants_matrix_glib(ClawtConfig      *config,
                                              ClawtAgentConfig *agent);

/**
 * clawt_config_render_agent_check:
 * @config: the fleet configuration
 * @agent: the agent to render
 * @link_socket: the daemon's agent socket, which this agent dials
 * @state_dir: the agent's state directory
 * @error: (out) (optional): return location for a #GError
 *
 * Asks whether @agent would render, as clawt_config_render_agent() would
 * answer, and throws the YAML away.
 *
 * It is quiet: a value the render replaces rather than refuses (a bad
 * `session.timeout_minutes`, say) is not logged, because this render is
 * never used -- the real one that follows says it once.  A refusal is
 * still returned in @error.
 *
 * Returns: %TRUE when the agent renders
 */
gboolean clawt_config_render_agent_check(ClawtConfig       *config,
                                         ClawtAgentConfig  *agent,
                                         const gchar       *link_socket,
                                         const gchar       *state_dir,
                                         GError           **error);

/**
 * clawt_config_plan_agent_files: (skip)
 * @config: the fleet configuration
 * @agent: the agent
 * @link_socket: the daemon's agent socket
 * @plan: (type gpointer): a #ClawtFilePlan the writes are added to
 * @out_config_path: (out) (optional) (transfer full): where the rendered
 *   config will be written
 * @error: (out) (optional): return location for a #GError
 *
 * What clawt_config_write_agent_files() does, planned rather than done
 * (VENTURE #358): the YAML is rendered and the files worked out here,
 * from the config alone; the state directory, the scaffold, the
 * .mcp.json, the TOOLS.org integrations region, the token, the
 * credentials -- secrets included, which may run a command -- and the
 * config.yaml are written by whoever applies @plan.
 *
 * Returns: %FALSE when the config refuses to render the agent; @plan
 *   may then hold part of it, so a caller that goes on plans into a plan
 *   of its own and keeps it only on success
 */
gboolean clawt_config_plan_agent_files(ClawtConfig           *config,
                                       ClawtAgentConfig      *agent,
                                       const gchar           *link_socket,
                                       struct _ClawtFilePlan *plan,
                                       gchar                **out_config_path,
                                       GError               **error);

/**
 * clawt_config_write_agent_files:
 * @config: the fleet configuration
 * @agent: the agent
 * @link_socket: the daemon's agent socket
 * @out_config_path: (out) (optional) (transfer full): where the rendered
 *   config was written
 * @error: (out) (optional): return location for a #GError
 *
 * Creates the agent's state directory, resolves its secrets into
 * credential files, writes its link token and renders its config.yaml.
 *
 * Credential files are written 0600 in a 0700 directory.  Secrets are
 * resolved here rather than being written into the YAML so the config
 * stays safe to copy about, and so a rotated secret takes effect on
 * restart without editing anything.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_config_write_agent_files(ClawtConfig       *config,
                                        ClawtAgentConfig  *agent,
                                        const gchar       *link_socket,
                                        gchar            **out_config_path,
                                        GError           **error);

G_END_DECLS
