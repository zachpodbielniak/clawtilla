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
 * The session's start time (clawt_session_started_keep()) goes with
 * them: the next session's age counts from its own first turn.
 *
 * Disk and database work: call it from a worker thread, never the
 * daemon's loop.
 *
 * Returns: how many session rows were removed
 */
guint clawt_session_clear(const gchar *state_dir, GError **error);

/**
 * clawt_session_started_path:
 * @state_dir: an agent's state directory
 *
 * Where the daemon keeps when the agent's current session had its first
 * turn (`session.max_age_minutes`, VENTURE #225): `sessions/started-at`,
 * beside the session state it dates, so clearing one clears both.  One
 * line, a Unix time in seconds.  The daemon's file, not libreclaw's.
 *
 * Returns: (transfer full): the path
 *
 * Since: 0.86.0
 */
gchar *clawt_session_started_path(const gchar *state_dir);

/**
 * clawt_session_started_read:
 * @state_dir: an agent's state directory
 *
 * The session start time kept under @state_dir.  Reads the disk: call it
 * from a worker thread.
 *
 * Returns: a Unix time, or 0 when there is none or it does not read as
 *   a positive number
 *
 * Since: 0.86.0
 */
gint64 clawt_session_started_read(const gchar *state_dir);

/**
 * clawt_session_started_keep:
 * @state_dir: an agent's state directory
 * @started_at: when the session had its first turn, as a Unix time
 * @error: (nullable): return location for an error
 *
 * Keeps @started_at as the session's start, unless an older one is kept
 * already -- a first turn noted just after a daemon restart, before the
 * old time was read back, must not make the session young again.  The
 * write replaces the file whole (g_file_set_contents()).  `sessions/` is
 * made when missing; @state_dir is not, and its absence is
 * %G_FILE_ERROR_NOENT.  Reads and writes the disk: call it from a worker
 * thread.
 *
 * Returns: the start time now kept, the older of the two; 0 when it
 *   could not be written
 *
 * Since: 0.86.0
 */
gint64 clawt_session_started_keep(const gchar  *state_dir,
                                  gint64        started_at,
                                  GError      **error);

G_END_DECLS
