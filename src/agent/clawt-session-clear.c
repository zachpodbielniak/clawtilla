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

#include <errno.h>
#include <glib/gstdio.h>

guint
clawt_session_clear_rows(const gchar *db_path, GError **error)
{
	g_autoptr(LcDatabase) db = NULL;
	GPtrArray *rows;
	guint cleared = 0;
	guint i;

	g_return_val_if_fail(db_path != NULL, 0);

	if (!g_file_test(db_path, G_FILE_TEST_EXISTS))
		return 0;

	db = LC_DATABASE(lc_sqlite_database_new());

	if (!lc_database_open(db, db_path, error))
		return 0;

	rows = lc_database_load_sessions(db, NULL);

	for (i = 0; rows != NULL && i < rows->len; i++) {
		LcDbSession *row = g_ptr_array_index(rows, i);

		if (lc_database_remove_session(db, row->session_key, NULL))
			cleared++;
	}

	g_clear_pointer(&rows, g_ptr_array_unref);
	lc_database_close(db);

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
	if (g_unlink(yaml) != 0 && errno != ENOENT) {
		int saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "could not remove %s: %s", yaml, g_strerror(saved));
		return cleared;
	}

	/* And when the dropped session started: the next one has its own. */
	if (g_unlink(started) != 0 && errno != ENOENT) {
		int saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "could not remove %s: %s", started, g_strerror(saved));
	}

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

	if (!g_file_get_contents(path, &text, NULL, NULL))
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

	if (g_mkdir(dir, 0700) != 0 && errno != EEXIST) {
		int saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "could not create %s: %s", dir, g_strerror(saved));
		return 0;
	}

	line = g_strdup_printf("%" G_GINT64_FORMAT "\n", started_at);

	if (!g_file_set_contents_full(path, line, -1,
	                              G_FILE_SET_CONTENTS_CONSISTENT, 0600,
	                              error))
		return 0;

	return started_at;
}
