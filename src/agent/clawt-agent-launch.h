/*
 * clawt-agent-launch.h - What an agent's process is started from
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

#include <glib.h>

#include "config/clawt-config.h"

G_BEGIN_DECLS

/*
 * An agent's state directory, `<state_dir>/agents/<id>`, is by default
 * its workspace too, and a container or a VM has the workspace mounted
 * writable.  So a file there that decides what a process on the host
 * runs -- libreclaw's config.yaml, the CLI's settings with their hooks,
 * its MCP servers, a connector relay's configuration -- is one the
 * computer can rewrite.
 *
 * `<state_dir>/launch/<id>` holds those instead, written by the daemon
 * only: the relays' configuration for every agent, and the rest for an
 * agent with computer.confine_tools, whose computer is meant to be all
 * that it reaches.  No computer has it, and a box has it read-only
 * unless libreclaw keeps its own files beside its configuration there.
 */

/**
 * clawt_agent_launch_root:
 * @state_root: the daemon's state directory
 *
 * Returns: (transfer full): `<state_root>/launch`
 *
 * Since: 0.106.0
 */
gchar *clawt_agent_launch_root(const gchar *state_root);

/**
 * clawt_agent_launch_dir:
 * @agent_state_dir: an agent's state directory
 *   (clawt_config_agent_state_dir())
 *
 * Returns: (transfer full): `<X>/launch/<id>` for `<X>/agents/<id>`, and
 *   `<agent_state_dir>/launch` for a directory that is not in an
 *   `agents` directory
 *
 * Since: 0.106.0
 */
gchar *clawt_agent_launch_dir(const gchar *agent_state_dir);

/**
 * clawt_agent_launch_state_dir:
 * @config_path: the config.yaml an agent's libreclaw is started with
 *
 * The state directory that goes with a rendered configuration, wherever
 * clawt_agent_launch_config_path() put it.
 *
 * Returns: (transfer full): the agent's state directory
 *
 * Since: 0.106.0
 */
gchar *clawt_agent_launch_state_dir(const gchar *config_path);

/**
 * clawt_agent_launch_config_path:
 * @agent: an agent's configuration
 * @agent_state_dir: its state directory
 *
 * Where the config.yaml its libreclaw reads, and reads again whenever it
 * changes, is written.
 *
 * Returns: (transfer full): the path
 *
 * Since: 0.106.0
 */
gchar *clawt_agent_launch_config_path(ClawtAgentConfig *agent,
                                      const gchar      *agent_state_dir);

/**
 * clawt_agent_launch_settings_path:
 * @agent: an agent's configuration
 * @agent_state_dir: its state directory
 *
 * Where the settings its Claude Code is given with `--settings` are.
 *
 * Returns: (transfer full): the path
 *
 * Since: 0.106.0
 */
gchar *clawt_agent_launch_settings_path(ClawtAgentConfig *agent,
                                        const gchar      *agent_state_dir);

/**
 * clawt_agent_launch_mcp_path:
 * @agent_state_dir: an agent's state directory
 *
 * The MCP configuration of an agent with computer.confine_tools:
 * clawtilla's own servers and no others, named as `ai.mcp_config`.
 *
 * Returns: (transfer full): the path
 *
 * Since: 0.106.0
 */
gchar *clawt_agent_launch_mcp_path(const gchar *agent_state_dir);

/**
 * clawt_agent_launch_git_dir:
 * @agent_state_dir: an agent's state directory
 *
 * The empty repository the CLI of an agent with computer.confine_tools is
 * told is its own (clawt_agent_launch_git_environment()).
 *
 * Returns: (transfer full): the path
 *
 * Since: 0.106.0
 */
gchar *clawt_agent_launch_git_dir(const gchar *agent_state_dir);

/**
 * clawt_agent_launch_make_git_dir:
 * @git_dir: clawt_agent_launch_git_dir()
 * @error: (out) (optional): return location for a #GError
 *
 * Makes that repository, new each time: bare, with no commit, no hook and
 * no configuration but what makes it one.  Blocking.
 *
 * Returns: %TRUE when it is there
 *
 * Since: 0.106.0
 */
gboolean clawt_agent_launch_make_git_dir(const gchar  *git_dir,
                                         GError      **error);

