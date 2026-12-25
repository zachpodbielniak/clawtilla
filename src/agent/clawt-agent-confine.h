/*
 * clawt-agent-confine.h - Putting an agent's own CLI in a sandbox
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * computer.host.confine decides what clawtilla_computer_exec may touch.
 * The agent's own Bash, Read and Write are the AI CLI's, which libreclaw
 * spawns, and they never went near that check.  `runtime.confine: bwrap`
 * wraps the libreclaw child itself -- and with it the CLI, every command
 * the CLI runs and every MCP server it starts -- in one bubblewrap
 * sandbox, built by the same #ClawtSandbox the exec path uses so the two
 * cannot disagree about what a bind or a denial means.
 *
 * What goes in is decided here, from the agent's configuration, so a test
 * can read the whole box as data: the argv clawt_sandbox_wrap_argv()
 * builds and the environment clawt_sandbox_wrap_environment() builds.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "computer/clawt-sandbox.h"
#include "config/clawt-config.h"

G_BEGIN_DECLS

/**
 * clawt_agent_confine_wanted:
 * @config: an agent's configuration
 *
 * Whether @config asks for its own process to be confined, after
 * `defaults.confine` has had its say.
 *
 * Returns: %TRUE for `runtime.confine: bwrap`
 */
gboolean clawt_agent_confine_wanted(ClawtAgentConfig *config);

/**
 * clawt_agent_config_follows_links:
 * @config: an agent's configuration
 *
 * Whether the daemon may follow a link it finds in this agent's
 * workspace or state directory: the @follow of every clawt_beneath_
 * call on them.
 *
 * Only for an agent with nothing between it and the machine.  It can
 * read and write whatever the daemon can, so a link it makes gives it
 * nothing, and one the operator made -- a persona file kept in a
 * dotfiles repository -- goes on working.  An agent whose process, file
 * tools or computer is confined can write in the same directories and
 * can not reach what a link there names, so for it no link is followed,
 * whoever made it (VENTURE #1021).  Nor is one in a workspace that such
 * an agent can write as well: the same workspace, one inside its own, or
 * one inside a directory it is given to write in.
 *
 * Returns: %TRUE if links may be followed
 *
 * Since: 0.105.0
 */
gboolean clawt_agent_config_follows_links(ClawtAgentConfig *config);

/**
 * clawt_agent_confine_available:
 *
 * Whether bubblewrap is on this machine's PATH -- the daemon's, since the
 * daemon is what runs it.
 *
 * Returns: %TRUE if `bwrap` can be found
 */
gboolean clawt_agent_confine_available(void);

/**
 * clawt_agent_confine_check:
 * @config: an agent's configuration that asks for confinement
 * @error: (out) (optional): return location for a #GError
 *
 * Whether the confinement @config asks for can be given.
 *
 * Two refusals, both the never-downgrade rule: an embedded runtime is the
 * daemon and has no child to put in a sandbox, and a missing `bwrap`
 * cannot build one.  Either way the agent is a shadow with this message,
 * never an agent that runs unconfined.  An agent that does not ask for
 * confinement always passes.
 *
 * Returns: %TRUE if the agent can be started as configured
 */
gboolean clawt_agent_confine_check(ClawtAgentConfig  *config,
                                   GError           **error);

/**
 * clawt_agent_confine_tools_wanted:
 * @config: an agent's configuration
 *
 * Whether @config asks for its CLI's own tools to be taken away
 * (`computer.confine_tools`, after `defaults.confine_tools`).
 *
 * Returns: %TRUE when the agent is to work only through its computer
 */
gboolean clawt_agent_confine_tools_wanted(ClawtAgentConfig *config);

/**
 * clawt_confine_tools_provider_refusal:
 * @provider: (nullable): a `model.provider`, as written
 *
 * Why the CLI @provider runs on cannot have its own tools taken away,
 * asked of the ai-glib client itself (ai_cli_client_can_confine_tools())
 * rather than of a list here, so a CLI that gains the ability needs no
 * edit in clawtilla.
 *
 * Returns: (transfer full) (nullable): the reason, naming the provider,
 *   or %NULL when it can be confined
 */
