/*
 * clawt-usage-spent.c - What agents that are gone have spent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent's spending is counted from its own files, so removing the
 * files took the spending out of every total made from them: the day's
 * fleet cap, a project's month, the reports (VENTURE #1023).  A helper is
 * made for one piece of work and removed after it, which made that the
 * ordinary case.
 *
 * So the removal keeps the figures: `<state_dir>/spent/<id>.<time>/`,
 * laid out as an agent's state directory is, so every reader of one reads
 * it unchanged.  Only the usage rows, their tags and the media ledger are
 * in it; nothing that was said.  The time is that of the last thing it
 * paid for, which is what tells a second go at one removal (the daemon was
 * killed in the middle) from another agent given the same id later.
 *
 * An agent taken out of the fleet with its files left where they were, or
 * put aside by `agent forget`, is counted from those.
 */

#include "clawtilla.h"

#include <string.h>
#include <errno.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <sys/stat.h>

#include "usage/clawt-usage-private.h"

void
clawt_usage_spent_free(gpointer data)
{
	ClawtUsageSpent *spent = data;

	g_free(spent->agent_id);
	g_free(spent->dir);
	g_free(spent);
}

static gboolean
open_database(
	const gchar  *path,
	gint          flags,
	sqlite3     **db,
	GError      **error
){
	if (sqlite3_open_v2(path, db, flags, NULL) == SQLITE_OK) {
		sqlite3_busy_timeout(*db, 2000);
		return TRUE;
	}

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "opening %s: %s",
	            path, *db != NULL ? sqlite3_errmsg(*db) : "out of memory");
	sqlite3_close(*db);
	*db = NULL;
	return FALSE;
}

/* When the newest turn in @path was, 0 for none. */
static gboolean
last_turn(const gchar *path, gint64 *last, GError **error)
{
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	gint status;

	*last = 0;
	if (!open_database(path, SQLITE_OPEN_READONLY, &db, error))
		return FALSE;

	/* SQLITE_ERROR: no such table, a database that never saw a turn */
	status = sqlite3_prepare_v2(db, "SELECT MAX(recorded_at) FROM token_usage",
	                            -1, &stmt, NULL);
	if (status == SQLITE_OK && (status = sqlite3_step(stmt)) == SQLITE_ROW) {
		*last = sqlite3_column_int64(stmt, 0);
		status = SQLITE_DONE;
	}
	if (status != SQLITE_DONE && status != SQLITE_ERROR)
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "reading %s: %s",
		            path, sqlite3_errmsg(db));

	sqlite3_finalize(stmt);
	sqlite3_close(db);
	return status == SQLITE_DONE || status == SQLITE_ERROR;
}

/* When anything below @state_dir was last paid for, 0 for never. */
static gboolean
last_spent(const gchar *state_dir, gint64 *last, GError **error)
{
	g_autoptr(GPtrArray) paths = clawt_usage_database_paths(state_dir, error);
	g_autofree gchar *media = clawt_media_spend_path(state_dir);
	GStatBuf info;
	guint i;

	*last = 0;
	if (paths == NULL)
		return FALSE;

	for (i = 0; i < paths->len; i++) {
		const gchar *path = g_ptr_array_index(paths, i);
		gint64 one = 0;

		if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
			continue;
		if (!last_turn(path, &one, error))
			return FALSE;
		*last = MAX(*last, one);
	}

	/* A line file, only ever added to: its age is its last line's. */
	if (g_stat(media, &info) == 0 && info.st_size > 0)
		*last = MAX(*last, (gint64)info.st_mtime);

	return TRUE;
}

/* The columns of token_usage both databases have, as an SQL list. */
static gchar *
shared_columns(sqlite3 *db)
{
	sqlite3_stmt *stmt = NULL;
	gchar *columns = NULL;

	if (sqlite3_prepare_v2(db,
	        "SELECT group_concat('\"' || name || '\"') FROM "
	        "pragma_table_info('token_usage', 'main') WHERE name IN "
	        "(SELECT name FROM pragma_table_info('token_usage', 'old'))",
	        -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW)
		columns = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));

	sqlite3_finalize(stmt);
	return columns;
}

static gboolean
run_sql(sqlite3 *db, const gchar *sql, const gchar *path, GError **error)
{
	gchar *message = NULL;

	if (sqlite3_exec(db, sql, NULL, NULL, &message) == SQLITE_OK)
		return TRUE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "copying %s: %s",
	            path, message != NULL ? message : "unknown");
	sqlite3_free(message);
	return FALSE;
}

