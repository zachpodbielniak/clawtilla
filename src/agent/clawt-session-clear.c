/*
 * clawt-session-clear.c - Forgetting an agent's conversations
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "agent/clawt-session-clear.h"
#include "usage/clawt-agent-db.h"

#include <string.h>
#include <glib/gstdio.h>
#include <sqlite3.h>

/*
 * The rows libreclaw resumes from are the active ones, and it forgets a
 * session by making its row inactive (lc_database_remove_session()).
 * Done here in SQL rather than through libreclaw's API: that opens the
 * file the ordinary way, and it is the agent's to write
 * (clawt-agent-db.h).
 */
guint
clawt_session_clear_rows(const gchar *db_path, GError **error)
{
	sqlite3_stmt *stmt = NULL;
	sqlite3 *db;
	guint cleared = 0;
	gint rc;

	g_return_val_if_fail(db_path != NULL, 0);

	db = clawt_agent_db_open(db_path, TRUE, error);
	if (db == NULL)
		return 0;

	rc = sqlite3_prepare_v2(db, "UPDATE sessions SET active = 0 "
	                            "WHERE active = 1", -1, &stmt, NULL);

	/* No such table is a database no session was ever kept in. */
	if (rc == SQLITE_ERROR &&
	    strstr(sqlite3_errmsg(db), "no such table") != NULL) {
		clawt_agent_db_close(db);
		return 0;
	}

	if (rc == SQLITE_OK && sqlite3_step(stmt) == SQLITE_DONE)
		cleared = (guint)sqlite3_changes(db);
	else
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s: its sessions were not forgotten: %s", db_path,
		            sqlite3_errmsg(db));

	sqlite3_finalize(stmt);
	clawt_agent_db_close(db);

	return cleared;
}

guint
clawt_session_clear(const gchar *state_dir, GError **error)
{
	g_autofree gchar *db_path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *started = NULL;
	GError *local = NULL;
	guint cleared;

	g_return_val_if_fail(state_dir != NULL, 0);

	db_path = clawt_usage_database_path(state_dir);
	yaml = g_build_filename(state_dir, "sessions", "sessions.yaml", NULL);
	started = clawt_session_started_path(state_dir);

	cleared = clawt_session_clear_rows(db_path, &local);

	if (local != NULL) {
		g_propagate_error(error, local);
		return cleared;
	}

	/* The other place libreclaw restores a session from. */
	if (!clawt_beneath_remove(state_dir, yaml, FALSE, error))
		return cleared;

	/* And when the dropped session started: the next one has its own. */
	clawt_beneath_remove(state_dir, started, FALSE, error);

	return cleared;
}

gchar *
clawt_session_started_path(const gchar *state_dir)
{
	g_return_val_if_fail(state_dir != NULL, NULL);

	return g_build_filename(state_dir, "sessions", "started-at", NULL);
}

gint64
clawt_session_started_read(const gchar *state_dir)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	gchar *end = NULL;
	gint64 value;

	g_return_val_if_fail(state_dir != NULL, 0);

	path = clawt_session_started_path(state_dir);

	if (!clawt_beneath_read(state_dir, path, FALSE, 64, &text, NULL, NULL))
		return 0;

	/* One number and nothing else but the newline; anything else is none. */
	value = g_ascii_strtoll(g_strstrip(text), &end, 10);
	if (end == NULL || *end != '\0' || end == text || value <= 0)
		return 0;

	return value;
}

gint64
clawt_session_started_keep(const gchar  *state_dir,
                           gint64        started_at,
                           GError      **error)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) local = NULL;
	gint64 kept;

	g_return_val_if_fail(state_dir != NULL, 0);
	g_return_val_if_fail(started_at > 0, 0);

	/* An older start already kept wins: it is the session's real age. */
	kept = clawt_session_started_read(state_dir);
	if (kept > 0 && kept <= started_at)
		return kept;

	path = clawt_session_started_path(state_dir);
	dir = g_path_get_dirname(path);

	/*
	 * The state directory itself is never made here: gone, the agent
	 * was removed (or its fleet torn down) after this was asked for,
	 * and a write would only leave an orphan directory behind.
	 */
	if (!g_file_test(state_dir, G_FILE_TEST_IS_DIR)) {
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT,
		            "%s is gone", state_dir);
		return 0;
	}

	line = g_strdup_printf("%" G_GINT64_FORMAT "\n", started_at);

	if (!clawt_beneath_mkdir(state_dir, dir, FALSE, 0700, &local) ||
	    !clawt_beneath_write(state_dir, path, FALSE, line, -1, 0600,
	                         &local)) {
		/*
		 * Gone since the look above is the same answer as gone before
		 * it.  The other spelling of "not there" reached the caller as a
		 * fault, and a removal that was under way was warned about.
		 */
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_NOENT,
			            "%s went away", dir);
		else
			g_propagate_error(error, g_steal_pointer(&local));
		return 0;
	}

	return started_at;
}
