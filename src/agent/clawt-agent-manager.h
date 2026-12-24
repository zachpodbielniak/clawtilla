/*
 * clawt-agent-manager.h - The fleet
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
#include "agent/clawt-agent.h"
#include "config/clawt-config.h"
#include "memory/clawt-memory-scopes.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_AGENT_MANAGER (clawt_agent_manager_get_type())

G_DECLARE_FINAL_TYPE(ClawtAgentManager, clawt_agent_manager,
                     CLAWT, AGENT_MANAGER, GObject)

/**
 * clawt_agent_manager_new:
 * @config: (transfer none): the configuration
 *
 * Returns: (transfer full): a new #ClawtAgentManager
 */
ClawtAgentManager *clawt_agent_manager_new(ClawtConfig *config);

/**
 * clawt_agent_manager_load:
 * @self: a #ClawtAgentManager
 * @error: (out) (optional): return location for a #GError
 *
 * Reconciles the fleet against the configuration: agents that are new
 * are built, agents that are gone are stopped and dropped, and agents
 * that remain keep running with their settings refreshed.
 *
 * Deliberately not a rebuild.  It used to empty the fleet and construct
 * everything afresh, so adding one agent destroyed the live object --
 * runtime, computer and link -- of every other agent already working.
 *
 * Unless clawt_agent_manager_set_open_deferred() is on, the new agents'
 * mailboxes and memory stores are read whole before this returns, side
 * by side on worker threads (VENTURE #718), with ::load-progress
 * emitted on this thread as each agent's land.
 *
 * Returns: %TRUE on success
 */
gboolean clawt_agent_manager_load(ClawtAgentManager  *self,
                                  GError            **error);

/**
 * clawt_agent_manager_set_config:
 * @self: a #ClawtAgentManager
 * @config: (transfer none): the fleet configuration
 *
 * Points the manager at a newly loaded configuration.
 *
 * Needed because the manager holds its own reference: without this, a
 * reload swapped the daemon's configuration while the manager kept
 * reading the old one for ever, so nothing a reload changed ever reached
 * the fleet.
 */
void clawt_agent_manager_set_config(ClawtAgentManager *self,
                                    ClawtConfig       *config);

/**
 * clawt_agent_manager_list:
 * @self: a #ClawtAgentManager
 *
 * Returns: (transfer none) (element-type ClawtAgent): every agent,
 *   in configuration order
 */
/**
 * clawt_agent_manager_get_config:
 * @self: a #ClawtAgentManager
 *
 * The fleet configuration the manager built its agents from.
 *
 * Returns: (transfer none) (nullable): the configuration
 */
ClawtConfig *clawt_agent_manager_get_config(ClawtAgentManager *self);

GPtrArray *clawt_agent_manager_list(ClawtAgentManager *self);

/**
 * clawt_agent_manager_get:
 * @self: a #ClawtAgentManager
 * @agent_id: (nullable): an agent id
 *
 * Returns: (transfer none) (nullable): the agent, or %NULL
 */
ClawtAgent *clawt_agent_manager_get(ClawtAgentManager *self,
                                    const gchar       *agent_id);

/**
 * clawt_agent_manager_get_chief_of_staff:
 * @self: a #ClawtAgentManager
 *
 * Returns: (transfer none) (nullable): the agent work addressed to the
 *   fleet goes to, or %NULL if none is designated
 */
ClawtAgent *clawt_agent_manager_get_chief_of_staff(ClawtAgentManager *self);

/**
 * clawt_agent_manager_start_all:
 * @self: a #ClawtAgentManager
 *
 * Starts every agent marked autostart.
 *
 * One agent failing to start does not stop the others: a fleet where a
 * single misconfigured agent prevents the rest from running would be worse
 * than one that starts nine of ten and says which failed.
 *
 * Returns: how many started
 */
guint clawt_agent_manager_start_all(ClawtAgentManager *self);

/**
 * clawt_agent_manager_stop_all:
 * @self: a #ClawtAgentManager
 *
 * Stops every running agent, all at once: it takes as long as the
 * slowest of them, not as long as all of them.
 */