/**
 * clawt_agent_launch_git_environment:
 * @environment: (element-type utf8 utf8): what the agent's process is
 *   given, changed here
 * @git_dir: clawt_agent_launch_git_dir()
 *
 * Keeps git off the repository in the agent's workspace, for whatever the
 * CLI runs git for.  The agent's computer writes that directory, and git
 * runs what a repository's configuration names -- on the host, for an
 * agent whose every tool is meant to run in its computer.  Which settings
 * those are is the agent's to choose (a filter, diff or merge driver has
 * any name), so they are not overridden one by one: `GIT_DIR` names
 * @git_dir, and git looks for no other.
 *
 * `core.fsmonitor`, `core.hooksPath`, `GIT_TERMINAL_PROMPT` and
 * `GIT_OPTIONAL_LOCKS` are set too, for a git that is told of another
 * repository.  libreclaw is given the same as `ai.environment`, for a CLI
 * that does not have its environment from the agent's process.  Whatever
 * the agent's own `env:` says about any of these, or about where a
 * repository is, is dropped.
 *
 * Returns: how many of the agent's own variables were dropped
 *
 * Since: 0.106.0
 */
guint clawt_agent_launch_git_environment(GHashTable  *environment,
                                         const gchar *git_dir);

/**
 * clawt_agent_launch_relay_path:
 * @agent_state_dir: an agent's state directory
 *
 * The configuration its connector relays read
 * (clawt_config_dup_relay_yaml()).
 *
 * Returns: (transfer full): the path
 *
 * Since: 0.106.0
 */
gchar *clawt_agent_launch_relay_path(const gchar *agent_state_dir);

/**
 * clawt_libreclaw_takes_mcp_config:
 * @libreclaw: (nullable): the libreclaw executable, or %NULL for the
 *   library this process has, which an embedded agent runs on
 * @out_takes: (out): whether it knows `ai.mcp_config`
 * @error: (nullable): return location for a #GError
 *
 * Whether a libreclaw starts a CLI on the MCP servers it is given and on
 * no others.  One that does not know the key ignores it, and would run
 * whatever servers and hooks a confined agent's computer left in the
 * workspace.  Read from the executable; only one this user may run and not
 * read is asked (clawt_libreclaw_contains()).
 *
 * Returns: %FALSE with @error set when neither gave an answer
 *
 * Since: 0.106.0
 */
gboolean clawt_libreclaw_takes_mcp_config(const gchar  *libreclaw,
                                          gboolean     *out_takes,
                                          GError      **error);

/**
 * clawt_libreclaw_contains:
 * @libreclaw: the libreclaw executable
 * @marker: text only a libreclaw with the feature has in it
 * @feature: what @marker stands for, as an error calls it
 * @out_has: (out): whether it is there
 * @error: (nullable): return location for a #GError
 *
 * Looks for @marker in the executable's bytes, so nothing is run to find
 * out.  One that this user may run and not read is run with `--features`,
 * for five seconds at the most, and has the feature when a line of what it
 * prints is @marker (since 0.110.4).  The answer is kept until the file
 * changes.
 *
 * Returns: %FALSE with @error set when neither gave an answer
 *
 * Since: 0.106.0
 */
gboolean clawt_libreclaw_contains(const gchar  *libreclaw,
                                  const gchar  *marker,
                                  const gchar  *feature,
                                  gboolean     *out_has,
                                  GError      **error);

/**
 * clawt_agent_launch_check_libreclaw:
 * @confined: whether the agent has computer.confine_tools
 *   (clawt_agent_confine_tools_wanted())
 * @libreclaw: (nullable): as for clawt_libreclaw_takes_mcp_config()
 * @error: (nullable): return location for a #GError
 *
 * Refuses an agent with computer.confine_tools on a libreclaw that does
 * not know `ai.mcp_config`, or that gives no answer either way: started
 * anyway, it would not be confined.  Any thread.
 *
 * Returns: %TRUE when the agent may be started
 *
 * Since: 0.106.0
 */
gboolean clawt_agent_launch_check_libreclaw(gboolean      confined,
                                            const gchar  *libreclaw,
                                            GError      **error);

G_END_DECLS