gchar *clawt_confine_tools_provider_refusal(const gchar *provider);

/**
 * clawt_confine_tools_computer_refusal:
 * @type: a computer type
 *
 * Why an agent on a computer of @type cannot be confined to it: the
 * computer-routed tools need somewhere to run, and the place has to be
 * somewhere other than the host the agent is being kept off.
 *
 * Returns: (transfer none) (nullable): the reason, or %NULL when @type
 *   can carry a confined agent
 */
const gchar *clawt_confine_tools_computer_refusal(ClawtComputerType type);

/**
 * clawt_agent_confine_tools_refusal:
 * @config: an agent's configuration
 *
 * Whether @config can run with `computer.confine_tools` on, whatever it
 * says now: its computer type, its provider's CLI and every fallback's,
 * and that nothing it can write holds, or is in, a CLI's login directory
 * or what clawtilla starts its CLI from, or what a link in such a
 * directory leads to.  Paths are judged with their links followed.  A part
 * of a writable directory counts as out of reach when the computer really
 * holds it: a read-only mount directly below, or with bubblewrap a denied
 * directory.
 * The one answer for the shadow decision, the clients' disabled toggle
 * and agent.set's refusal, so the three cannot disagree.
 *
 * Returns: (transfer full) (nullable): the first reason it cannot, or
 *   %NULL when it can
 */
gchar *clawt_agent_confine_tools_refusal(ClawtAgentConfig *config);

/**
 * clawt_agent_confine_listing_begin: (skip)
 *
 * Until the matching clawt_agent_confine_listing_end(), and on this thread,
 * clawt_agent_confine_tools_refusal() reads each login directory once.
 * For a caller that asks it of every agent in a row; anything that decides
 * whether one agent starts asks without it.  Calls nest.
 *
 * Since: 0.106.0
 */
void clawt_agent_confine_listing_begin(void);

/**
 * clawt_agent_confine_listing_end: (skip)
 *
 * Ends what clawt_agent_confine_listing_begin() began.
 *
 * Since: 0.106.0
 */
void clawt_agent_confine_listing_end(void);

/**
 * clawt_agent_confine_tools_mount_refusal:
 * @config: an agent's configuration
 * @mount: a shared folder about to be added
 * @shared: %TRUE for one of `defaults.mounts`, which reaches the agents
 *   it is scoped to; %FALSE for one of the agent's own
 *
 * What clawt_agent_confine_tools_refusal() would say because of @mount, so
 * that it is refused where it is added.
 *
 * Returns: (transfer full) (nullable): the reason, or %NULL when the
 *   folder is fine, or @config has no `computer.confine_tools`
 */
gchar *clawt_agent_confine_tools_mount_refusal(ClawtAgentConfig *config,
                                               ClawtMount       *mount,
                                               gboolean          shared);

/**
 * clawt_agent_confine_default_login_paths:
 * @provider: (nullable): the agent's `model.provider`
 *
 * Where @provider's CLI keeps its login when no `accounts:` entry points
 * it elsewhere, which is what the sandbox binds read-write so the CLI can
 * refresh its OAuth tokens.
 *
 * A table rather than a question to the CLI, because none of them can be
 * asked: ai-glib knows the variable that *moves* a login and not where it
 * is by default.  Paths are absolute, under the daemon's own home and XDG
 * directories.
 *
 * Returns: (transfer full) (array zero-terminated=1): the paths, possibly
 *   none
 */
GStrv clawt_agent_confine_default_login_paths(const gchar *provider);

/**
 * clawt_agent_confine_login_paths:
 * @config: an agent's configuration
 *
 * The CLI login @config's box binds: its `accounts:` entry's directory
 * when `model.account` names one, else
 * clawt_agent_confine_default_login_paths() for its provider.
 *
 * Returns: (transfer full) (array zero-terminated=1): the paths,
 *   possibly none
 */
