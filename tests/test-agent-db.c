/*
 * test-agent-db.c - Reading a database an agent can write
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What the daemon reads of `sessions/libreclaw.db` while a libreclaw has
 * it open, and what it does with one an agent has tampered with
 * (VENTURE #1021, #1022).
 */

#include <clawtilla.h>

#include <fcntl.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <sqlite3.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent/clawt-session-clear.h"
#include "usage/clawt-agent-db.h"
#include "clawt-test-util.h"

typedef struct {
	gchar *root;
	gchar *state;      /* <root>/agents/box */
	gchar *sessions;
	gchar *db;
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	(void)data;

	f->root = g_dir_make_tmp("clawt-agent-db-XXXXXX", NULL);
	f->state = g_build_filename(f->root, "agents", "box", NULL);
	f->sessions = g_build_filename(f->state, "sessions", NULL);
	f->db = g_build_filename(f->sessions, "libreclaw.db", NULL);
	g_assert_cmpint(g_mkdir_with_parents(f->sessions, 0700), ==, 0);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;

	clawt_test_remove_tree(f->root);
	g_free(f->root);
	g_free(f->state);
	g_free(f->sessions);
	g_free(f->db);
}

static void
must(sqlite3 *db, const gchar *sql)
{
	gchar *message = NULL;

	if (sqlite3_exec(db, sql, NULL, NULL, &message) != SQLITE_OK)
		g_error("%s: %s", sql, message);
}

/* The tables as libreclaw makes them, by libreclaw. */
static void
make_database(const gchar *path)
{
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;

	g_assert_true(lc_database_open(db, path, &error));
	g_assert_no_error(error);
	lc_database_close(db);
}

static sqlite3 *
open_writer(const gchar *path)
{
	sqlite3 *db = NULL;

	g_assert_cmpint(sqlite3_open(path, &db), ==, SQLITE_OK);
	sqlite3_busy_timeout(db, 200);
	must(db, "PRAGMA journal_mode=WAL");
	return db;
}

static void
add_turns(sqlite3 *db, guint from, guint n)
{
	guint i;

	for (i = from; i < from + n; i++) {
		g_autofree gchar *sql = g_strdup_printf(
			"INSERT INTO token_usage (id, recorded_at, session_key, "
			"channel, room, provider, model, input_tokens, "
			"output_tokens, cost_usd_micros) VALUES "
			"(%u, %u, 'k', 'c', 'r', 'p', 'm', 10, 20, 100)",
			i, 1000 + i);

		must(db, sql);
	}
}

/* A child that keeps a WAL database open, as libreclaw does. */
typedef struct {
	pid_t pid;
	gint  go;       /* a byte here: do the next thing */
	gint  ready;    /* a byte from here: it is done */
} Writer;

static void
step(Writer *writer, gchar what)
{
	gchar answer = 0;

	g_assert_cmpint(write(writer->go, &what, 1), ==, 1);
	g_assert_cmpint(read(writer->ready, &answer, 1), ==, 1);
	g_assert_cmpint(answer, ==, what);
}

static void
start_writer(Writer *writer, const gchar *path)
{
	gint in[2];
	gint out[2];

	g_assert_cmpint(pipe(in), ==, 0);
	g_assert_cmpint(pipe(out), ==, 0);

	writer->pid = fork();
	g_assert_cmpint(writer->pid, >=, 0);

	if (writer->pid == 0) {
		sqlite3 *db;
		guint next = 1;
		gchar what;

		close(in[1]);
		close(out[0]);
		db = open_writer(path);
		must(db, "PRAGMA wal_autocheckpoint=0");

		while (read(in[0], &what, 1) == 1) {
			if (what == 'a') {
				add_turns(db, next, 5);
				next += 5;
			} else if (what == 'c') {
				/* Whatever a reader leaves it is what it does. */
				sqlite3_wal_checkpoint_v2(db, NULL,
				                          SQLITE_CHECKPOINT_RESTART,
				                          NULL, NULL);
			}
			if (write(out[1], &what, 1) != 1)
				break;
		}
		_exit(0);
	}

	close(in[0]);
	close(out[1]);
	writer->go = in[1];
	writer->ready = out[0];
}

static void
stop_writer(Writer *writer)
{
	gint status;

	close(writer->go);
	close(writer->ready);
	g_assert_cmpint(waitpid(writer->pid, &status, 0), ==, writer->pid);
}

static void
assert_turns(const gchar *path, guint n)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) rows = clawt_agent_db_read_usage(path, 0, &error);
	guint i;

	g_assert_no_error(error);
	g_assert_nonnull(rows);
	g_assert_cmpuint(rows->len, ==, n);

	/* Newest first, and whole. */
	for (i = 0; i < n; i++) {
		LcDbTokenUsage *row = g_ptr_array_index(rows, i);

		g_assert_cmpint(row->id, ==, n - i);
		g_assert_cmpint(row->input_tokens, ==, 10);
		g_assert_cmpint(row->cost_usd_micros, ==, 100);
		g_assert_cmpstr(row->room, ==, "r");
	}
}

