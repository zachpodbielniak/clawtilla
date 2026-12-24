/*
 * clawt-agent-store.h - What the daemon alone keeps for an agent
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

G_BEGIN_DECLS

/*
 * An agent's box binds its state directory, `<state_dir>/agents/<id>`,
 * writable: libreclaw keeps its sessions there.  What only the daemon
 * writes -- the mailbox, the memory store, the usage ledgers, the media
 * spend and the name an agent has in VENTURE -- is in
 * `<state_dir>/stores/<id>` instead, which no box holds (VENTURE #1021,
 * #1022).
 *
 * The files were in the state directory before 0.105.0.  They are moved
 * the first time anything opens one (clawt_agent_store_ready()).
 */

/**
 * clawt_agent_store_root:
 * @state_root: the daemon's state directory
 *
 * The directory every agent's store is in.
 *
 * Returns: (transfer full): `<state_root>/stores`
 *
 * Since: 0.105.0
 */
gchar *clawt_agent_store_root(const gchar *state_root);

/**
 * clawt_agent_store_dir:
 * @state_root: the daemon's state directory
 * @agent_id: the agent
 *
 * Returns: (transfer full): `<state_root>/stores/<agent_id>`
 *
 * Since: 0.105.0
 */
gchar *clawt_agent_store_dir(const gchar *state_root, const gchar *agent_id);

/**
 * clawt_agent_store_dir_beside:
 * @agent_state_dir: an agent's state directory
 *   (clawt_config_agent_state_dir())
 *
 * The store that goes with a state directory.  A pure function of the
 * path, so the CLI, which has no daemon to ask, finds the same one.
 *
 * Returns: (transfer full): `<X>/stores/<id>` for `<X>/agents/<id>`, and
 *   a copy of @agent_state_dir for a directory that is not in an
 *   `agents` directory
 *
 * Since: 0.105.0
 */
gchar *clawt_agent_store_dir_beside(const gchar *agent_state_dir);

/**
 * clawt_agent_store_ledger_path:
 * @db_path: a `libreclaw.db`, in an agent's `sessions` directory or in one
 *   a reset moved aside
 *
 * Where the labels of the turns recorded in @db_path are kept.
 *
 * Returns: (transfer full): `<X>/stores/<id>/ledger/<directory>.db` for
 *   `<X>/agents/<id>/<directory>/libreclaw.db`, and
 *   `clawtilla-ledger.db` beside @db_path for any other
 *
 * Since: 0.105.0
 */
gchar *clawt_agent_store_ledger_path(const gchar *db_path);

/**
 * clawt_agent_store_ready:
 * @path: a file in an agent's store
 * @error: (nullable): return location for a #GError
 *
 * Makes the store @path is in, and moves into it what an older clawtilla
 * kept in the agent's state directory.  Called by whatever is about to
 * open @path, on the thread that opens it; any number of times.
 *
 * The files are copied, so nothing that still has an old one open reaches
 * the new one, and removed from the state directory once the copies are
 * on disk.  A daemon that dies on the way does it again or finishes it.
 * Once a store has been made, the agent's state directory is never read
 * for these files again: one found there is named in a warning.
 *
 * A file that is a link, that has a second hard link or that is not a
 * regular file is not taken: the call fails, naming it, and nothing is
 * moved, since an agent could have put it there to be handed another's.
 *
 * Does nothing for a @path that is not in a store.
 *
 * Returns: %TRUE when @path may be opened or created
 *
 * Since: 0.105.0
 */
gboolean clawt_agent_store_ready(const gchar *path, GError **error);

/**
 * clawt_agent_store_adopt:
 * @agent_state_dir: the state directory of an agent nobody runs
 * @error: (nullable): return location for a #GError
 *
 * For an agent that was taken out of the fleet, or put aside, before the
 * stores were made: moves what @agent_state_dir still holds into a store,
 * as clawt_agent_store_ready() does.  Makes none for a directory with
 * nothing of the kind in it, or with a store already.
 *
 * Returns: %FALSE when there was something and it was not taken
 *
 * Since: 0.105.0
 */
gboolean clawt_agent_store_adopt(const gchar  *agent_state_dir,
                                 GError      **error);

/**
 * clawt_agent_store_ledger_ready:
 * @ledger_path: from clawt_agent_store_ledger_path()
 * @error: (nullable): return location for a #GError
 *
 * clawt_agent_store_ready() for a ledger about to be written, and its
 * directory made.  Refuses when neither the store nor the sessions the
 * ledger describes are there: a label for an agent that has been removed
 * must not bring its directory back.
 *
 * Returns: %TRUE when the ledger may be opened for writing
 *
 * Since: 0.105.0
 */
gboolean clawt_agent_store_ledger_ready(const gchar  *ledger_path,
                                        GError      **error);

/**
 * clawt_agent_store_ledger_follow:
 * @from: a sessions directory that has been renamed
 * @to: its new name, in the same state directory
 * @error: (nullable): return location for a #GError
 *
 * Renames the ledger that goes with @from to go with @to.  Does nothing
 * when there is none, or when it moved with the directory.
 *
 * Returns: %TRUE when the ledger, if there is one, goes with @to
 *
 * Since: 0.105.0
 */
gboolean clawt_agent_store_ledger_follow(const gchar  *from,
                                         const gchar  *to,
                                         GError      **error);

G_END_DECLS
