/*
 * clawt-agent-login.h - A boxed agent's own copy of its CLI's login
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A confined agent used to get the operator's real login directory bound
 * writable, because the CLI refreshes its token there.  Writable, it could
 * leave a hook, an MCP server or a skill for the operator's own CLI to
 * load outside the box, and readable, it held everybody's transcripts
 * (VENTURE #973).  It has a directory of its own instead, and the daemon
 * carries only the token between the two.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

#include "config/clawt-config.h"
#include "computer/clawt-sandbox.h"

G_BEGIN_DECLS

/**
 * ClawtLoginPlan:
 *
 * Which private directories stand in for one agent's CLI login, and what
 * of the live one the agent is shown.  Immutable once made, so it may be
 * handed to another thread.
 *
 * Since: 0.100.0
 */
typedef struct _ClawtLoginPlan ClawtLoginPlan;

/**
 * ClawtLoginSync:
 *
 * Carries refreshed tokens between live logins and the private copies of
 * running agents, on a thread of its own.
 *
 * Since: 0.100.0
 */
typedef struct _ClawtLoginSync ClawtLoginSync;

/**
 * clawt_login_nth_loaded_dir: (skip)
 * @provider: (nullable): the CLI, or a provider's name
 * @login: its login directory
 * @nth: counted from 0
 *
 * The names of the directories in @login that the CLI loads what it runs
 * from: skills, plugins, hooks and the like.
 *
 * Returns: (transfer none) (nullable): a name, or %NULL past the last
 *
 * Since: 0.106.0
 */
const gchar *clawt_login_nth_loaded_dir(const gchar *provider,
                                        const gchar *login,
                                        guint        nth);

/**
 * clawt_login_plan_new: (skip)
 * @agent: the agent
 *
 * Reads the configuration only; no file is touched.
 *
 * Returns: (transfer full) (nullable): the plan, or %NULL for an agent
 *   whose CLI has no login clawtilla knows of
 *
 * Since: 0.100.0
 */
ClawtLoginPlan *clawt_login_plan_new(ClawtAgentConfig *agent);

/**
 * clawt_login_plan_ref: (skip)
 * @self: a plan
 *
 * Returns: (transfer full): @self
 *
 * Since: 0.100.0
 */
ClawtLoginPlan *clawt_login_plan_ref(ClawtLoginPlan *self);

/**
 * clawt_login_plan_unref:
 * @self: (transfer full): a plan
 *
 * Since: 0.100.0
 */
void clawt_login_plan_unref(ClawtLoginPlan *self);

/**
 * clawt_login_plan_prepare:
 * @self: a plan
 * @error: (out) (optional): return location for a #GError
 *
 * Makes the private directories and brings them up to date: the token
 * from whichever side has the newer one, and the live login's settings
 * files.  Disk work: call it on a worker.  An agent that is not signed in
 * is not an error.  Does nothing for a rehearsal's copy, whose login the
 * rehearsal seeds.
 *
 * Returns: %FALSE with @error set when the directories cannot be made
 *
 * Since: 0.100.0
 */
gboolean clawt_login_plan_prepare(ClawtLoginPlan  *self,
                                  GError         **error);

/**
 * clawt_login_plan_add_binds:
 * @self: a plan
 * @sandbox: the agent's box
 *
 * Binds the private directories where the CLI looks for its login, and
 * read-only over them the live login's skills, commands, hooks and the
 * like.  Never binds a live login writable, with one exception: Claude
 * Code's transcript directory for this agent's own workspace, so a
 * conversation started before the agent had a private login resumes.
 *
 * Since: 0.100.0
 */
void clawt_login_plan_add_binds(ClawtLoginPlan *self,
                                ClawtSandbox   *sandbox);

/**
 * clawt_login_private_path:
 * @config: the fleet configuration
 * @agent_id: the agent
 * @index: which of clawt_agent_confine_login_paths()
 * @login: that path
 *
 * Where the agent's own copy of @login is kept:
 * `<daemon.state_dir>/logins/<agent>/<index>-<name>`.  Deliberately not
 * under the agent's state directory, which its box has writable: from
 * there it could replace the directory with a link to the live login,
 * and the next box would bind that.
 *
 * Returns: (transfer full): the path
 *
 * Since: 0.100.0
 */
gchar *clawt_login_private_path(ClawtConfig *config,
                                const gchar *agent_id,
                                guint        index,
                                const gchar *login);

/**
 * clawt_login_private_root:
 * @config: the fleet configuration
 * @agent_id: (nullable): the agent, or %NULL for the directory above
 *   every agent's
 *
 * Returns: (transfer full): `<daemon.state_dir>/logins[/<agent>]`
 *
 * Since: 0.100.0
 */
gchar *clawt_login_private_root(ClawtConfig *config,
                                const gchar *agent_id);

/**
 * clawt_login_claude_state_without_servers:
 * @text: the contents of a `.claude.json`
 * @length: its length
 * @workspace: (nullable): keep only this project's entry; %NULL keeps all
 *
 * Returns: (transfer full): @text with every MCP server taken out, or an
 *   empty object when it cannot be read
 *
 * Since: 0.100.0
 */
gchar *clawt_login_claude_state_without_servers(const gchar *text,
                                                gsize        length,
                                                const gchar *workspace);

/**
 * clawt_login_merge_credential:
 * @provider: the agent's `model.provider`
 * @live: the live credential file's contents
 * @theirs: the agent's copy of it, which the agent can write
 * @error: (out) (optional): return location for a #GError
 *
 * What the live credential becomes when an agent's CLI has refreshed the
 * token.  @theirs is untrusted: only the members that are tokens or their
 * expiry are taken, only where @live already has one of the same type,
 * and none at all when the copy names another account.
 *
 * Returns: (transfer full) (nullable): the new contents; %NULL without
 *   @error when there is nothing to take, %NULL with @error when @theirs
 *   is refused
 *
 * Since: 0.100.0
 */
gchar *clawt_login_merge_credential(const gchar  *provider,
                                    const gchar  *live,
                                    const gchar  *theirs,
                                    GError      **error);

/**
 * clawt_login_sync_new: (skip)
 *
 * Starts the thread.
 *
 * Returns: (transfer full): the carrier, to be given to
 *   clawt_login_sync_free()
 *
 * Since: 0.100.0
 */
ClawtLoginSync *clawt_login_sync_new(void);

/**
 * clawt_login_sync_watch:
 * @self: the carrier
 * @plan: a prepared plan; replaces an earlier one for the same agent
 *
 * Since: 0.100.0
 */
void clawt_login_sync_watch(ClawtLoginSync *self, ClawtLoginPlan *plan);

/**
 * clawt_login_sync_unwatch:
 * @self: the carrier
 * @agent_id: the agent
 *
 * Returns once the thread has let go of the agent's files, so they can be
 * removed.
 *
 * Since: 0.100.0
 */
void clawt_login_sync_unwatch(ClawtLoginSync *self, const gchar *agent_id);

/**
 * clawt_login_sync_free:
 * @self: (transfer full): the carrier
 *
 * Carries what is waiting, stops the thread and joins it.
 *
 * Since: 0.100.0
 */
void clawt_login_sync_free(ClawtLoginSync *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtLoginPlan, clawt_login_plan_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtLoginSync, clawt_login_sync_free)

G_END_DECLS