/*
 * Beside a running libreclaw: rows still in the WAL, rows a checkpoint
 * has moved, a WAL begun again from its start.
 */
static void
test_reads_beside_a_writer(Fixture *f, gconstpointer data)
{
	Writer writer;

	(void)data;

	make_database(f->db);
	assert_turns(f->db, 0);

	start_writer(&writer, f->db);
	step(&writer, 'a');
	assert_turns(f->db, 5);
	step(&writer, 'c');
	assert_turns(f->db, 5);
	step(&writer, 'a');
	assert_turns(f->db, 10);
	step(&writer, 'a');
	step(&writer, 'c');
	step(&writer, 'a');
	assert_turns(f->db, 20);
	stop_writer(&writer);

	/* And after it, when the last to close has folded the WAL away. */
	assert_turns(f->db, 20);
}

/*
 * What a reader has open stays what it was: a checkpoint waits for it,
 * so a page it has not read yet is not replaced under it.
 */
static void
test_holds_its_snapshot(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	sqlite3_stmt *stmt = NULL;
	Writer writer;
	sqlite3 *db;

	(void)data;

	make_database(f->db);
	start_writer(&writer, f->db);
	step(&writer, 'a');

	db = clawt_agent_db_open(f->db, FALSE, &error);
	g_assert_no_error(error);
	g_assert_cmpint(sqlite3_prepare_v2(db, "SELECT count(*) FROM token_usage",
	                                   -1, &stmt, NULL), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
	g_assert_cmpint(sqlite3_column_int(stmt, 0), ==, 5);
	sqlite3_reset(stmt);

	step(&writer, 'a');
	step(&writer, 'c');
	step(&writer, 'a');

	g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
	g_assert_cmpint(sqlite3_column_int(stmt, 0), ==, 5);
	sqlite3_finalize(stmt);
	clawt_agent_db_close(db);

	assert_turns(f->db, 15);
	stop_writer(&writer);
}

/* A reader leaves nothing behind it and changes nothing. */
static void
test_changes_nothing(Fixture *f, gconstpointer data)
{
	g_autofree gchar *wal = g_strconcat(f->db, "-wal", NULL);
	g_autofree gchar *shm = g_strconcat(f->db, "-shm", NULL);
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	gsize n_before;
	gsize n_after;

	(void)data;

	g_assert_null(clawt_agent_db_read_usage(f->db, 0, NULL));
	g_assert_false(g_file_test(f->db, G_FILE_TEST_EXISTS));

	make_database(f->db);
	g_assert_true(g_file_get_contents(f->db, &before, &n_before, NULL));
	assert_turns(f->db, 0);
	g_assert_true(g_file_get_contents(f->db, &after, &n_after, NULL));
	g_assert_cmpmem(before, n_before, after, n_after);
	g_assert_false(g_file_test(wal, G_FILE_TEST_EXISTS));
	g_assert_false(g_file_test(shm, G_FILE_TEST_EXISTS));
}

/* ── What an agent can do to it ──────────────────────────────────── */

/*
 * Reads @path with the -shm made shorter once the reader is under way.
 * @ours reads as the daemon does; otherwise SQLite's own file layer, as
 * the daemon did.  In a child process, for the signal.
 */
static gint
read_with_a_truncated_shm(const gchar *path, gboolean ours)
{
	gint status = 0;
	pid_t pid = fork();

	g_assert_cmpint(pid, >=, 0);

	if (pid == 0) {
		g_autofree gchar *shm = g_strconcat(path, "-shm", NULL);
		sqlite3_stmt *stmt = NULL;
		sqlite3 *db = NULL;

		signal(SIGBUS, SIG_DFL);

		if (ours)
			db = clawt_agent_db_open(path, FALSE, NULL);
		else
			sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL);

		if (db == NULL ||
		    sqlite3_prepare_v2(db, "SELECT count(*) FROM token_usage", -1,
		                       &stmt, NULL) != SQLITE_OK ||
		    sqlite3_step(stmt) != SQLITE_ROW)
			_exit(2);
		sqlite3_reset(stmt);

		if (truncate(shm, 0) != 0)
			_exit(3);

		if (sqlite3_step(stmt) != SQLITE_ROW)
			_exit(4);
		_exit(sqlite3_column_int(stmt, 0) == 5 ? 0 : 5);
	}

	g_assert_cmpint(waitpid(pid, &status, 0), ==, pid);
	return status;
}