/* The usage rows of @from, ids and all, in a new database @to. */
static gboolean
keep_turns(const gchar *from, const gchar *to, GError **error)
{
	sqlite3 *db = NULL;
	gboolean ok;
	gchar *attach;

	/* libreclaw makes its own table, so its reader finds what it expects */
	{
		g_autoptr(LcDatabase) made = LC_DATABASE(lc_sqlite_database_new());

		if (!lc_database_open(made, to, error))
			return FALSE;
		lc_database_close(made);
	}

	if (!open_database(to, SQLITE_OPEN_READWRITE, &db, error))
		return FALSE;

	attach = sqlite3_mprintf("ATTACH %Q AS old", from);
	ok = run_sql(db, attach, from, error);
	sqlite3_free(attach);

	if (ok) {
		g_autofree gchar *columns = shared_columns(db);

		/* none: it never saw a turn, and has no such table */
		if (columns != NULL) {
			g_autofree gchar *copy = g_strdup_printf(
				"INSERT INTO main.token_usage (%s) SELECT %s FROM "
				"old.token_usage", columns, columns);

			ok = run_sql(db, copy, from, error);
		}
	}

	sqlite3_close(db);
	return ok;
}

/* Which work each of those turns was for. */
static gboolean
keep_tags(const gchar *from, const gchar *to, GError **error)
{
	sqlite3 *db = NULL;
	gboolean ok;
	gchar *copy;

	if (!g_file_test(from, G_FILE_TEST_EXISTS))
		return TRUE;
	if (!open_database(from, SQLITE_OPEN_READONLY, &db, error))
		return FALSE;

	copy = sqlite3_mprintf("VACUUM INTO %Q", to);
	ok = run_sql(db, copy, from, error);
	sqlite3_free(copy);
	sqlite3_close(db);
	return ok;
}

/* `<id>.<time>`, or FALSE. */
static gboolean
parse_name(const gchar *name, gchar **agent_id, gint64 *last)
{
	const gchar *dot = strrchr(name, '.');
	g_autofree gchar *id = NULL;

	if (dot == NULL ||
	    !g_ascii_string_to_signed(dot + 1, 10, 0, G_MAXINT64, last, NULL))
		return FALSE;

	id = g_strndup(name, dot - name);
	if (!clawt_is_valid_id(id))
		return FALSE;

	*agent_id = g_steal_pointer(&id);
	return TRUE;
}

/*
 * Whose files @name holds, below `agents/`, or %NULL: an agent's id, or
 * what `agent forget` moved it to, `<id>.discarded` or `<id>.2.discarded`.
 * No id has a dot in it.
 */
static gchar *
owner_of(const gchar *name)
{
	g_autofree gchar *id = g_strdup(name);

	if (g_str_has_suffix(id, ".discarded"))
		*strchr(id, '.') = '\0';

	return clawt_is_valid_id(id) ? (gchar *)g_steal_pointer(&id) : NULL;
}

/* What was kept, every one of them. */
static GPtrArray *
list_kept(const gchar *daemon_dir)
{
	g_autofree gchar *root = g_build_filename(daemon_dir, "spent", NULL);
	GPtrArray *kept = g_ptr_array_new_with_free_func(clawt_usage_spent_free);
	g_autoptr(GDir) dir = g_dir_open(root, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
		gchar *id = NULL;
		gint64 last = 0;
		ClawtUsageSpent *spent;

		if (!parse_name(name, &id, &last))
			continue;

		spent = g_new0(ClawtUsageSpent, 1);
		spent->agent_id = id;
		spent->dir = g_build_filename(root, name, NULL);
		spent->last = last;
		g_ptr_array_add(kept, spent);
	}

	return kept;
}

/*
 * Whether all @agent_id had paid for by @last is in @kept already.  With
 * @aside the files are ones put aside, and a later agent of that name may
 * have been kept since: only a copy up to the same moment is of these.
 */
static gboolean
is_kept(GPtrArray *kept, const gchar *agent_id, gint64 last, gboolean aside)
{
	guint i;

	for (i = 0; i < kept->len; i++) {
		ClawtUsageSpent *spent = g_ptr_array_index(kept, i);

		if ((aside ? spent->last == last : spent->last >= last) &&
		    strcmp(spent->agent_id, agent_id) == 0)
			return TRUE;
	}

	return FALSE;
}