GStrv clawt_agent_confine_login_paths(ClawtAgentConfig *config);

/**
 * clawt_agent_confine_connector_paths:
 * @config: an agent's configuration
 *
 * What a confined agent's box binds read-only so the connector relays
 * its CLI starts can read their credentials: for every connector the
 * agent is granted (clawt_integration_resolve_for_agent(), the same
 * resolution that writes its .mcp.json), that connector's own directory
 * under `secrets.dir/connectors/`, and its `token_file` when that names
 * a file somewhere else.
 *
 * And `connectors.dir`, the catalogue overlay the relay looks its
 * provider up in, when the agent holds any connector at all.
 *
 * Never secrets.dir itself, never `connector-auth/`, never a connector
 * scoped to another agent.  Paths are listed whether or not they exist
 * yet; the builder leaves out a missing one, and
 * clawt_agent_confine_prepare_connector_secrets() makes the directories
 * first so a connector connected while the agent runs is still seen.
 *
 * Returns: (transfer full) (array zero-terminated=1): the paths, possibly
 *   none
 */
GStrv clawt_agent_confine_connector_paths(ClawtAgentConfig *config);

/**
 * clawt_agent_confine_prepare_connector_secrets:
 * @config: an agent's configuration
 * @error: (out) (optional): return location for a #GError
 *
 * Creates, mode 0700, each connector directory
 * clawt_agent_confine_connector_paths() names, so the box can bind it
 * before anything has been stored there.  Called by the daemon before it
 * builds the box.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_agent_confine_prepare_connector_secrets(ClawtAgentConfig  *config,
                                                       GError           **error);

/**
 * clawt_agent_confine_build:
 * @config: an agent's configuration
 * @state_dir: the agent's state directory, `<state_dir>/agents/<id>`
 * @mounts: (nullable) (element-type ClawtMount): what the agent's
 *   computer mounts, from clawt_computer_get_mounts(); %NULL reads the
 *   agent's own `mounts:` instead
 * @sockets: (nullable) (array zero-terminated=1): the daemon sockets the
 *   agent dials -- its link and the IPC socket its clawtilla-mcp-server
 *   uses
 * @libreclaw: (nullable): the libreclaw binary that will run inside
 * @error: (out) (optional): return location for a #GError
 *
 * Builds the sandbox an agent's own process runs in.
 *
 * Granted, each in the predicate and the builder at once because both are
 * the one #ClawtSandbox: the workspace (writable, and the working
 * directory), the state directory (writable: the rendered config, the
 * session store, the usage database and the link token are there), the
 * computer's mounts in their declared modes, the CLI's login directory
 * (writable), the AI CLI and every program the workspace's .mcp.json
 * names (read-only), each granted connector's credential
 * (clawt_agent_confine_connector_paths(), read-only), the daemon's
 * sockets, and `runtime.confine_paths` (read-only).  $HOME is an empty tmpfs those come back on top of; /tmp is
 * private.  The network follows `runtime.network`: shared when open, a
 * namespace of its own with only loopback in it otherwise.
 * On a host computer, `computer.host.deny_paths` are denied here as well.
 *
 * Paths that do not exist are left out rather than bound: bwrap refuses
 * to start on a missing source, and a login directory nobody has created
 * yet is not a reason the agent cannot run.
 *
 * Every path above except @state_dir and @sockets, which are the
 * daemon's own choice, is first asked
 * clawt_mount_exposes_sockets(), whether it exists or not: one that is,
 * contains, or (through a symlink) resolves to the daemon socket
 * directory, the agent-sockets directory, a socket in either, the link
 * socket's directory or the display directory refuses the whole box with
 * %CLAWT_ERROR_CONFINEMENT.  That covers what the agent itself can name:
 * a server it keeps in its own .mcp.json, its command, every absolute
 * argument, and the interpreter and package the command resolves to.
 * Nothing is dropped quietly and nothing falls back to running
 * unconfined (VENTURE #90).
 *
 * Returns: (transfer full): the sandbox, or %NULL with @error set
 */