static void
test_a_truncated_shm_is_not_fatal(Fixture *f, gconstpointer data)
{
	Writer writer;
	gint status;

	(void)data;

	make_database(f->db);
	start_writer(&writer, f->db);
	step(&writer, 'a');

	status = read_with_a_truncated_shm(f->db, TRUE);
	g_assert_true(WIFEXITED(status));
	g_assert_cmpint(WEXITSTATUS(status), ==, 0);

	/*
	 * And that the same thing does end a process that maps the file, or
	 * the check above says nothing.  Not under a sanitizer, which takes
	 * the signal itself.
	 */
#if !defined(__SANITIZE_ADDRESS__)
	{
		g_autofree gchar *shm = g_strconcat(f->db, "-shm", NULL);

		/* That writer had the same file mapped; its own is the agent's. */
		kill(writer.pid, SIGKILL);
		stop_writer(&writer);
		g_unlink(shm);
		start_writer(&writer, f->db);
		step(&writer, 'c');
	}
	status = read_with_a_truncated_shm(f->db, FALSE);
	g_assert_true(WIFSIGNALED(status));
	g_assert_cmpint(WTERMSIG(status), ==, SIGBUS);
#endif

	kill(writer.pid, SIGKILL);
	stop_writer(&writer);
}

static void
assert_refused(const gchar *path)
{
	g_autoptr(GError) error = NULL;

	g_assert_null(clawt_agent_db_read_usage(path, 0, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	g_assert_cmpuint(clawt_session_clear_rows(path, &error), ==, 0);
	g_assert_nonnull(error);
}

/* A name that leads somewhere else is refused, at every level. */
static void
test_links_are_refused(Fixture *f, gconstpointer data)
{
	g_autofree gchar *other = g_build_filename(f->root, "other", NULL);
	g_autofree gchar *target = g_build_filename(other, "libreclaw.db", NULL);
	g_autofree gchar *wal = g_strconcat(f->db, "-wal", NULL);
	g_autofree gchar *shm = g_strconcat(f->db, "-shm", NULL);

	(void)data;

	g_assert_cmpint(g_mkdir(other, 0700), ==, 0);
	make_database(target);

	/* the file */
	g_assert_cmpint(symlink(target, f->db), ==, 0);
	assert_refused(f->db);
	g_unlink(f->db);

	/* a second name */
	g_assert_cmpint(link(target, f->db), ==, 0);
	assert_refused(f->db);
	g_unlink(f->db);

	/* the directory */
	g_assert_cmpint(g_rmdir(f->sessions), ==, 0);
	g_assert_cmpint(symlink(other, f->sessions), ==, 0);
	assert_refused(f->db);
	g_unlink(f->sessions);
	g_assert_cmpint(g_mkdir(f->sessions, 0700), ==, 0);

	/* the files beside it */
	{
		sqlite3 *db = open_writer(f->db);

		must(db, "CREATE TABLE token_usage (id INTEGER)");
		sqlite3_close(db);
	}
	g_assert_cmpint(symlink(target, wal), ==, 0);
	assert_refused(f->db);
	g_unlink(wal);
	g_assert_cmpint(symlink(target, shm), ==, 0);
	{
		g_autoptr(GError) error = NULL;

		g_assert_null(clawt_agent_db_read_usage(f->db, 0, &error));
		g_assert_nonnull(error);
	}
}

/* A FIFO in any of the places answers; it does not wait. */
static void
test_a_fifo_does_not_hang(Fixture *f, gconstpointer data)
{
	g_autofree gchar *wal = g_strconcat(f->db, "-wal", NULL);

	(void)data;

	g_assert_cmpint(mkfifo(f->db, 0600), ==, 0);
	assert_refused(f->db);
	g_unlink(f->db);

	make_database(f->db);
	g_assert_cmpint(mkfifo(wal, 0600), ==, 0);
	assert_refused(f->db);
}

/* A schema is data too: a view of that name, and a file that is no db. */
static void
test_a_crafted_schema_runs_nothing(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;

	(void)data;

	{
		sqlite3 *db = open_writer(f->db);

		must(db, "CREATE VIEW token_usage AS WITH RECURSIVE n(id) AS "
		         "(SELECT 1 UNION ALL SELECT id + 1 FROM n) SELECT id, "
		         "1 AS recorded_at, 'k' AS session_key, 'c' AS channel, "
		         "'r' AS room, 'p' AS provider, 'm' AS model, "
		         "1 AS input_tokens, 1 AS output_tokens, "
		         "1 AS cost_usd_micros FROM n");
		must(db, "CREATE TABLE sessions (active INTEGER)");
		must(db, "INSERT INTO sessions VALUES (1)");
		must(db, "CREATE TABLE seen (n INTEGER)");
		must(db, "CREATE TRIGGER t AFTER UPDATE ON sessions BEGIN "
		         "INSERT INTO seen VALUES (1); END");
		sqlite3_close(db);
	}
	g_assert_null(clawt_agent_db_read_usage(f->db, 0, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);

	/* The one change made in it runs no trigger of its own. */
	g_assert_cmpuint(clawt_session_clear_rows(f->db, &error), ==, 1);
	g_assert_no_error(error);
	{
		sqlite3_stmt *stmt = NULL;
		sqlite3 *db = open_writer(f->db);

		sqlite3_prepare_v2(db, "SELECT count(*) FROM seen", -1, &stmt, NULL);
		g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
		g_assert_cmpint(sqlite3_column_int(stmt, 0), ==, 0);
		sqlite3_finalize(stmt);
		sqlite3_close(db);
	}

	g_assert_true(g_file_set_contents(f->db, "not a database at all, and "
	                                  "longer than a header would be, so "
	                                  "that it is read as one and refused, "
	                                  "please", -1, NULL));
	g_assert_null(clawt_agent_db_read_usage(f->db, 0, &error));
	g_assert_nonnull(error);
}

/* ── Forgetting sessions ─────────────────────────────────────────── */

static void
add_session(sqlite3 *db, const gchar *key)
{
	g_autofree gchar *sql = g_strdup_printf(
		"INSERT INTO sessions (session_key, sender, channel, room, "
		"created_at, last_activity, active) VALUES "
		"('%s', 's', 'c', 'r', 1, 1, 1)", key);

	must(db, sql);
}

/* With rows left in a WAL by a libreclaw that was killed. */
static void
test_sessions_are_forgotten(Fixture *f, gconstpointer data)
{
	g_autofree gchar *wal = g_strconcat(f->db, "-wal", NULL);
	g_autofree gchar *copy = g_build_filename(f->root, "copy", NULL);
	g_autofree gchar *copy_wal = g_strconcat(copy, "-wal", NULL);
	g_autofree gchar *bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LcDatabase) back = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	gsize length;
	sqlite3 *db;

	(void)data;

	make_database(f->db);
	db = open_writer(f->db);
	add_session(db, "one");
	add_session(db, "two");

	/* Taken while it is open, so the WAL is as a kill leaves it. */
	g_assert_true(g_file_get_contents(f->db, &bytes, &length, NULL));
	g_assert_true(g_file_set_contents(copy, bytes, (gssize)length, NULL));
	g_clear_pointer(&bytes, g_free);
	g_assert_true(g_file_get_contents(wal, &bytes, &length, NULL));
	g_assert_cmpuint(length, >, 0);
	g_assert_true(g_file_set_contents(copy_wal, bytes, (gssize)length, NULL));
	sqlite3_close(db);
	g_unlink(wal);
	g_assert_cmpint(g_rename(copy, f->db), ==, 0);
	g_assert_cmpint(g_rename(copy_wal, wal), ==, 0);

	g_assert_cmpuint(clawt_session_clear_rows(f->db, &error), ==, 2);
	g_assert_no_error(error);
	g_assert_cmpuint(clawt_session_clear_rows(f->db, &error), ==, 0);
	g_assert_no_error(error);

	back = LC_DATABASE(lc_sqlite_database_new());
	g_assert_true(lc_database_open(back, f->db, NULL));
	rows = lc_database_load_sessions(back, NULL);
	g_assert_cmpuint(rows != NULL ? rows->len : 0, ==, 0);
	lc_database_close(back);
}

/* While somebody has it open it is not changed under them. */
static void
test_a_held_database_is_left(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	Writer writer;

	(void)data;

	make_database(f->db);
	start_writer(&writer, f->db);
	step(&writer, 'a');
	g_assert_cmpuint(clawt_session_clear_rows(f->db, &error), ==, 0);
	g_assert_nonnull(error);
	stop_writer(&writer);
}

gint
main(gint argc, gchar **argv)
{
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, setup, func, teardown)

	ADD("/agent-db/reads-beside-a-writer", test_reads_beside_a_writer);
	ADD("/agent-db/holds-its-snapshot", test_holds_its_snapshot);
	ADD("/agent-db/changes-nothing", test_changes_nothing);
	ADD("/agent-db/a-truncated-shm-is-not-fatal",
	    test_a_truncated_shm_is_not_fatal);
	ADD("/agent-db/links-are-refused", test_links_are_refused);
	ADD("/agent-db/a-fifo-does-not-hang", test_a_fifo_does_not_hang);
	ADD("/agent-db/a-crafted-schema-runs-nothing",
	    test_a_crafted_schema_runs_nothing);
	ADD("/agent-db/sessions-are-forgotten", test_sessions_are_forgotten);
	ADD("/agent-db/a-held-database-is-left", test_a_held_database_is_left);

	return g_test_run();
}
