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
	GError *local = NULL;
	guint cleared;

	g_return_val_if_fail(state_dir != NULL, 0);

	db_path = clawt_usage_database_path(state_dir);
	yaml = g_build_filename(state_dir, "sessions", "sessions.yaml", NULL);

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
	}

	return cleared;
}