void clawt_agent_manager_stop_all(ClawtAgentManager *self);

/**
 * clawt_agent_manager_set_open_deferred:
 * @self: a #ClawtAgentManager
 * @deferred: whether an agent built from now on opens its files off the
 *   calling thread
 *
 * When set, clawt_agent_manager_load() builds each agent it adds with
 * a mailbox from clawt_mailbox_new_deferred() and a memory store that
 * opens on first use, so adding an agent while the daemon serves reads
 * and writes no file on the daemon's context (VENTURE #416).  Off by
 * default, and off for the load at daemon start, where what an agent's
 * files hold must be there before turns are recovered and tasks are
 * reconciled.
 *
 * Since: 0.87.0
 */
void clawt_agent_manager_set_open_deferred(ClawtAgentManager *self,
                                           gboolean           deferred);

/**
 * clawt_agent_manager_set_state_dir:
 * @self: a #ClawtAgentManager
 * @state_dir: where mailboxes and per-agent state live
 *
 * Sets where per-agent state is kept.  Must be called before
 * clawt_agent_manager_load().
 */
void clawt_agent_manager_set_state_dir(ClawtAgentManager *self,
                                       const gchar       *state_dir);

/**
 * clawt_agent_manager_get_memory_scopes:
 * @self: a #ClawtAgentManager
 *
 * The team and fleet memory databases this fleet shares.
 *
 * Held here rather than on each agent because there is one of each per
 * *fleet*, and forty agents each opening `fleet.db` would be forty
 * connections and forty page caches disagreeing about what was just
 * written.
 *
 * Returns: (transfer none): the shared scopes
 */
ClawtMemoryScopes *clawt_agent_manager_get_memory_scopes(
    ClawtAgentManager *self);

/**
 * clawt_agent_manager_memory_write_store:
 * @self: a #ClawtAgentManager
 * @agent_id: whose memory is being written
 * @error: (out) (optional): return location for a #GError
 *
 * Where a memory this agent forms lands, per its `memories.scope`.
 *
 * The scope decides which *file* is opened, so an agent that may not
 * write to the fleet's memories cannot -- there is no query to get
 * wrong.  Refuses, saying which, when the agent asked for team scope and
 * is on no team: writing it to the agent's own store instead would leave
 * it believing it had shared something nobody else can see.
 *
 * Returns: (transfer none) (nullable): the store, or %NULL
 */
ClawtMemoryStore *clawt_agent_manager_memory_write_store(
    ClawtAgentManager  *self,
    const gchar        *agent_id,
    GError            **error);

/**
 * clawt_agent_manager_memory_store_for_scope:
 * @self: a #ClawtAgentManager
 * @agent_id: whose view of the scope
 * @scope: which database: the agent's own, its team's or the fleet's
 *
 * One database this agent can see, for reading its journal.  A shared
 * scope is never brought into being by asking, and an agent on no team
 * has no team database.
 *
 * Returns: (transfer none) (nullable): the store, or %NULL when there is
 *   none
 */
ClawtMemoryStore *clawt_agent_manager_memory_store_for_scope(
    ClawtAgentManager *self,
    const gchar       *agent_id,
    ClawtMemoryScope   scope);

/**
 * clawt_agent_manager_memory_search:
 * @self: a #ClawtAgentManager
 * @agent_id: whose view of the fleet's memories
 * @query: (nullable): what to look for, or %NULL to list recent ones
 * @category: (nullable): narrow to one category
 * @pinned_only: only the pinned ones; ignored when @query is set
 * @limit: how many at most, 0 for a sensible default
 *
 * Every memory this agent may read, from every scope it is entitled to.
 *
 * Its own, its team's and the fleet's, narrowest first -- and nothing
 * else, because nothing else was opened.
 *
 * Returns: (transfer full) (element-type ClawtMemory): the memories
 */
GPtrArray *clawt_agent_manager_memory_search(ClawtAgentManager *self,
                                             const gchar       *agent_id,
                                             const gchar       *query,
                                             const gchar       *category,
                                             gboolean           pinned_only,
                                             guint              limit);

G_END_DECLS
