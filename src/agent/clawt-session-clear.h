/*
 * clawt-session-clear.h - Forgetting an agent's conversations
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

/**
 * clawt_session_clear_rows:
 * @db_path: an agent's libreclaw database, as clawt_usage_database_path()
 *   names it
 * @error: (nullable): return location for an error
 *
 * Removes every session row from @db_path, through libreclaw's own API.
 * The database itself stays: it is also the agent's usage ledger.  The
 * agent must be stopped -- it holds the same file open.
 *
 * Returns: how many rows were removed; 0 when there is no database
 */
guint clawt_session_clear_rows(const gchar *db_path, GError **error);

/**
 * clawt_session_clear:
 * @state_dir: an agent's state directory
 * @error: (nullable): return location for an error
 *
 * Forgets every conversation the agent would resume, from both places
 * libreclaw restores one: the rows in `sessions/libreclaw.db` and the
 * file `sessions/sessions.yaml`.  Nothing is moved aside and the
 * database is kept, so its usage rows and their numbering go on.  The
 * agent must be stopped.
 *
 * Returns: how many session rows were removed
 */
guint clawt_session_clear(const gchar *state_dir, GError **error);

G_END_DECLS