ClawtSandbox *clawt_agent_confine_build(ClawtAgentConfig     *config,
                                        const gchar          *state_dir,
                                        GPtrArray            *mounts,
                                        const gchar * const  *sockets,
                                        const gchar          *libreclaw,
                                        GError              **error);

/**
 * clawt_agent_confine_tools_label:
 *
 * The label every client gives the `computer.confine_tools` switch, in
 * the agent's Computer settings.  From the library so the three clients
 * say the same thing.
 *
 * Returns: (transfer none): the label
 *
 * Since: 0.89.0
 */
const gchar *clawt_agent_confine_tools_label(void);

/**
 * clawt_agent_confine_tools_explanation:
 *
 * The line of help under the switch: what it does, where it works and
 * when it takes effect.
 *
 * Returns: (transfer none): the sentence
 *
 * Since: 0.89.0
 */
const gchar *clawt_agent_confine_tools_explanation(void);

/**
 * clawt_agent_confine_tools_reset_note:
 *
 * What a client says after the switch changes on a running agent, when
 * it offers the reset that makes it take effect.
 *
 * Returns: (transfer none): the sentence
 *
 * Since: 0.89.0
 */
const gchar *clawt_agent_confine_tools_reset_note(void);

/**
 * clawt_agent_confine_tools_badge:
 *
 * The word every client's fleet list and agent card show beside an agent
 * that cannot touch the host with its own tools.
 *
 * Returns: (transfer none): the badge text
 *
 * Since: 0.89.0
 */
const gchar *clawt_agent_confine_tools_badge(void);

/**
 * clawt_agent_confine_label:
 *
 * What the clients call the setting, so the three of them say it the same
 * way.
 *
 * Returns: (transfer none): the label
 */
const gchar *clawt_agent_confine_label(void);

/**
 * clawt_agent_confine_explanation:
 *
 * One short paragraph under the setting: what it does, what it costs, and
 * what happens when bubblewrap is missing.
 *
 * Returns: (transfer none): the explanation
 */
const gchar *clawt_agent_confine_explanation(void);

/**
 * clawt_agent_confine_notice:
 * @mode: (nullable): the agent's `runtime.confine` nickname
 * @runtime_type: (nullable): the agent's `runtime.type` nickname
 * @available: whether the daemon found bubblewrap
 *
 * The warning a client shows beside the setting when it cannot be given,
 * or %NULL when there is nothing to warn about.
 *
 * Decided here rather than in each client, because it is the same two
 * refusals clawt_agent_confine_check() makes and a client that worded its
 * own would drift from the reason the agent is actually disabled for.
 *
 * Returns: (transfer none) (nullable): the notice
 */
const gchar *clawt_agent_confine_notice(const gchar *mode,
                                        const gchar *runtime_type,
                                        gboolean     available);

/**
 * clawt_agent_confine_mount_covers_login:
 * @config: an agent's configuration
 * @source: (nullable): a mount's host path
 *
 * Whether @config is a rehearsal's copy (VENTURE #148) and a mount of
 * @source would hold the CLI's login: @source is a login path, beneath
 * one, or above one, as the home directory is.  Such a mount is left
 * out of the copy's box, because it would show the copy the live login
 * over the private one it was given.  Always %FALSE for a live agent.
 *
 * Returns: %TRUE when the mount must be left out
 */
gboolean clawt_agent_confine_mount_covers_login(ClawtAgentConfig *config,
                                                const gchar      *source);

/**
 * clawt_agent_confine_path_holds_login:
 * @config: an agent's configuration
 * @source: (nullable): a host path
 *
 * Whether @source is one of @config's CLI login paths, beneath one, or
 * above one.  Paths are compared with symlinks resolved.
 *
 * Returns: %TRUE when a mount of @source would show the login
 */
gboolean clawt_agent_confine_path_holds_login(ClawtAgentConfig *config,
                                              const gchar      *source);

G_END_DECLS
