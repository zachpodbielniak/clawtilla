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

#include "agent/clawt-agent-store.h"
#include "usage/clawt-agent-db.h"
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

/* The first of several failures is the one that is told. */
static void
note_failure(GError **first, GError *error)
{
	if (first != NULL && *first == NULL)
		*first = error;
	else
		g_error_free(error);
}

/*
 * When anything below @state_dir was last paid for, 0 for never.  One
 * history that cannot be read leaves the others counted: @error is then
 * set and the answer FALSE, and @last is what the rest say.
 */
static gboolean
last_spent(const gchar *state_dir, gint64 *last, GError **error)
{
	g_autoptr(GPtrArray) paths = clawt_usage_database_paths(state_dir, error);
	g_autofree gchar *media = clawt_media_spend_path(state_dir);
	GError *first = NULL;
	GStatBuf info;
	guint i;

	*last = 0;
	if (paths == NULL)
		return FALSE;

	for (i = 0; i < paths->len; i++) {
		GError *local = NULL;
		gint64 one = 0;

		if (clawt_agent_db_last_turn(g_ptr_array_index(paths, i), &one,
		                             &local))
			*last = MAX(*last, one);
		else
			note_failure(&first, local);
	}

	/* A line file, only ever added to: its age is its last line's. */
	if (g_stat(media, &info) == 0 && info.st_size > 0)
		*last = MAX(*last, (gint64)info.st_mtime);

	if (first == NULL)
		return TRUE;

	g_propagate_error(error, first);
	return FALSE;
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

static void
bind_text(sqlite3_stmt *stmt, gint at, const gchar *text)
{
	if (text != NULL)
		sqlite3_bind_text(stmt, at, text, -1, SQLITE_TRANSIENT);
	else
		sqlite3_bind_null(stmt, at);
}

/*
 * The usage rows of @from, ids and all, in a new database @to.
 *
 * Read as every other reader reads a file the agent can write
 * (clawt-agent-db.h), and written row by row: attaching it would have
 * opened it with SQLite's own file layer, links and mappings included.
 */
static gboolean
keep_turns(const gchar *from, const gchar *to, GError **error)
{
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) local = NULL;
	sqlite3_stmt *stmt = NULL;
	sqlite3 *db = NULL;
	gboolean ok;
	guint i;

	rows = clawt_agent_db_read_usage(from, 0, &local);
	if (rows == NULL) {
		if (local == NULL)
			return TRUE;
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	/* libreclaw makes its own table, so its reader finds what it expects */
	{
		g_autoptr(LcDatabase) made = LC_DATABASE(lc_sqlite_database_new());

		if (!lc_database_open(made, to, error))
			return FALSE;
		lc_database_close(made);
	}

	if (!open_database(to, SQLITE_OPEN_READWRITE, &db, error))
		return FALSE;

	ok = run_sql(db, "BEGIN", to, error);
	if (ok && sqlite3_prepare_v2(db,
	        "INSERT INTO token_usage (id, recorded_at, session_key, channel, "
	        "room, provider, model, input_tokens, output_tokens, "
	        "cost_usd_micros, provider_session, provider_total_micros) "
	        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)",
	        -1, &stmt, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "copying %s: %s",
		            from, sqlite3_errmsg(db));
		ok = FALSE;
	}

	for (i = 0; ok && i < rows->len; i++) {
		LcDbTokenUsage *row = g_ptr_array_index(rows, i);

		sqlite3_bind_int64(stmt, 1, row->id);
		sqlite3_bind_int64(stmt, 2, row->recorded_at);
		bind_text(stmt, 3, row->session_key);
		bind_text(stmt, 4, row->channel);
		bind_text(stmt, 5, row->room);
		bind_text(stmt, 6, row->provider);
		bind_text(stmt, 7, row->model);
		sqlite3_bind_int64(stmt, 8, row->input_tokens);
		sqlite3_bind_int64(stmt, 9, row->output_tokens);
		sqlite3_bind_int64(stmt, 10, row->cost_usd_micros);
		bind_text(stmt, 11, row->provider_session);
		/* -1 is what a row that never had one is read as */
		if (row->provider_total_micros >= 0)
			sqlite3_bind_int64(stmt, 12, row->provider_total_micros);
		else
			sqlite3_bind_null(stmt, 12);

		if (sqlite3_step(stmt) != SQLITE_DONE) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "copying %s: %s", from, sqlite3_errmsg(db));
			ok = FALSE;
		}
		sqlite3_reset(stmt);
	}

	sqlite3_finalize(stmt);
	ok = ok && run_sql(db, "COMMIT", to, error);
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
	GError *first = NULL;
	GError *local = NULL;
	gint64 last = 0;
	guint i;

	/* The tags of its last turns may still be on their way to the file. */
	clawt_usage_ledger_flush();

	if (!g_file_test(state_dir, G_FILE_TEST_IS_DIR))
		return TRUE;

	/*
	 * From here one part that cannot be read is told of at the end, and
	 * costs only itself: the files are about to go, so what is not taken
	 * now is not taken.
	 */
	if (!clawt_agent_store_adopt(state_dir, &local))
		note_failure(&first, g_steal_pointer(&local));
	if (!last_spent(state_dir, &last, &local))
		note_failure(&first, g_steal_pointer(&local));

	kept = list_kept(daemon_dir);
	if (last == 0 || is_kept(kept, agent_id, last, FALSE)) {
		if (first == NULL)
			return TRUE;
		g_propagate_error(error, first);
		return FALSE;
	}

	name = g_strdup_printf("%s.%" G_GINT64_FORMAT, agent_id, last);
	final = g_build_filename(root, name, NULL);
	partial = g_strconcat(final, ".partial", NULL);

	if (!clawt_ensure_dir(root, 0700, &local) ||
	    !clawt_remove_tree(partial, root, &local) ||
	    !clawt_ensure_dir(partial, 0700, &local) ||
	    (paths = clawt_usage_database_paths(state_dir, &local)) == NULL) {
		g_clear_error(&first);
		g_propagate_error(error, local);
		return FALSE;
	}

	for (i = 0; i < paths->len; i++) {
		const gchar *from = g_ptr_array_index(paths, i);
		g_autofree gchar *from_dir = g_path_get_dirname(from);
		g_autofree gchar *base = g_path_get_basename(from_dir);
		g_autofree gchar *to_dir = g_build_filename(partial, base, NULL);
		g_autofree gchar *to = g_build_filename(to_dir, "libreclaw.db", NULL);
		g_autofree gchar *from_tags = clawt_usage_ledger_path_beside(from);
		g_autofree gchar *to_tags = clawt_usage_ledger_path_beside(to);

		if (!g_file_test(from, G_FILE_TEST_EXISTS))
			continue;
		if (!clawt_ensure_dir(to_dir, 0700, &local) ||
		    !keep_turns(from, to, &local)) {
			note_failure(&first, g_steal_pointer(&local));
			continue;
		}
		/* A turn whose work is not known is still a turn. */
		if (!keep_tags(from_tags, to_tags, &local))
			note_failure(&first, g_steal_pointer(&local));
	}

	if (g_file_test(media, G_FILE_TEST_IS_REGULAR)) {
		g_autofree gchar *to = clawt_media_spend_path(partial);
		g_autofree gchar *text = NULL;
		gsize length = 0;

		if (!g_file_get_contents(media, &text, &length, &local) ||
		    !g_file_set_contents_full(to, text, length,
		                              G_FILE_SET_CONTENTS_CONSISTENT, 0600,
		                              &local))
			note_failure(&first, g_steal_pointer(&local));
	}

	/* Whole or not at all: a reader never finds half of it. */
	if (g_rename(partial, final) != 0) {
		gint saved = errno;

		g_clear_error(&first);
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "%s: %s", final,
		            g_strerror(saved));
		return FALSE;
	}

	if (first == NULL)
		return TRUE;
	g_propagate_error(error, first);
	return FALSE;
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

		/*
		 * One taken out of the fleet before 0.105.0 has its ledgers and
		 * its media spend in its state directory still, and no start of
		 * its own will ever move them.
		 *
		 * Nobody runs it, so nobody would mend it: what cannot be read is
		 * not a reason to stop, nor to leave out the rest.
		 */
		if (!clawt_agent_store_adopt(path, &error)) {
			g_info("usage: the media spend and the tags of %s are not "
			       "counted: %s", name, error->message);
			g_clear_error(&error);
		}
		if (!last_spent(path, &last, &error))
			g_info("usage: not all %s spent before it was removed is "
			       "counted: %s", name, error->message);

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