gboolean
clawt_usage_spent_keep(
	const gchar  *daemon_dir,
	const gchar  *agent_id,
	const gchar  *state_dir,
	GError      **error
){
	g_autoptr(GPtrArray) kept = NULL;
	g_autoptr(GPtrArray) paths = NULL;
	g_autofree gchar *root = g_build_filename(daemon_dir, "spent", NULL);
	g_autofree gchar *name = NULL;
	g_autofree gchar *final = NULL;
	g_autofree gchar *partial = NULL;
	g_autofree gchar *media = clawt_media_spend_path(state_dir);
	gint64 last = 0;
	guint i;

	/* The tags of its last turns may still be on their way to the file. */
	clawt_usage_ledger_flush();

	if (!g_file_test(state_dir, G_FILE_TEST_IS_DIR))
		return TRUE;
	if (!last_spent(state_dir, &last, error))
		return FALSE;
	if (last == 0)
		return TRUE;

	kept = list_kept(daemon_dir);
	if (is_kept(kept, agent_id, last, FALSE))
		return TRUE;

	name = g_strdup_printf("%s.%" G_GINT64_FORMAT, agent_id, last);
	final = g_build_filename(root, name, NULL);
	partial = g_strconcat(final, ".partial", NULL);

	if (!clawt_ensure_dir(root, 0700, error) ||
	    !clawt_remove_tree(partial, root, error) ||
	    !clawt_ensure_dir(partial, 0700, error))
		return FALSE;

	paths = clawt_usage_database_paths(state_dir, error);
	if (paths == NULL)
		return FALSE;

	for (i = 0; i < paths->len; i++) {
		const gchar *from = g_ptr_array_index(paths, i);
		g_autofree gchar *from_dir = g_path_get_dirname(from);
		g_autofree gchar *base = g_path_get_basename(from_dir);
		g_autofree gchar *to_dir = g_build_filename(partial, base, NULL);
		g_autofree gchar *to = g_build_filename(to_dir, "libreclaw.db", NULL);
		g_autofree gchar *from_tags = clawt_usage_ledger_path_beside(from);
		g_autofree gchar *to_tags = clawt_usage_ledger_path_beside(to);

		if (!g_file_test(from, G_FILE_TEST_IS_REGULAR))
			continue;
		if (!clawt_ensure_dir(to_dir, 0700, error) ||
		    !keep_turns(from, to, error) ||
		    !keep_tags(from_tags, to_tags, error))
			return FALSE;
	}

	if (g_file_test(media, G_FILE_TEST_IS_REGULAR)) {
		g_autofree gchar *to = clawt_media_spend_path(partial);
		g_autofree gchar *text = NULL;
		gsize length = 0;

		if (!g_file_get_contents(media, &text, &length, error) ||
		    !g_file_set_contents_full(to, text, length,
		                              G_FILE_SET_CONTENTS_CONSISTENT, 0600,
		                              error))
			return FALSE;
	}

	/* Whole or not at all: a reader never finds half of it. */
	if (g_rename(partial, final) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "%s: %s", final,
		            g_strerror(errno));
		return FALSE;
	}

	return TRUE;
}

GPtrArray *
clawt_usage_spent_list(
	const gchar *daemon_dir,
	GPtrArray   *present,
	gint64       since
){
	GPtrArray *found = g_ptr_array_new_with_free_func(clawt_usage_spent_free);
	g_autoptr(GPtrArray) kept = NULL;
	g_autofree gchar *agents = NULL;
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	guint i;

	if (daemon_dir == NULL)
		return found;

	kept = list_kept(daemon_dir);
	for (i = 0; i < kept->len; i++) {
		ClawtUsageSpent *spent = g_ptr_array_index(kept, i);
		ClawtUsageSpent *copy;

		if (spent->last < since)
			continue;

		copy = g_new0(ClawtUsageSpent, 1);
		copy->agent_id = g_strdup(spent->agent_id);
		copy->dir = g_strdup(spent->dir);
		copy->last = spent->last;
		g_ptr_array_add(found, copy);
	}

	/* Out of the fleet, with its files left, or put aside. */
	agents = g_build_filename(daemon_dir, "agents", NULL);
	dir = g_dir_open(agents, 0, NULL);
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *path = g_build_filename(agents, name, NULL);
		g_autofree gchar *id = owner_of(name);
		g_autoptr(GError) error = NULL;
		ClawtUsageSpent *spent;
		gint64 last = 0;

		if (id == NULL ||
		    g_ptr_array_find_with_equal_func(present, path, g_str_equal,
		                                     NULL))
			continue;

		/* Nobody runs it, so nobody would mend it: not a reason to stop. */
		if (!last_spent(path, &last, &error)) {
			g_info("usage: what %s spent before it was removed is not "
			       "counted: %s", name, error->message);
			continue;
		}

		/* A removal that kept the figures and could not remove the files. */
		if (last == 0 || last < since ||
		    is_kept(kept, id, last, strcmp(id, name) != 0))
			continue;

		spent = g_new0(ClawtUsageSpent, 1);
		spent->agent_id = g_steal_pointer(&id);
		spent->dir = g_steal_pointer(&path);
		spent->last = last;
		g_ptr_array_add(found, spent);
	}

	return found;
}

void
clawt_usage_spent_append(
	const gchar *daemon_dir,
	GPtrArray   *state_dirs,
	gint64       since
){
	g_autoptr(GPtrArray) spent = clawt_usage_spent_list(daemon_dir, state_dirs,
	                                                    since);
	guint i;

	for (i = 0; i < spent->len; i++) {
		ClawtUsageSpent *one = g_ptr_array_index(spent, i);

		g_ptr_array_add(state_dirs, g_steal_pointer(&one->dir));
	}
}
