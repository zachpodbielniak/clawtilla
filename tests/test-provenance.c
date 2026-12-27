/*
 * test-provenance.c - The provenance ledger and the git half (VENTURE #149)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The library on its own: which steps are kept, the ledger's writer
 * thread (and that a slow disk never holds up the loop recording into
 * it), redaction, the checkout's hook and identity against a real local
 * repository, blame, and the diff locator.  test-provenance-daemon.c
 * covers the daemon's wiring of the same.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "task/clawt-provenance-private.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <elf.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>

/* ── Helpers ─────────────────────────────────────────────────────── */

/*
 * Runs a command in @directory to completion and returns its stdout,
 * failing the test on a non-zero exit.  HOME is the test's (a path that
 * does not exist under `make test`), so no identity or hook of the
 * person running the suite reaches a repository made here.
 */
static gchar *
run_in(const gchar *directory, const gchar *const *argv)
{
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;

	g_subprocess_launcher_set_cwd(launcher, directory);
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_NOSYSTEM", "1", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_TERMINAL_PROMPT", "0", TRUE);
	g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);
	g_subprocess_launcher_unsetenv(launcher, "GIT_AUTHOR_NAME");
	g_subprocess_launcher_unsetenv(launcher, "GIT_AUTHOR_EMAIL");
	g_subprocess_launcher_unsetenv(launcher, "GIT_COMMITTER_NAME");
	g_subprocess_launcher_unsetenv(launcher, "GIT_COMMITTER_EMAIL");

	process = g_subprocess_launcher_spawnv(launcher, argv, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_communicate_utf8(process, NULL, NULL, &out,
	                                            &err, &error));
	g_assert_no_error(error);

	if (!g_subprocess_get_successful(process))
		g_error("%s failed in %s: %s", argv[0], directory, err);

	return g_steal_pointer(&out);
}

#define GIT(dir, ...) \
	g_free(run_in((dir), (const gchar *const[]){ "git", __VA_ARGS__, NULL }))

static gchar *
git_out(const gchar *directory, const gchar *const *args)
{
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	guint i;

	g_ptr_array_add(argv, (gpointer)"git");
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	return g_strstrip(run_in(directory,
	                         (const gchar *const *)argv->pdata));
}

#define GIT_OUT(dir, ...) \
	git_out((dir), (const gchar *const[]){ __VA_ARGS__, NULL })

static void
write_file(const gchar *directory, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(directory, name, NULL);
	g_autofree gchar *parent = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(parent, 0755), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/*
 * A repository with one commit by "Operator <op@example.org>", whose own
 * identity is set in its configuration -- the thing R2 says is never
 * changed -- and an operator pre-commit hook that records it ran.
 */
static gchar *
make_operator_repo(const gchar *root)
{
	g_autofree gchar *repo = g_build_filename(root, "repo", NULL);
	g_autofree gchar *hook = NULL;

	g_assert_cmpint(g_mkdir_with_parents(repo, 0755), ==, 0);
	GIT(repo, "init", "-q", "-b", "master");
	GIT(repo, "config", "user.name", "Operator");
	GIT(repo, "config", "user.email", "op@example.org");
	write_file(repo, "src/foo.c", "one\ntwo\nthree\n");
	GIT(repo, "add", "-A");
	GIT(repo, "commit", "-q", "-m", "feat: the start");

	hook = g_build_filename(repo, ".git", "hooks", "pre-commit", NULL);
	g_assert_true(g_file_set_contents(hook,
		"#!/bin/sh\necho ran >> \"$(git rev-parse --git-common-dir)/"
		"operator-hook-ran\"\n", -1, NULL));
	g_assert_cmpint(g_chmod(hook, 0755), ==, 0);

	return g_steal_pointer(&repo);
}

/* ── What is recorded ────────────────────────────────────────────── */

static void
test_classify(void)
{
	g_assert_cmpstr(clawt_provenance_classify_tool("Edit"), ==,
	                CLAWT_PROVENANCE_CLASS_FILE);
	g_assert_cmpstr(clawt_provenance_classify_tool("Write"), ==,
	                CLAWT_PROVENANCE_CLASS_FILE);
	g_assert_cmpstr(clawt_provenance_classify_tool("MultiEdit"), ==,
	                CLAWT_PROVENANCE_CLASS_FILE);
	g_assert_cmpstr(clawt_provenance_classify_tool("NotebookEdit"), ==,
	                CLAWT_PROVENANCE_CLASS_FILE);
	g_assert_cmpstr(clawt_provenance_classify_tool("edit"), ==,
	                CLAWT_PROVENANCE_CLASS_FILE);
	g_assert_cmpstr(clawt_provenance_classify_tool("Bash"), ==,
	                CLAWT_PROVENANCE_CLASS_SHELL);
	g_assert_cmpstr(clawt_provenance_classify_tool("mcp__x__Write"), ==,
	                CLAWT_PROVENANCE_CLASS_FILE);
	g_assert_null(clawt_provenance_classify_tool("Read"));
	g_assert_null(clawt_provenance_classify_tool("Grep"));
	g_assert_null(clawt_provenance_classify_tool(
		"mcp__clawtilla__clawtilla_delegate"));
	g_assert_null(clawt_provenance_classify_tool(NULL));
}

static void
test_step_from_turn(void)
{
	g_autofree gchar *long_path = NULL;
	g_autoptr(ClawtTurnStep) edit = clawt_turn_step_new(
		CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL, "Edit",
		"/w/tasks/x/src/foo.c", FALSE);
	g_autoptr(ClawtTurnStep) bash = clawt_turn_step_new(
		CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL, "Bash",
		"make test", FALSE);
	g_autoptr(ClawtTurnStep) failed = clawt_turn_step_new(
		CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL, "Edit", NULL, TRUE);
	g_autoptr(ClawtTurnStep) read = clawt_turn_step_new(
		CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL, "Read", "/etc/passwd",
		FALSE);
	g_autoptr(ClawtTurnStep) notebook = clawt_turn_step_new(
		CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL, "NotebookEdit",
		"print('x/y')", FALSE);
	g_autoptr(ClawtTurnStep) clipped = NULL;
	g_autoptr(ClawtProvenanceStep) row = NULL;

	row = clawt_provenance_step_from_turn(edit, "turn-1", "task-1");
	g_assert_nonnull(row);
	g_assert_cmpstr(row->step_class, ==, CLAWT_PROVENANCE_CLASS_FILE);
	g_assert_cmpstr(row->path, ==, "/w/tasks/x/src/foo.c");
	g_assert_cmpstr(row->turn, ==, "turn-1");
	g_assert_cmpstr(row->task, ==, "task-1");
	g_assert_cmpstr(row->agent, ==, "kudu");
	g_assert_cmpstr(row->room, ==, "dm:a:b");
	g_clear_pointer(&row, clawt_provenance_step_free);

	/* A shell: its command, and no path. */
	row = clawt_provenance_step_from_turn(bash, "turn-1", "task-1");
	g_assert_cmpstr(row->step_class, ==, CLAWT_PROVENANCE_CLASS_SHELL);
	g_assert_null(row->path);
	g_assert_cmpstr(row->detail, ==, "make test");
	g_clear_pointer(&row, clawt_provenance_step_free);

	row = clawt_provenance_step_from_turn(failed, "turn-1", NULL);
	g_assert_cmpstr(row->step_class, ==, CLAWT_PROVENANCE_CLASS_FILE_FAILED);
	g_assert_null(row->path);
	g_clear_pointer(&row, clawt_provenance_step_free);

	g_assert_null(clawt_provenance_step_from_turn(read, "turn-1", NULL));

	/* NotebookEdit's preview is a path only when it names a notebook. */
	row = clawt_provenance_step_from_turn(notebook, "turn-1", NULL);
	g_assert_null(row->path);
	g_clear_pointer(&row, clawt_provenance_step_free);

	/* A path the runtime clipped names some other file: none at all. */
	long_path = g_strnfill(157, 'a');
	{
		g_autofree gchar *detail = g_strconcat(long_path, "...", NULL);

		clipped = clawt_turn_step_new(CLAWT_STEP_TOOL, "kudu", "dm:a:b",
		                              NULL, "Write", detail, FALSE);
	}
	row = clawt_provenance_step_from_turn(clipped, "turn-1", NULL);
	g_assert_null(row->path);
	g_assert_nonnull(row->detail);
}

/* ── The ledger ──────────────────────────────────────────────────── */

typedef struct {
	gchar           *dir;
	gchar           *path;
	ClawtProvenance *ledger;
} Ledger;

static void
ledger_open(Ledger *fixture)
{
	g_autoptr(GError) error = NULL;

	fixture->dir = g_dir_make_tmp("clawt-provenance-XXXXXX", NULL);
	fixture->path = g_build_filename(fixture->dir, "provenance.db", NULL);
	fixture->ledger = clawt_provenance_new(fixture->path, &error);
	g_assert_no_error(error);
	g_assert_nonnull(fixture->ledger);
}

static void
ledger_close(Ledger *fixture)
{
	g_clear_object(&fixture->ledger);
	clawt_test_remove_tree(fixture->dir);
	g_free(fixture->dir);
	g_free(fixture->path);
}

static ClawtProvenanceStep *
make_row(const gchar *step_class, const gchar *turn, const gchar *task,
         const gchar *path, const gchar *detail)
{
	ClawtProvenanceStep *row = clawt_provenance_step_new(step_class);

	row->turn = g_strdup(turn);
	row->task = g_strdup(task);
	row->agent = g_strdup("kudu");
	row->room = g_strdup("dm:kudu:sandcat");
	row->tool = g_strdup("Edit");
	row->path = g_strdup(path);
	row->detail = g_strdup(detail);

	return row;
}

static void
test_ledger_round_trip(void)
{
	Ledger fixture = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtProvenanceStep) one = make_row(
		CLAWT_PROVENANCE_CLASS_FILE, "turn-a", "task-x", "src/a.c", "src/a.c");
	g_autoptr(ClawtProvenanceStep) two = make_row(
		CLAWT_PROVENANCE_CLASS_SHELL, "turn-a", "task-x", NULL, "make");
	g_autoptr(ClawtProvenanceStep) other = make_row(
		CLAWT_PROVENANCE_CLASS_FILE, "turn-b", "task-y", "src/b.c", NULL);
	g_autoptr(ClawtProvenanceStep) rehearsed = make_row(
		"would_send", NULL, NULL, NULL, "an e-mail that was stubbed");

	ledger_open(&fixture);

	/* Queued and not written: a read still sees it. */
	clawt_provenance_set_flush_interval(fixture.ledger, 60000);
	one->at = 1000;
	two->at = 2000;
	clawt_provenance_record(fixture.ledger, two);
	clawt_provenance_record(fixture.ledger, one);
	g_assert_cmpuint(clawt_provenance_get_pending(fixture.ledger), ==, 2);

	rows = clawt_provenance_steps_for_turn(fixture.ledger, "turn-a", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(rows->len, ==, 2);
	/* oldest first, by when, not by when recorded */
	g_assert_cmpstr(((ClawtProvenanceStep *)g_ptr_array_index(rows, 0))->path,
	                ==, "src/a.c");
	g_clear_pointer(&rows, g_ptr_array_unref);

	clawt_provenance_record(fixture.ledger, other);
	rehearsed->rehearsal_id = g_strdup("rehearsal-1");
	clawt_provenance_record(fixture.ledger, rehearsed);
	clawt_provenance_flush(fixture.ledger);
	g_assert_cmpuint(clawt_provenance_get_pending(fixture.ledger), ==, 0);

	/* Written, and read back the same -- once each, never twice. */
	rows = clawt_provenance_steps_for_task(fixture.ledger, "task-x", &error);
	g_assert_cmpuint(rows->len, ==, 2);
	g_clear_pointer(&rows, g_ptr_array_unref);

	rows = clawt_provenance_steps_for_rehearsal(fixture.ledger, "rehearsal-1",
	                                            &error);
	g_assert_cmpuint(rows->len, ==, 1);
	g_assert_cmpstr(((ClawtProvenanceStep *)g_ptr_array_index(rows, 0))
	                    ->step_class, ==, "would_send");
	g_clear_pointer(&rows, g_ptr_array_unref);

	/* And across a reopen: ids carry on, rows survive. */
	g_clear_object(&fixture.ledger);
	fixture.ledger = clawt_provenance_new(fixture.path, &error);
	g_assert_no_error(error);
	clawt_provenance_record(fixture.ledger, one);
	clawt_provenance_flush(fixture.ledger);
	rows = clawt_provenance_steps_for_turn(fixture.ledger, "turn-a", &error);
	g_assert_cmpuint(rows->len, ==, 3);

	ledger_close(&fixture);
}

/*
 * A closed ledger has its rows on disk although somebody still holds it,
 * and it still answers.  What is recorded afterwards is dropped, and a
 * flush does not wait for a writer that is gone.
 */
static void
test_ledger_closed_while_held(void)
{
	Ledger fixture = { 0 };
	g_autoptr(ClawtProvenance) held = NULL;
	g_autoptr(ClawtProvenance) again = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GPtrArray) read = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtProvenanceStep) one = make_row(
		CLAWT_PROVENANCE_CLASS_FILE, "turn-a", "task-x", "src/a.c", NULL);

	ledger_open(&fixture);
	held = g_object_ref(fixture.ledger);
	clawt_provenance_set_flush_interval(held, 60000);
	clawt_provenance_record(held, one);
	clawt_provenance_close(held);
	g_assert_cmpuint(clawt_provenance_get_pending(held), ==, 0);

	again = clawt_provenance_new(fixture.path, &error);
	g_assert_no_error(error);
	rows = clawt_provenance_steps_for_turn(again, "turn-a", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(rows->len, ==, 1);

	clawt_provenance_record(held, one);
	clawt_provenance_flush(held);
	clawt_provenance_close(held);
	read = clawt_provenance_steps_for_turn(held, "turn-a", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(read->len, ==, 1);

	g_clear_object(&again);
	g_clear_object(&held);
	ledger_close(&fixture);
}

/*
 * A step id is never handed out twice (VENTURE #829).  `steps` is not
 * AUTOINCREMENT, and a reopen took MAX(id) + 1, so once a prune had
 * taken every row the next step was id 1 again -- and a client paging
 * the ledger by id read it as an old one.
 */
static void
test_a_pruned_step_id_is_not_reused(void)
{
	Ledger fixture = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtProvenanceStep) old = make_row(
		CLAWT_PROVENANCE_CLASS_FILE, "turn-old", "task-x", "a.c", NULL);
	g_autoptr(ClawtProvenanceStep) fresh = make_row(
		CLAWT_PROVENANCE_CLASS_FILE, "turn-new", "task-x", "b.c", NULL);
	gint64 old_id;

	ledger_open(&fixture);

	old->at = 1000;
	clawt_provenance_record(fixture.ledger, old);
	clawt_provenance_flush(fixture.ledger);
	rows = clawt_provenance_steps_for_turn(fixture.ledger, "turn-old", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(rows->len, ==, 1);
	old_id = ((ClawtProvenanceStep *)g_ptr_array_index(rows, 0))->id;
	g_clear_pointer(&rows, g_ptr_array_unref);

	/* A year's keep takes the step from 1970, the only one there is. */
	clawt_provenance_prune(fixture.ledger, 365);
	g_clear_object(&fixture.ledger);
	fixture.ledger = clawt_provenance_new(fixture.path, &error);
	g_assert_no_error(error);
	rows = clawt_provenance_steps_for_turn(fixture.ledger, "turn-old", &error);
	g_assert_cmpuint(rows->len, ==, 0);
	g_clear_pointer(&rows, g_ptr_array_unref);

	g_clear_object(&fixture.ledger);
	fixture.ledger = clawt_provenance_new(fixture.path, &error);
	g_assert_no_error(error);
	clawt_provenance_record(fixture.ledger, fresh);
	clawt_provenance_flush(fixture.ledger);
	rows = clawt_provenance_steps_for_turn(fixture.ledger, "turn-new", &error);
	g_assert_cmpuint(rows->len, ==, 1);
	g_assert_cmpint(((ClawtProvenanceStep *)g_ptr_array_index(rows, 0))->id,
	                >, old_id);

	ledger_close(&fixture);
}

/*
 * R5: recording into the ledger never holds up the loop that records.
 * The disk is made to take 400 ms per batch and the batch timer is 1 ms,
 * so a ledger that wrote on the caller's thread would hold this loop for
 * 400 ms at a time; an unrelated 10 ms timer is what tells the two
 * apart (the IPC-handler test pattern).
 */
typedef struct {
	ClawtProvenance *ledger;
	guint            ticks;
	guint            recorded;
	gint64           worst_record_us;
} Clock;

static gboolean
on_tick(gpointer data)
{
	Clock *clock = data;

	clock->ticks++;
	return G_SOURCE_CONTINUE;
}

static gboolean
on_record(gpointer data)
{
	Clock *clock = data;
	g_autoptr(ClawtProvenanceStep) row = make_row(
		CLAWT_PROVENANCE_CLASS_FILE, "turn-busy", "task-busy", "src/x.c",
		"src/x.c");
	gint64 before = g_get_monotonic_time();

	clawt_provenance_record(clock->ledger, row);
	clock->worst_record_us = MAX(clock->worst_record_us,
	                             g_get_monotonic_time() - before);
	clock->recorded++;

	return G_SOURCE_CONTINUE;
}

static void
test_ledger_never_blocks_the_loop(void)
{
	Ledger fixture = { 0 };
	Clock clock = { 0 };
	g_autoptr(GMainContext) context = g_main_context_new();
	g_autoptr(GSource) tick = g_timeout_source_new(10);
	g_autoptr(GSource) record = g_timeout_source_new(5);
	g_autoptr(GPtrArray) rows = NULL;
	gint64 deadline;

	ledger_open(&fixture);
	clawt_provenance_set_write_delay(fixture.ledger, 400);
	clawt_provenance_set_flush_interval(fixture.ledger, 1);
	clock.ledger = fixture.ledger;

	g_source_set_callback(tick, on_tick, &clock, NULL);
	g_source_attach(tick, context);
	g_source_set_callback(record, on_record, &clock, NULL);
	g_source_attach(record, context);

	deadline = g_get_monotonic_time() + 1200 * G_TIME_SPAN_MILLISECOND;
	while (g_get_monotonic_time() < deadline)
		g_main_context_iteration(context, TRUE);

	g_source_destroy(tick);
	g_source_destroy(record);

	/*
	 * 1.2 s of 10 ms ticks is 120; a loop held 400 ms per batch would
	 * manage a handful.  The bound leaves room for a loaded machine.
	 */
	g_assert_cmpuint(clock.ticks, >=, 40);
	g_assert_cmpuint(clock.recorded, >=, 40);
	g_assert_cmpint(clock.worst_record_us, <, 50 * 1000);

	/* Everything recorded is there once the slow disk has caught up. */
	clawt_provenance_flush(fixture.ledger);
	rows = clawt_provenance_steps_for_turn(fixture.ledger, "turn-busy", NULL);
	g_assert_cmpuint(rows->len, ==, clock.recorded);

	ledger_close(&fixture);
}

/* The steps on disk, asked of @db: the ledger's own reads search memory too. */
static guint
count_steps_on_disk(sqlite3 *db)
{
	sqlite3_stmt *stmt = NULL;
	guint count;

	g_assert_cmpint(sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM steps", -1,
	                                   &stmt, NULL), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_step(stmt), ==, SQLITE_ROW);
	count = (guint)sqlite3_column_int(stmt, 0);
	sqlite3_finalize(stmt);

	return count;
}

/*
 * Records steps while another connection holds the write lock, and
 * expects every one on disk once the lock is gone.  The lock goes when
 * the ledger says nothing is pending -- it gave the batch up -- or after
 * @longest_lock_ms, which is how it ends for a ledger that keeps the
 * batch.  It goes before the flush, which may wait for the lock.
 */
static void
assert_steps_survive_a_lock(guint longest_lock_ms)
{
	const guint recorded_steps = 5;
	Ledger fixture = { 0 };
	sqlite3 *other = NULL;
	GLogLevelFlags fatal;
	guint missing_steps;
	gint64 deadline;
	guint i;

	ledger_open(&fixture);
	/* Long enough for the steps to go out as one batch. */
	clawt_provenance_set_flush_interval(fixture.ledger, 100);

	g_assert_cmpint(sqlite3_open(fixture.path, &other), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_exec(other, "BEGIN IMMEDIATE", NULL, NULL, NULL),
	                ==, SQLITE_OK);

	/* A ledger may warn that it is locked out; the count is the verdict. */
	fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);

	for (i = 0; i < recorded_steps; i++) {
		g_autoptr(ClawtProvenanceStep) row = make_row(
			CLAWT_PROVENANCE_CLASS_FILE, "turn-locked", "task-locked",
			"src/x.c", "src/x.c");

		clawt_provenance_record(fixture.ledger, row);
	}

	deadline = g_get_monotonic_time() +
	           (gint64)longest_lock_ms * G_TIME_SPAN_MILLISECOND;
	while (clawt_provenance_get_pending(fixture.ledger) > 0 &&
	       g_get_monotonic_time() < deadline)
		g_usleep(20 * 1000);

	/* The lock did keep the ledger out. */
	g_assert_cmpuint(count_steps_on_disk(other), ==, 0);
	g_assert_cmpint(sqlite3_exec(other, "COMMIT", NULL, NULL, NULL), ==,
	                SQLITE_OK);

	clawt_provenance_flush(fixture.ledger);
	g_log_set_always_fatal(fatal);

	missing_steps = recorded_steps - count_steps_on_disk(other);
	g_assert_cmpuint(missing_steps, ==, 0);

	sqlite3_close_v2(other);
	ledger_close(&fixture);
}

/* Well inside the 5 s the ledger waits for a locked database. */
static void
test_ledger_keeps_steps_through_a_short_lock(void)
{
	assert_steps_survive_a_lock(1000);
}

/* Well past those 5 s, on a loaded machine too. */
static void
test_ledger_keeps_steps_through_a_long_lock(void)
{
	assert_steps_survive_a_lock(15000);
}

/* What the ledger warned of, for the test that wants to read it. */
static GLogWriterOutput
keep_warnings(GLogLevelFlags level, const GLogField *fields, gsize n_fields,
              gpointer user_data)
{
	GString *said = user_data;
	gsize i;

	for (i = 0; i < n_fields; i++)
		if (level == G_LOG_LEVEL_WARNING &&
		    g_strcmp0(fields[i].key, "MESSAGE") == 0)
			g_string_append_printf(said, "%s\n",
			                       (const gchar *)fields[i].value);

	return G_LOG_WRITER_HANDLED;
}

/*
 * A lock that does not end costs neither the memory nor the shutdown: past
 * the limit a new step is given up, and closing takes an attempt and not
 * for ever.  Both say how many.
 */
static void
test_ledger_gives_up_with_a_count(void)
{
	if (g_test_subprocess()) {
		Ledger fixture = { 0 };
		g_autoptr(GString) said = g_string_new(NULL);
		sqlite3 *other = NULL;
		gint64 began;
		guint i;

		g_log_set_writer_func(keep_warnings, said, NULL);
		g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);
		ledger_open(&fixture);
		clawt_provenance_set_flush_interval(fixture.ledger, 60000);
		clawt_provenance_set_pending_max(fixture.ledger, 3);

		g_assert_cmpint(sqlite3_open(fixture.path, &other), ==, SQLITE_OK);
		g_assert_cmpint(sqlite3_exec(other, "BEGIN IMMEDIATE", NULL, NULL,
		                             NULL), ==, SQLITE_OK);

		for (i = 0; i < 5; i++) {
			g_autoptr(ClawtProvenanceStep) row = make_row(
				CLAWT_PROVENANCE_CLASS_FILE, "turn-full", "task-full",
				"src/x.c", "src/x.c");

			clawt_provenance_record(fixture.ledger, row);
		}
		g_assert_cmpuint(clawt_provenance_get_pending(fixture.ledger), ==,
		                 3);

		began = g_get_monotonic_time();
		clawt_provenance_close(fixture.ledger);
		g_assert_cmpint(g_get_monotonic_time() - began, <,
		                30 * G_TIME_SPAN_SECOND);

		g_assert_nonnull(strstr(said->str, "3 steps wait for the database"));
		g_assert_nonnull(strstr(said->str, "5 steps were given up at the "
		                                   "end"));
		g_assert_cmpuint(count_steps_on_disk(other), ==, 0);

		sqlite3_close_v2(other);
		ledger_close(&fixture);
		return;
	}

	g_test_trap_subprocess(NULL, 60 * G_TIME_SPAN_SECOND,
	                       G_TEST_SUBPROCESS_INHERIT_STDERR);
	g_test_trap_assert_passed();
}

/* A file's bytes contain @needle. */
static gboolean
file_contains(const gchar *path, const gchar *needle)
{
	g_autofree gchar *contents = NULL;
	gsize length = 0;
	gsize i;
	gsize n = strlen(needle);

	if (!g_file_get_contents(path, &contents, &length, NULL))
		return FALSE;

	for (i = 0; i + n <= length; i++)
		if (memcmp(contents + i, needle, n) == 0)
			return TRUE;

	return FALSE;
}

/* Everything sqlite has for @path: the file and its write-ahead log. */
static gboolean
ledger_files_contain(const gchar *path, const gchar *needle)
{
	g_autofree gchar *wal = g_strconcat(path, "-wal", NULL);

	return file_contains(path, needle) || file_contains(wal, needle);
}

#define TOKEN_IN_A_COMMAND "ghp_aBcDeFgHiJkLmNoPqRsTuVwXyZ0123456789"

/* R6: a detail is redacted before it is queued, so before the disk. */
static void
test_ledger_redacts(void)
{
	Ledger fixture = { 0 };
	g_autoptr(ClawtProvenanceStep) shell = make_row(
		CLAWT_PROVENANCE_CLASS_SHELL, "turn-r", "task-r", NULL,
		"curl -H 'Authorization: token " TOKEN_IN_A_COMMAND "' api");
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(ClawtTurnStep) step = clawt_turn_step_new(
		CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL, "Bash",
		"GITHUB_TOKEN=" TOKEN_IN_A_COMMAND " gh pr list", FALSE);
	g_autoptr(ClawtProvenanceStep) from_step = NULL;

	ledger_open(&fixture);
	clawt_provenance_record(fixture.ledger, shell);
	from_step = clawt_provenance_step_from_turn(step, "turn-r", "task-r");
	clawt_provenance_record(fixture.ledger, from_step);

	/* Not even in the queue. */
	rows = clawt_provenance_steps_for_turn(fixture.ledger, "turn-r", NULL);
	g_assert_cmpuint(rows->len, ==, 2);
	g_assert_null(strstr(((ClawtProvenanceStep *)g_ptr_array_index(rows, 0))
	                         ->detail, TOKEN_IN_A_COMMAND));
	g_assert_null(strstr(((ClawtProvenanceStep *)g_ptr_array_index(rows, 1))
	                         ->detail, TOKEN_IN_A_COMMAND));

	clawt_provenance_flush(fixture.ledger);
	g_assert_false(ledger_files_contain(fixture.path, TOKEN_IN_A_COMMAND));
	/* the rest of the command is still there to read */
	g_assert_true(ledger_files_contain(fixture.path, "gh pr list"));

	ledger_close(&fixture);
}

/*
 * #149 review, finding 4: a URL's password, and a key a preview's cut
 * goes through -- in a clawtilla tool's argument (clipped here) and in a
 * runtime step (clipped before it arrives).  Neither leaves a byte of
 * the secret in the database or its log; the rest of each line does.
 */
#define URL_PASSWORD "hunter2pass"
#define CUT_KEY_TOOL "sk-ant-api03-QZXWvutsrqponmlkjihgfedcba0123456789ABCD"
#define CUT_KEY_STEP "sk-ant-api03-YKJP"

static void
test_ledger_redacts_urls_and_cut_keys(void)
{
	Ledger fixture = { 0 };
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(GString) query = g_string_new(NULL);
	g_autoptr(GString) clipped = g_string_new(NULL);
	g_autoptr(ClawtProvenanceStep) url_row = NULL;
	g_autoptr(ClawtProvenanceStep) tool_row = NULL;
	g_autoptr(ClawtProvenanceStep) step_row = NULL;
	g_autoptr(ClawtTurnStep) url_step = NULL;
	g_autoptr(ClawtTurnStep) cut_step = NULL;
	g_autofree gchar *wire = NULL;
	g_autofree gchar *detail = NULL;

	ledger_open(&fixture);

	/* A shell step that clones with a password in the URL. */
	url_step = clawt_turn_step_new(
		CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL, "Bash",
		"git clone https://bob:" URL_PASSWORD "@example.org/r.git", FALSE);
	url_row = clawt_provenance_step_from_turn(url_step, "turn-u", "task-u");
	g_assert_null(strstr(url_row->detail, URL_PASSWORD));
	g_assert_nonnull(strstr(url_row->detail, "https://bob:"));
	g_assert_nonnull(strstr(url_row->detail, "@example.org/r.git"));
	clawt_provenance_record(fixture.ledger, url_row);

	/*
	 * A tool argument whose 160-character cut lands 17 characters into
	 * a key: what is left of the key is too short for its shape.
	 */
	g_string_append_printf(query, "%0142d " CUT_KEY_TOOL " and more", 7);
	wire = g_strdup_printf("{\"query\":\"%s\"}", query->str);
	g_assert_true(json_parser_load_from_data(parser, wire, -1, NULL));
	detail = clawt_provenance_tool_detail(
		"clawtilla_memory_search",
		json_node_get_object(json_parser_get_root(parser)));
	g_assert_nonnull(detail);
	g_assert_null(strstr(detail, "QZXW"));
	g_assert_null(strstr(detail, "sk-ant-api03-"));
	g_assert_true(g_str_has_suffix(detail, "..."));
	tool_row = clawt_provenance_step_new(CLAWT_PROVENANCE_CLASS_CLAWTILLA);
	tool_row->turn = g_strdup("turn-u");
	tool_row->tool = g_strdup("clawtilla_memory_search");
	tool_row->detail = g_steal_pointer(&detail);
	clawt_provenance_record(fixture.ledger, tool_row);

	/* A runtime preview, clipped (and "..."-ended) through a key. */
	g_string_append_printf(clipped, "%0142d " CUT_KEY_STEP "...", 7);
	g_assert_cmpuint(g_utf8_strlen(clipped->str, -1), >=, 160);
	cut_step = clawt_turn_step_new(CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL,
	                               "Bash", clipped->str, FALSE);
	step_row = clawt_provenance_step_from_turn(cut_step, "turn-u", "task-u");
	g_assert_null(strstr(step_row->detail, "YKJP"));
	clawt_provenance_record(fixture.ledger, step_row);

	clawt_provenance_flush(fixture.ledger);
	g_assert_false(ledger_files_contain(fixture.path, URL_PASSWORD));
	g_assert_false(ledger_files_contain(fixture.path, "QZXW"));
	g_assert_false(ledger_files_contain(fixture.path, "YKJP"));
	g_assert_true(ledger_files_contain(fixture.path, "@example.org/r.git"));

	ledger_close(&fixture);
}

/*
 * VENTURE #178: the command-line password shapes the redactor learned --
 * curl -u, a MySQL client's -p, an environment name that says PASS or
 * KEY -- leave no byte of the password in the database or its log.
 */
#define CMDLINE_PASSWORD "s3cr3tCmdPass"

static void
test_ledger_redacts_command_line_passwords(void)
{
	static const gchar *const commands[] = {
		"curl -u bob:" CMDLINE_PASSWORD " https://example.org/api",
		"mysql -uroot -p" CMDLINE_PASSWORD " shop < dump.sql",
		"SMTP_PASS=" CMDLINE_PASSWORD " ./send-mail",
		NULL
	};
	Ledger fixture = { 0 };
	guint i;

	ledger_open(&fixture);

	for (i = 0; commands[i] != NULL; i++) {
		g_autoptr(ClawtTurnStep) step = clawt_turn_step_new(
			CLAWT_STEP_TOOL, "kudu", "dm:a:b", NULL, "Bash", commands[i],
			FALSE);
		g_autoptr(ClawtProvenanceStep) row =
			clawt_provenance_step_from_turn(step, "turn-c", "task-c");

		g_assert_nonnull(row);
		g_assert_null(strstr(row->detail, CMDLINE_PASSWORD));
		clawt_provenance_record(fixture.ledger, row);
	}

	clawt_provenance_flush(fixture.ledger);
	g_assert_false(ledger_files_contain(fixture.path, CMDLINE_PASSWORD));
	g_assert_true(ledger_files_contain(fixture.path, "https://example.org/api"));

	ledger_close(&fixture);
}

/*
 * R6: a clawtilla_browser_fill_secret call records its name and no
 * value -- not the reference it was called with, not anything else.
 */
static void
test_secret_tools_record_nothing(void)
{
	Ledger fixture = { 0 };
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(ClawtProvenanceStep) row = NULL;
	g_autofree gchar *detail = NULL;
	JsonObject *arguments;

	g_assert_true(json_parser_load_from_data(parser,
		"{\"secret\":\"secret-ref:9f8e7d6c5b4a\",\"selector\":\"#pw\","
		"\"submit\":true}", -1, NULL));
	arguments = json_node_get_object(json_parser_get_root(parser));

	g_assert_null(clawt_provenance_tool_detail(
		"clawtilla_browser_fill_secret", arguments));
	g_assert_null(clawt_provenance_tool_detail("clawtilla_secret_ref",
	                                           arguments));

	/*
	 * The name guard is what holds here: `name` is an argument the
	 * preview would otherwise choose, and on clawtilla_secret_ref it is
	 * the vault entry.
	 */
	{
		g_autoptr(JsonParser) entry = json_parser_new();

		g_assert_true(json_parser_load_from_data(entry,
			"{\"name\":\"site-pass\"}", -1, NULL));
		g_assert_null(clawt_provenance_tool_detail(
			"clawtilla_secret_ref",
			json_node_get_object(json_parser_get_root(entry))));
		g_assert_null(clawt_provenance_tool_detail(
			"mcp__clawtilla__clawtilla_secret_ref",
			json_node_get_object(json_parser_get_root(entry))));
	}

	/* An argument that names a secret is skipped on any tool. */
	{
		g_autoptr(JsonParser) other = json_parser_new();

		g_assert_true(json_parser_load_from_data(other,
			"{\"password\":\"hunter2\",\"url\":\"https://example.org\"}",
			-1, NULL));
		detail = clawt_provenance_tool_detail(
			"clawtilla_browser_open",
			json_node_get_object(json_parser_get_root(other)));
		g_assert_cmpstr(detail, ==, "https://example.org");
	}

	ledger_open(&fixture);
	row = clawt_provenance_step_new(CLAWT_PROVENANCE_CLASS_CLAWTILLA);
	row->tool = g_strdup("clawtilla_browser_fill_secret");
	row->turn = g_strdup("turn-s");
	row->detail = clawt_provenance_tool_detail(row->tool, arguments);
	clawt_provenance_record(fixture.ledger, row);
	clawt_provenance_flush(fixture.ledger);

	g_assert_true(ledger_files_contain(fixture.path,
	                                   "clawtilla_browser_fill_secret"));
	g_assert_false(ledger_files_contain(fixture.path, "secret-ref:"));
	g_assert_false(ledger_files_contain(fixture.path, "9f8e7d6c5b4a"));

	ledger_close(&fixture);
}

/* ── R4: real libreclaw step frames ──────────────────────────────── */

typedef struct {
	ClawtProvenance *ledger;
	guint            steps;
	gboolean         added;
} Frames;

static void
on_frame_link_added(ClawtLinkServer *server, const gchar *agent_id,
                    gpointer data)
{
	Frames *frames = data;

	(void)server;
	(void)agent_id;
	frames->added = TRUE;
}

/* What the daemon does with a step, minus the turn lookup. */
static void
on_frame_step(ClawtLinkServer *server, ClawtTurnStep *step, gpointer data)
{
	Frames *frames = data;
	g_autoptr(ClawtProvenanceStep) row = clawt_provenance_step_from_turn(
		step, "turn-frames", "task-frames");

	(void)server;
	frames->steps++;

	if (row != NULL)
		clawt_provenance_record(frames->ledger, row);
}

static gboolean
pump_until(gboolean *flag, guint *count, guint want, guint max_ms)
{
	gint64 deadline = g_get_monotonic_time() +
	                  (gint64)max_ms * G_TIME_SPAN_MILLISECOND;

	while (g_get_monotonic_time() < deadline) {
		if (flag != NULL && *flag)
			return TRUE;
		if (count != NULL && *count >= want)
			return TRUE;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}

	return FALSE;
}

static void
test_real_step_frames(void)
{
	Ledger fixture = { 0 };
	Frames frames = { 0 };
	g_autoptr(ClawtLinkServer) server = NULL;
	g_autoptr(LcClawtillaChannel) channel = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *socket_path = NULL;
	ClawtProvenanceStep *row;

	ledger_open(&fixture);
	frames.ledger = fixture.ledger;
	socket_path = g_build_filename(fixture.dir, "agents.sock", NULL);
	server = clawt_link_server_new(socket_path);
	g_signal_connect(server, "link-added", G_CALLBACK(on_frame_link_added),
	                 &frames);
	g_signal_connect(server, "step", G_CALLBACK(on_frame_step), &frames);
	g_assert_true(clawt_link_server_start(server, &error));
	g_assert_no_error(error);

	channel = lc_clawtilla_channel_new(socket_path, "kudu");
	lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
	g_assert_true(pump_until(&frames.added, NULL, 0, 3000));

	/*
	 * The frames libreclaw's session makes for these calls: a tool step
	 * whose detail is the preview of `file_path` (or `command`), and a
	 * failure with the name and nothing else.
	 */
	{
		LcTurnStep *write = lc_turn_step_new(LC_TURN_STEP_TOOL, NULL, "Write",
		                                     "/w/tasks/x/src/new.c", FALSE);
		LcTurnStep *edit = lc_turn_step_new(LC_TURN_STEP_TOOL, NULL, "Edit",
		                                    "/w/tasks/x/src/foo.c", FALSE);
		LcTurnStep *bash = lc_turn_step_new(LC_TURN_STEP_TOOL, NULL, "Bash",
		                                    "sed -i s/a/b/ src/foo.c", FALSE);
		LcTurnStep *read = lc_turn_step_new(LC_TURN_STEP_TOOL, NULL, "Read",
		                                    "/w/tasks/x/src/foo.c", FALSE);
		LcTurnStep *failed = lc_turn_step_new(LC_TURN_STEP_TOOL, NULL, "Edit",
		                                      NULL, TRUE);

		lc_channel_send_step(LC_CHANNEL(channel), "dm:kudu:sandcat", write);
		lc_channel_send_step(LC_CHANNEL(channel), "dm:kudu:sandcat", read);
		lc_channel_send_step(LC_CHANNEL(channel), "dm:kudu:sandcat", edit);
		lc_channel_send_step(LC_CHANNEL(channel), "dm:kudu:sandcat", bash);
		lc_channel_send_step(LC_CHANNEL(channel), "dm:kudu:sandcat", failed);

		lc_turn_step_free(write);
		lc_turn_step_free(edit);
		lc_turn_step_free(bash);
		lc_turn_step_free(read);
		lc_turn_step_free(failed);
	}

	g_assert_true(pump_until(NULL, &frames.steps, 5, 3000));
	clawt_provenance_flush(fixture.ledger);

	rows = clawt_provenance_steps_for_turn(fixture.ledger, "turn-frames",
	                                       &error);
	g_assert_no_error(error);
	g_assert_cmpuint(rows->len, ==, 4);  /* the Read is not kept */

	row = g_ptr_array_index(rows, 0);
	g_assert_cmpstr(row->tool, ==, "Write");
	g_assert_cmpstr(row->step_class, ==, CLAWT_PROVENANCE_CLASS_FILE);
	g_assert_cmpstr(row->path, ==, "/w/tasks/x/src/new.c");
	g_assert_cmpstr(row->agent, ==, "kudu");
	g_assert_cmpstr(row->room, ==, "dm:kudu:sandcat");

	row = g_ptr_array_index(rows, 1);
	g_assert_cmpstr(row->tool, ==, "Edit");
	g_assert_cmpstr(row->path, ==, "/w/tasks/x/src/foo.c");

	row = g_ptr_array_index(rows, 2);
	g_assert_cmpstr(row->tool, ==, "Bash");
	g_assert_cmpstr(row->step_class, ==, CLAWT_PROVENANCE_CLASS_SHELL);
	g_assert_null(row->path);
	g_assert_cmpstr(row->detail, ==, "sed -i s/a/b/ src/foo.c");

	row = g_ptr_array_index(rows, 3);
	g_assert_cmpstr(row->step_class, ==, CLAWT_PROVENANCE_CLASS_FILE_FAILED);

	g_clear_object(&channel);
	clawt_link_server_stop(server);
	while (g_main_context_iteration(NULL, FALSE))
		;
	ledger_close(&fixture);
}

/* ── The git half ────────────────────────────────────────────────── */

/* The value lines of @key in HEAD's trailers, joined with commas. */
static gchar *
head_trailer(const gchar *checkout, const gchar *key)
{
	g_autofree gchar *format = g_strdup_printf(
		"--format=%%(trailers:key=%s,valueonly,separator=%%x2C)", key);

	return GIT_OUT(checkout, "log", "-1", format);
}

/* Installs and writes a turn, the way checkout open and turn start do. */
static void
start_turn(const gchar *checkout, const gchar *turn)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_provenance_write_turn(checkout, "task-01kudu",
	                                          "kudu", turn, "msg-01ask",
	                                          &error));
	g_assert_no_error(error);
}

static void
check_trailers_survive(const gchar *checkout)
{
	g_autofree gchar *task = NULL;
	g_autofree gchar *agent = NULL;
	g_autofree gchar *turn = NULL;
	g_autofree gchar *request = NULL;
	g_autofree gchar *author = NULL;

	/* R1: a commit carries all four. */
	start_turn(checkout, "turn-01one");
	write_file(checkout, "src/foo.c", "one\nTWO\nthree\n");
	GIT(checkout, "commit", "-q", "-am", "fix(foo): bound the read");

	task = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TASK);
	agent = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_AGENT);
	turn = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TURN);
	request = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_REQUEST);
	g_assert_cmpstr(task, ==, "task-01kudu");
	g_assert_cmpstr(agent, ==, "kudu");
	g_assert_cmpstr(turn, ==, "turn-01one");
	g_assert_cmpstr(request, ==, "msg-01ask");

	/* Committed as the agent, from the checkout's own identity. */
	author = GIT_OUT(checkout, "log", "-1", "--format=%an <%ae>");
	g_assert_cmpstr(author, ==, "kudu <kudu@clawtilla.invalid>");

	/* --amend in a later turn: kept, and that turn added beside it. */
	g_clear_pointer(&turn, g_free);
	g_clear_pointer(&task, g_free);
	start_turn(checkout, "turn-02two");
	GIT(checkout, "commit", "-q", "--amend", "-m", "fix(foo): bound it");
	turn = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TURN);
	task = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TASK);
	g_assert_cmpstr(turn, ==, "turn-02two");
	g_assert_cmpstr(task, ==, "task-01kudu");

	/* --amend --no-edit keeps the old message, trailers and all, once. */
	g_clear_pointer(&turn, g_free);
	GIT(checkout, "commit", "-q", "--amend", "--no-edit");
	turn = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TURN);
	g_assert_cmpstr(turn, ==, "turn-02two");

	/* A squash without an editor: two commits folded by reset --soft. */
	g_clear_pointer(&turn, g_free);
	g_clear_pointer(&task, g_free);
	start_turn(checkout, "turn-03three");
	write_file(checkout, "src/foo.c", "one\nTWO\nTHREE\n");
	GIT(checkout, "commit", "-q", "-am", "wip");
	write_file(checkout, "src/bar.c", "bar\n");
	GIT(checkout, "add", "src/bar.c");
	GIT(checkout, "commit", "-q", "-m", "wip 2");
	GIT(checkout, "reset", "-q", "--soft", "HEAD~2");
	GIT(checkout, "commit", "-q", "-m", "squashed");
	turn = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TURN);
	task = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TASK);
	g_assert_cmpstr(turn, ==, "turn-03three");
	g_assert_cmpstr(task, ==, "task-01kudu");

	/* And --no-verify does not skip it: prepare-commit-msg always runs. */
	g_clear_pointer(&turn, g_free);
	write_file(checkout, "src/baz.c", "baz\n");
	GIT(checkout, "add", "src/baz.c");
	GIT(checkout, "commit", "-q", "--no-verify", "-m", "no verify");
	turn = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TURN);
	g_assert_cmpstr(turn, ==, "turn-03three");
}

/* R1 and R2, on a worktree: the operator's repository is not touched. */
static void
test_worktree_trailers_and_operator_untouched(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-git-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *checkout = g_build_filename(root, "tasks", "01kudu",
	                                              NULL);
	g_autofree gchar *config_before = NULL;
	g_autofree gchar *config_after = NULL;
	g_autofree gchar *config_path = g_build_filename(repo, ".git", "config",
	                                                 NULL);
	g_autofree gchar *hooks_before = NULL;
	g_autofree gchar *hooks_after = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *email = NULL;
	g_autofree gchar *main_trailers = NULL;
	g_autofree gchar *ran = NULL;
	g_autofree gchar *ran_path = g_build_filename(repo, ".git",
	                                              "operator-hook-ran", NULL);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) before_lines = NULL;
	g_auto(GStrv) after_lines = NULL;
	guint i;

	g_assert_true(g_file_get_contents(config_path, &config_before, NULL,
	                                  NULL));
	{
		g_autofree gchar *hooks = g_build_filename(repo, ".git", "hooks",
		                                           NULL);
		hooks_before = run_in(hooks, (const gchar *const[]){ "ls", "-l",
		                                                     NULL });
	}

	g_assert_true(clawt_task_checkout_create(repo, NULL, checkout,
	                                         "clawtilla/01kudu",
	                                         CLAWT_CHECKOUT_WORKTREE, NULL,
	                                         &error));
	g_assert_no_error(error);
	g_assert_true(clawt_provenance_install(checkout, TRUE, "kudu",
	                                       "kudu@clawtilla.invalid", TRUE,
	                                       &error));
	g_assert_no_error(error);

	check_trailers_survive(checkout);

	/* The operator's own hook still ran in the checkout, through its shim. */
	g_assert_true(g_file_get_contents(ran_path, &ran, NULL, NULL));
	g_assert_nonnull(strstr(ran, "ran"));

	/* R2: identity, hooks and hooksPath in the operator's repository. */
	name = GIT_OUT(repo, "config", "user.name");
	email = GIT_OUT(repo, "config", "user.email");
	g_assert_cmpstr(name, ==, "Operator");
	g_assert_cmpstr(email, ==, "op@example.org");
	{
		g_autofree gchar *hooks = g_build_filename(repo, ".git", "hooks",
		                                           NULL);
		hooks_after = run_in(hooks, (const gchar *const[]){ "ls", "-l",
		                                                    NULL });
	}
	g_assert_cmpstr(hooks_before, ==, hooks_after);

	/*
	 * The shared configuration differs by exactly one line: the
	 * extension that lets a worktree have keys of its own.
	 */
	g_assert_true(g_file_get_contents(config_path, &config_after, NULL,
	                                  NULL));
	before_lines = g_strsplit(config_before, "\n", -1);
	after_lines = g_strsplit(config_after, "\n", -1);
	for (i = 0; after_lines[i] != NULL; i++) {
		gchar *line = g_strstrip(after_lines[i]);

		g_assert_null(strstr(line, "hooksPath"));
		g_assert_null(strstr(line, "kudu"));
	}
	g_assert_nonnull(strstr(config_after, "worktreeConfig = true"));
	g_assert_cmpuint(g_strv_length(after_lines), <=,
	                 g_strv_length(before_lines) + 2);

	/* A commit in the operator's own work tree: their name, no trailers. */
	write_file(repo, "src/foo.c", "operator\ntwo\nthree\n");
	GIT(repo, "commit", "-q", "-am", "chore: by hand");
	main_trailers = GIT_OUT(repo, "log", "-1", "--format=%an|%(trailers)");
	g_assert_cmpstr(main_trailers, ==, "Operator|");

	clawt_test_remove_tree(root);
}

/* R1 on a clone, whose hook path is relative so a guest finds it too. */
static void
test_clone_trailers(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-clone-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *checkout = g_build_filename(root, "tasks", "01kudu",
	                                              NULL);
	g_autofree gchar *hooks_path = NULL;
	g_autofree gchar *name = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_task_checkout_create(repo, NULL, checkout,
	                                         "clawtilla/01kudu",
	                                         CLAWT_CHECKOUT_CLONE, NULL,
	                                         &error));
	g_assert_true(clawt_provenance_install(checkout, FALSE, "kudu",
	                                       "kudu@clawtilla.invalid", TRUE,
	                                       &error));
	g_assert_no_error(error);

	hooks_path = GIT_OUT(checkout, "config", "core.hooksPath");
	g_assert_false(g_path_is_absolute(hooks_path));

	check_trailers_survive(checkout);

	name = GIT_OUT(repo, "config", "user.name");
	g_assert_cmpstr(name, ==, "Operator");

	clawt_test_remove_tree(root);
}

/* A turn file is never written where no hook was installed. */
static void
test_turn_file_only_where_installed(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-none-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autoptr(GError) error = NULL;

	g_assert_false(clawt_provenance_write_turn(repo, "task-1", "kudu",
	                                           "turn-1", NULL, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);

	/* and a newline cannot forge a second trailer */
	{
		g_autofree gchar *checkout = g_build_filename(root, "c", NULL);
		g_autofree gchar *trailer = NULL;

		g_clear_error(&error);
		g_assert_true(clawt_task_checkout_create(repo, NULL, checkout,
		                                         "clawtilla/c",
		                                         CLAWT_CHECKOUT_CLONE, NULL,
		                                         &error));
		g_assert_true(clawt_provenance_install(checkout, FALSE, "kudu",
		                                       "kudu@clawtilla.invalid",
		                                       TRUE, &error));
		g_assert_true(clawt_provenance_write_turn(
			checkout, "task-1", "kudu", "turn-1\nClawtilla-Task: task-evil",
			NULL, &error));
		write_file(checkout, "x", "x\n");
		GIT(checkout, "add", "x");
		GIT(checkout, "commit", "-q", "-m", "x");
		trailer = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TASK);
		g_assert_cmpstr(trailer, ==, "task-1");
	}

	clawt_test_remove_tree(root);
}

/* A task checkout of @repo, as checkout open makes one for a host agent. */
static gchar *
make_worktree(const gchar *root, const gchar *repo)
{
	g_autofree gchar *checkout = g_build_filename(root, "tasks", "01kudu",
	                                              NULL);
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_task_checkout_create(repo, NULL, checkout,
	                                         "clawtilla/01kudu",
	                                         CLAWT_CHECKOUT_WORKTREE, NULL,
	                                         &error));
	g_assert_no_error(error);

	return g_steal_pointer(&checkout);
}

/*
 * checkout.identity: operator.  The checkout has no identity of its
 * own, so a commit is the operator's, and the trailers still say which
 * task and turn made it.
 */
static void
test_operator_identity(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-op-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *checkout = make_worktree(root, repo);
	g_autofree gchar *own = NULL;
	g_autofree gchar *author = NULL;
	g_autofree gchar *task = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(clawt_provenance_install(checkout, TRUE, NULL, NULL, TRUE,
	                                       &error));
	g_assert_no_error(error);

	own = GIT_OUT(checkout, "config", "--worktree", "--list");
	g_assert_null(strstr(own, "user."));
	g_assert_nonnull(strstr(own, "core.hookspath="));

	start_turn(checkout, "turn-01one");
	write_file(checkout, "src/foo.c", "one\nTWO\nthree\n");
	GIT(checkout, "commit", "-q", "-am", "fix(foo): bound the read");

	author = GIT_OUT(checkout, "log", "-1", "--format=%an <%ae>");
	g_assert_cmpstr(author, ==, "Operator <op@example.org>");
	task = head_trailer(checkout, CLAWT_PROVENANCE_TRAILER_TASK);
	g_assert_cmpstr(task, ==, "task-01kudu");

	clawt_test_remove_tree(root);
}

/*
 * checkout.trailers: false.  No commit carries a Clawtilla trailer, an
 * amend included, and the repository's own prepare-commit-msg and
 * pre-commit still run.
 */
static void
test_trailers_off(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-off-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *checkout = NULL;
	g_autofree gchar *hook = g_build_filename(repo, ".git", "hooks",
	                                          "prepare-commit-msg", NULL);
	g_autofree gchar *ran_path = g_build_filename(repo, ".git",
	                                              "operator-hook-ran", NULL);
	g_autofree gchar *author = NULL;
	g_autofree gchar *trailers = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(g_file_set_contents(hook,
		"#!/bin/sh\n"
		"git interpret-trailers --in-place --trailer 'Reviewed-by: Operator' "
		"\"$1\"\n", -1, NULL));
	g_assert_cmpint(g_chmod(hook, 0755), ==, 0);
	checkout = make_worktree(root, repo);

	g_assert_true(clawt_provenance_install(checkout, TRUE, "kudu",
	                                       "kudu@clawtilla.invalid", FALSE,
	                                       &error));
	g_assert_no_error(error);

	start_turn(checkout, "turn-01one");
	write_file(checkout, "src/foo.c", "one\nTWO\nthree\n");
	GIT(checkout, "commit", "-q", "-am", "fix(foo): bound the read");

	author = GIT_OUT(checkout, "log", "-1", "--format=%an <%ae>");
	g_assert_cmpstr(author, ==, "kudu <kudu@clawtilla.invalid>");
	trailers = GIT_OUT(checkout, "log", "-1", "--format=%(trailers:only)");
	g_assert_cmpstr(trailers, ==, "Reviewed-by: Operator");
	g_assert_true(g_file_test(ran_path, G_FILE_TEST_EXISTS));

	g_clear_pointer(&trailers, g_free);
	start_turn(checkout, "turn-02two");
	GIT(checkout, "commit", "-q", "--amend", "-m", "fix(foo): bound it");
	trailers = GIT_OUT(checkout, "log", "-1", "--format=%(trailers:only)");
	g_assert_null(strstr(trailers, "Clawtilla-"));

	clawt_test_remove_tree(root);
}

/* Blame: trailers, a human commit, uncommitted lines, refusals. */
static void
test_blame(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-blame-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *checkout = g_build_filename(root, "tasks", "01kudu",
	                                              NULL);
	g_autofree gchar *file = NULL;
	g_autofree gchar *outside = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	JsonObject *top;
	JsonArray *commits;
	JsonObject *commit;
	JsonObject *trailers;

	g_assert_true(clawt_task_checkout_create(repo, NULL, checkout,
	                                         "clawtilla/01kudu",
	                                         CLAWT_CHECKOUT_WORKTREE, NULL,
	                                         &error));
	g_assert_true(clawt_provenance_install(checkout, TRUE, "kudu",
	                                       "kudu@clawtilla.invalid", TRUE,
	                                       &error));
	start_turn(checkout, "turn-01one");
	write_file(checkout, "src/foo.c", "one\nTWO\nthree\n");
	GIT(checkout, "commit", "-q", "-am", "fix(foo): bound the read");

	/* Line 2 is the agent's, line 1 the operator's: two answers. */
	file = g_build_filename(checkout, "src", "foo.c", NULL);
	answer = clawt_provenance_blame(file, NULL, NULL, 1, 2, &error);
	g_assert_no_error(error);
	top = json_node_get_object(answer);
	g_assert_cmpstr(json_object_get_string_member(top, "path"), ==,
	                "src/foo.c");
	commits = json_object_get_array_member(top, "commits");
	g_assert_cmpuint(json_array_get_length(commits), ==, 2);

	commit = json_array_get_object_element(commits, 0);
	g_assert_cmpstr(json_object_get_string_member(commit, "summary"), ==,
	                "feat: the start");
	g_assert_cmpstr(json_object_get_string_member(commit, "email"), ==,
	                "op@example.org");
	trailers = json_object_get_object_member(commit, "trailers");
	g_assert_cmpuint(json_object_get_size(trailers), ==, 0);
	/* no trailers: the branches are asked, and none of ours contains it */
	g_assert_true(json_object_has_member(commit, "branch_tasks"));

	commit = json_array_get_object_element(commits, 1);
	trailers = json_object_get_object_member(commit, "trailers");
	g_assert_cmpstr(json_array_get_string_element(
		json_object_get_array_member(trailers, CLAWT_PROVENANCE_TRAILER_TASK),
		0), ==, "task-01kudu");
	g_assert_false(json_object_has_member(commit, "branch_tasks"));
	g_clear_pointer(&answer, json_node_unref);

	/* A trailer-less commit on the clawtilla/ branch is found by branch. */
	GIT(checkout, "config", "--worktree", "core.hooksPath", "/nonexistent");
	write_file(checkout, "src/foo.c", "one\nTWO\nthree\nfour\n");
	GIT(checkout, "commit", "-q", "-am", "no trailers");
	answer = clawt_provenance_blame("src/foo.c", checkout, NULL, 4, 4, &error);
	g_assert_no_error(error);
	commit = json_array_get_object_element(json_object_get_array_member(
		json_node_get_object(answer), "commits"), 0);
	g_assert_cmpstr(json_array_get_string_element(
		json_object_get_array_member(commit, "branch_tasks"), 0), ==,
		"task-01kudu");
	g_clear_pointer(&answer, json_node_unref);

	/* Uncommitted, and a file git does not track yet. */
	write_file(checkout, "src/foo.c", "one\nTWO\nthree\nfour\nfive\n");
	write_file(checkout, "src/new.c", "new\n");
	answer = clawt_provenance_blame("src/foo.c", checkout, NULL, 5, 5, &error);
	g_assert_no_error(error);
	commit = json_array_get_object_element(json_object_get_array_member(
		json_node_get_object(answer), "commits"), 0);
	g_assert_true(json_object_get_boolean_member(commit, "uncommitted"));
	g_clear_pointer(&answer, json_node_unref);
	answer = clawt_provenance_blame("src/new.c", checkout, NULL, 1, 1, &error);
	g_assert_no_error(error);
	commit = json_array_get_object_element(json_object_get_array_member(
		json_node_get_object(answer), "commits"), 0);
	g_assert_true(json_object_get_boolean_member(commit, "uncommitted"));
	g_clear_pointer(&answer, json_node_unref);

	/* Outside a repository, and out of the repository named: refused. */
	outside = g_build_filename(root, "loose.txt", NULL);
	g_assert_true(g_file_set_contents(outside, "x\n", -1, NULL));
	answer = clawt_provenance_blame(outside, NULL, NULL, 1, 1, &error);
	g_assert_null(answer);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	answer = clawt_provenance_blame("../../loose.txt", checkout, NULL, 1, 1,
	                                &error);
	g_assert_null(answer);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);

	clawt_test_remove_tree(root);
}

/* A SHA-256 repository's names are 64 digits, and blame reads them. */
static void
test_blame_sha256(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-sha256-XXXXXX",
	                                        NULL);
	g_autofree gchar *repo = g_build_filename(root, "repo", NULL);
	g_autofree gchar *file = g_build_filename(repo, "a.txt", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	JsonArray *commits;
	JsonObject *commit;

	g_assert_cmpint(g_mkdir_with_parents(repo, 0700), ==, 0);
	GIT(repo, "init", "-q", "--object-format=sha256");
	GIT(repo, "config", "user.name", "Operator");
	GIT(repo, "config", "user.email", "op@example.org");
	write_file(repo, "a.txt", "one\ntwo\n");
	GIT(repo, "add", "a.txt");
	GIT(repo, "commit", "-q", "-m", "feat: the start");

	answer = clawt_provenance_blame(file, NULL, NULL, 1, 2, &error);
	g_assert_no_error(error);
	commits = json_object_get_array_member(json_node_get_object(answer),
	                                       "commits");
	g_assert_cmpuint(json_array_get_length(commits), ==, 1);
	commit = json_array_get_object_element(commits, 0);
	g_assert_cmpstr(json_object_get_string_member(commit, "summary"), ==,
	                "feat: the start");

	clawt_test_remove_tree(root);
}

/* ── A repository nobody vouches for (#149 review) ───────────────── */

/*
 * A script that leaves a marker named @name in @markers when run, then
 * passes its input through -- what a filter, a textconv or a hook does.
 */
static void
write_marker_script(const gchar *root, const gchar *markers,
                    const gchar *name)
{
	g_autofree gchar *path = g_strdup_printf("%s/%s.sh", root, name);
	g_autofree gchar *text = g_strdup_printf(
		"#!/bin/sh\ntouch '%s/%s'\ncat\n", markers, name);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0755), ==, 0);
}

static guint
count_markers(const gchar *markers)
{
	g_autoptr(GDir) dir = g_dir_open(markers, 0, NULL);
	guint n = 0;

	while (dir != NULL && g_dir_read_name(dir) != NULL)
		n++;

	return n;
}

/*
 * A repository whose own configuration names a program for everything
 * the commands `why` runs could be made to start: an fsmonitor hook, a
 * textconv and a diff command, a clean/smudge filter and a long-running
 * filter process, an external diff, and gpg for a signature check.
 * (@secret is for the caller's blame.ignoreRevsFile.)  One commit, and a
 * change to it
 * in the work tree, so blame reads the work tree as well as history.
 */
static gchar *
make_hostile_repo(const gchar *root, const gchar *markers,
                  const gchar *secret)
{
	g_autofree gchar *repo = g_build_filename(root, "hostile", NULL);
	static const gchar *const names[] = { "fsmonitor", "textconv", "diffcmd",
	                                      "clean", "smudge", "process",
	                                      "external", "gpg", NULL };
	guint i;

	g_assert_cmpint(g_mkdir_with_parents(markers, 0755), ==, 0);
	for (i = 0; names[i] != NULL; i++)
		write_marker_script(root, markers, names[i]);

	g_assert_cmpint(g_mkdir_with_parents(repo, 0755), ==, 0);
	GIT(repo, "init", "-q", "-b", "master");
	GIT(repo, "config", "user.name", "Agent");
	GIT(repo, "config", "user.email", "agent@example.org");
	write_file(repo, "f.txt", "a\nb\n");
	write_file(repo, ".gitattributes", "*.txt diff=evil filter=evil\n");
	write_file(repo, ".git/info/attributes", "*.txt filter=evil\n");
	GIT(repo, "add", "-A");
	GIT(repo, "commit", "-q", "-m", "one");
	write_file(repo, "f.txt", "a\nB\nc\n");

#define HOSTILE(key, name) \
	{ \
		g_autofree gchar *program = g_strdup_printf("%s/%s.sh", root, name); \
		GIT(repo, "config", key, program); \
	}
	HOSTILE("core.fsmonitor", "fsmonitor");
	HOSTILE("diff.evil.textconv", "textconv");
	HOSTILE("diff.evil.command", "diffcmd");
	HOSTILE("filter.evil.clean", "clean");
	HOSTILE("filter.evil.smudge", "smudge");
	HOSTILE("filter.evil.process", "process");
	HOSTILE("diff.external", "external");
	HOSTILE("gpg.program", "gpg");
#undef HOSTILE
	GIT(repo, "config", "log.showSignature", "true");
	(void)secret;

	return g_steal_pointer(&repo);
}

/*
 * Finding 1 (b): reading a hostile repository runs none of its programs
 * -- blame of the work tree and of a revision, the trailer and branch
 * reads blame makes for each commit, and the ancestry check -- and the
 * file blame.ignoreRevsFile names is never read out.
 */
static void
test_hostile_config_runs_nothing(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-hostile-XXXXXX",
	                                        NULL);
	g_autofree gchar *markers = g_build_filename(root, "markers", NULL);
	g_autofree gchar *secret = g_build_filename(root, "secret.txt", NULL);
	g_autofree gchar *repo = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;

	g_assert_true(g_file_set_contents(secret, "hunter2\n", -1, NULL));
	repo = make_hostile_repo(root, markers, secret);
	file = g_build_filename(repo, "f.txt", NULL);

	/* The work tree (uncommitted line 3) and history together. */
	answer = clawt_provenance_blame(file, NULL, NULL, 1, 3, &error);
	g_assert_cmpuint(count_markers(markers), ==, 0);
	g_assert_no_error(error);
	g_clear_pointer(&answer, json_node_unref);
	g_clear_pointer(&text, g_free);

	/* A revision. */
	answer = clawt_provenance_blame("f.txt", repo, "HEAD", 1, 2, &error);
	g_assert_cmpuint(count_markers(markers), ==, 0);
	g_assert_no_error(error);

	/* The ancestry check of the branch fallback. */
	(void)clawt_provenance_is_ancestor(repo, "HEAD", "HEAD");
	g_assert_cmpuint(count_markers(markers), ==, 0);
	g_clear_pointer(&answer, json_node_unref);
	g_clear_pointer(&text, g_free);

	/*
	 * blame.ignoreRevsFile naming a file: git would read it, and print
	 * its first line as an object name it cannot find.
	 */
	GIT(repo, "config", "blame.ignoreRevsFile", secret);
	answer = clawt_provenance_blame(file, NULL, NULL, 1, 3, &error);
	if (answer == NULL)
		text = g_strdup(error->message);
	else
		text = json_to_string(answer, FALSE);
	g_assert_null(strstr(text, "hunter2"));
	g_assert_no_error(error);

	clawt_test_remove_tree(root);
}

/*
 * Finding 2: a revision is never an option to git.  The injection is
 * refused with words of this file's own, and the secret is nowhere in
 * the error -- nor in what an agent would be told.
 */
static void
test_rev_is_never_an_option(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-rev-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *secret = g_build_filename(root, "secret.txt", NULL);
	g_autofree gchar *rev = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;

	g_assert_true(g_file_set_contents(secret, "hunter2\n", -1, NULL));
	rev = g_strdup_printf("--ignore-revs-file=%s", secret);

	answer = clawt_provenance_blame("src/foo.c", repo, rev, 1, 1, &error);
	g_assert_null(answer);
	g_assert_nonnull(error);
	g_assert_null(strstr(error->message, "hunter2"));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* A revision that names no commit: refused, git's words kept out. */
	answer = clawt_provenance_blame("src/foo.c", repo, "no-such-branch", 1,
	                                1, &error);
	g_assert_null(answer);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	/* A real one still answers. */
	answer = clawt_provenance_blame("src/foo.c", repo, "master", 1, 1, &error);
	g_assert_no_error(error);
	g_assert_nonnull(answer);

#ifdef CLAWT_PROVENANCE_NOT_YOURS
	/* What an agent is told of a git failure stops before git's words. */
	{
		g_autoptr(GError) git = g_error_new(
			CLAWT_ERROR, CLAWT_ERROR_FAILED,
			"git blame in /r failed: git said: fatal: hunter2");
		g_autofree gchar *said = clawt_provenance_error_for_agent(git);

		g_assert_null(strstr(said, "hunter2"));
		g_assert_true(g_str_has_prefix(said, "git blame in /r failed"));
	}
#endif

	clawt_test_remove_tree(root);
}

/*
 * Finding 5: a commit with a hundred thousand trailers is read as its
 * first 64, and says it was cut.
 */
static void
test_trailers_are_capped(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-cap-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *message = g_build_filename(root, "message", NULL);
	g_autoptr(GString) text = g_string_new("many trailers\n\n");
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	JsonObject *commit;
	JsonObject *trailers;
	guint i;

	for (i = 0; i < 100000; i++)
		g_string_append_printf(text, "Clawtilla-Turn: turn-%06u\n", i);
	g_assert_true(g_file_set_contents(message, text->str, -1, NULL));
	write_file(repo, "src/foo.c", "one\ntwo\nTHREE\n");
	GIT(repo, "-c", "core.hooksPath=/dev/null", "commit", "-q", "-a", "-F",
	    message);

	answer = clawt_provenance_blame("src/foo.c", repo, NULL, 3, 3, &error);
	g_assert_no_error(error);
	commit = json_array_get_object_element(json_object_get_array_member(
		json_node_get_object(answer), "commits"), 0);
	trailers = json_object_get_object_member(commit, "trailers");
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
		trailers, CLAWT_PROVENANCE_TRAILER_TURN)), <=, 64);
	g_assert_true(json_object_has_member(commit, "trailers_capped"));

	clawt_test_remove_tree(root);
}

#ifdef CLAWT_PROVENANCE_NOT_YOURS
/*
 * Finding 1 (a), the library's half: a confined blame refuses a file or
 * a repository outside its roots before git runs, and a repository whose
 * configuration moves its work tree out of them after.
 */
static void
test_blame_confined(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-conf-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *mine = g_build_filename(root, "mine", NULL);
	g_autofree gchar *elsewhere = g_build_filename(root, "elsewhere", NULL);
	g_autofree gchar *file = g_build_filename(repo, "src", "foo.c", NULL);
	g_autofree gchar *link = g_build_filename(mine, "link", NULL);
	const gchar *roots[] = { mine, NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;

	g_assert_cmpint(g_mkdir_with_parents(mine, 0755), ==, 0);

	/* Outside: refused, with the same words whether it exists or not. */
	answer = clawt_provenance_blame_within(file, NULL, NULL, 1, 1, roots,
	                                       &error);
	g_assert_null(answer);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_assert_cmpstr(error->message, ==, CLAWT_PROVENANCE_NOT_YOURS);
	g_clear_error(&error);

	/* Through a symbolic link inside the root: still outside. */
	g_assert_cmpint(symlink(repo, link), ==, 0);
	answer = clawt_provenance_blame_within("src/foo.c", link, NULL, 1, 1,
	                                       roots, &error);
	g_assert_null(answer);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
	g_clear_error(&error);

	/* A repository in the root whose work tree is put elsewhere. */
	{
		g_autofree gchar *inner = g_build_filename(mine, "repo", NULL);

		g_assert_cmpint(g_mkdir_with_parents(elsewhere, 0755), ==, 0);
		write_file(elsewhere, "f.txt", "x\n");
		g_assert_cmpint(g_mkdir_with_parents(inner, 0755), ==, 0);
		GIT(inner, "init", "-q", "-b", "master");
		GIT(inner, "config", "core.worktree", elsewhere);
		write_file(inner, "f.txt", "y\n");
		answer = clawt_provenance_blame_within("f.txt", inner, NULL, 1, 1,
		                                       roots, &error);
		g_assert_null(answer);
		g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
		g_clear_error(&error);
	}

	/* Inside: answered. */
	{
		const gchar *wide[] = { root, NULL };

		answer = clawt_provenance_blame_within(file, NULL, NULL, 1, 1, wide,
		                                       &error);
		g_assert_no_error(error);
		g_assert_nonnull(answer);
	}

	clawt_test_remove_tree(root);
}

/*
 * A repository cannot hold a worker for ever: a configuration that
 * includes a FIFO makes git wait on it, and the run is stopped.
 */
static void
test_git_is_given_a_deadline(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-fifo-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *fifo = g_build_filename(root, "fifo", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	gint64 started;

	g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);
	GIT(repo, "config", "include.path", fifo);
	clawt_provenance_set_git_timeout(2);

	started = g_get_monotonic_time();
	answer = clawt_provenance_blame("src/foo.c", repo, NULL, 1, 1, &error);
	g_assert_null(answer);
	g_assert_nonnull(error);
	g_assert_cmpint(g_get_monotonic_time() - started, <,
	                15 * G_TIME_SPAN_SECOND);

	clawt_provenance_set_git_timeout(0);
	clawt_test_remove_tree(root);
}
#endif

#ifdef CLAWT_PROVENANCE_HAS_CONFINE
#include "task/clawt-git-confine.h"
#endif

/*
 * #149 round 2, finding 1: a FIFO a repository includes in its
 * configuration, served by a writer that tells git processes apart, so
 * each sees a different configuration.  It serves the filter only to a
 * process whose command line holds "blame"; every other open gets an
 * empty file.  The listing of filter names that 7171a014 made before
 * blaming the work tree sees no filter, and the blame then runs one.
 */
typedef struct {
	gchar    *fifo;
	gchar    *evil;
	gint      stop;
	guint     served_evil;
	GThread  *thread;
} FifoServer;

/* Whether a process other than this one has @fifo open, and is blame. */
static gboolean
fifo_reader_is_blame(const gchar *fifo, gboolean *out_found)
{
	g_autoptr(GDir) proc = g_dir_open("/proc", 0, NULL);
	const gchar *pid;

	*out_found = FALSE;

	while (proc != NULL && (pid = g_dir_read_name(proc)) != NULL) {
		g_autofree gchar *fds = NULL;
		g_autoptr(GDir) dir = NULL;
		const gchar *fd;

		if (!g_ascii_isdigit(pid[0]) ||
		    (pid_t)g_ascii_strtoll(pid, NULL, 10) == getpid())
			continue;

		fds = g_build_filename("/proc", pid, "fd", NULL);
		dir = g_dir_open(fds, 0, NULL);

		while (dir != NULL && (fd = g_dir_read_name(dir)) != NULL) {
			g_autofree gchar *link = g_build_filename(fds, fd, NULL);
			g_autofree gchar *target = g_file_read_link(link, NULL);
			g_autofree gchar *cmdline_path = NULL;
			g_autofree gchar *cmdline = NULL;
			gsize length = 0;
			gsize i;

			if (g_strcmp0(target, fifo) != 0)
				continue;

			*out_found = TRUE;
			cmdline_path = g_build_filename("/proc", pid, "cmdline", NULL);
			if (!g_file_get_contents(cmdline_path, &cmdline, &length,
			                         NULL))
				return FALSE;

			for (i = 0; i < length; i += strlen(cmdline + i) + 1)
				if (g_strcmp0(cmdline + i, "blame") == 0)
					return TRUE;

			return FALSE;
		}
	}

	return FALSE;
}

static gpointer
fifo_serve(gpointer data)
{
	FifoServer *server = data;

	while (!g_atomic_int_get(&server->stop)) {
		gboolean blame = FALSE;
		gboolean found = FALSE;
		guint tries;
		gint fd;

		/* Blocks until a reader opens the other end. */
		fd = open(server->fifo, O_WRONLY | O_CLOEXEC);
		if (fd < 0)
			continue;

		if (g_atomic_int_get(&server->stop)) {
			close(fd);
			break;
		}

		/* The reader's fd shows in /proc a moment after the rendezvous. */
		for (tries = 0; tries < 200 && !found; tries++) {
			blame = fifo_reader_is_blame(server->fifo, &found);
			if (!found)
				g_usleep(5000);
		}

		if (blame) {
			if (write(fd, server->evil, strlen(server->evil)) > 0)
				g_atomic_int_inc((gint *)&server->served_evil);
		}

		close(fd);

		/*
		 * Let that reader go before opening again.  An open while it
		 * still holds the read end succeeds at once and is a writer
		 * again, so the reader never sees the end of the file: git sat
		 * on its configuration until its deadline, and the test failed
		 * by its own livelock whenever this thread won the race.
		 */
		for (tries = 0; tries < 400; tries++) {
			(void)fifo_reader_is_blame(server->fifo, &found);
			if (!found)
				break;
			g_usleep(5000);
		}
	}

	return NULL;
}

static void
fifo_server_start(FifoServer *server, const gchar *fifo, const gchar *evil)
{
	g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);
	server->fifo = g_strdup(fifo);
	server->evil = g_strdup(evil);
	server->thread = g_thread_new("fifo-server", fifo_serve, server);
}

static void
fifo_server_stop(FifoServer *server)
{
	gint fd;

	g_atomic_int_set(&server->stop, 1);

	/* Unblocks a writer waiting for a reader. */
	fd = open(server->fifo, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	g_thread_join(server->thread);
	if (fd >= 0)
		close(fd);

	g_free(server->fifo);
	g_free(server->evil);
}

/* The line numbers @commits gives as uncommitted, as "3,5". */
static gchar *
uncommitted_lines(JsonNode *answer)
{
	JsonArray *commits = json_object_get_array_member(
		json_node_get_object(answer), "commits");
	g_autoptr(GString) out = g_string_new(NULL);
	guint i;
	guint j;

	for (i = 0; i < json_array_get_length(commits); i++) {
		JsonObject *commit = json_array_get_object_element(commits, i);
		JsonArray *lines = json_object_get_array_member(commit, "lines");

		if (!json_object_get_boolean_member(commit, "uncommitted"))
			continue;

		for (j = 0; j < json_array_get_length(lines); j++)
			g_string_append_printf(out, "%s%" G_GINT64_FORMAT,
			                       out->len > 0 ? "," : "",
			                       json_array_get_int_element(lines, j));
	}

	return g_string_free(g_steal_pointer(&out), FALSE);
}

static void
test_filter_race_runs_nothing(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-race-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *markers = g_build_filename(root, "markers", NULL);
	g_autofree gchar *marker = g_build_filename(markers, "ran", NULL);
	g_autofree gchar *fifo = g_build_filename(repo, "inc", NULL);
	g_autofree gchar *evil = NULL;
	g_autofree gchar *file = g_build_filename(repo, "src", "foo.c", NULL);
	g_autofree gchar *lines = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	FifoServer server = { 0 };
	guint round;

	g_assert_cmpint(g_mkdir_with_parents(markers, 0755), ==, 0);

	/* The filter is chosen by attributes everywhere git looks for them. */
	write_file(repo, ".gitattributes", "*.c filter=evil\n");
	GIT(repo, "-c", "core.hooksPath=/dev/null", "add", ".gitattributes");
	GIT(repo, "-c", "core.hooksPath=/dev/null", "commit", "-q", "-m",
	    "attributes");
	write_file(repo, ".git/info/attributes", "* filter=evil\n");
	write_file(repo, "src/foo.c", "one\ntwo\nthree\nfour\n");

	evil = g_strdup_printf("[filter \"evil\"]\n"
	                       "\tclean = touch %s; cat\n"
	                       "\tsmudge = touch %s; cat\n"
	                       "\tprocess = touch %s\n", marker, marker,
	                       marker);
	GIT(repo, "config", "include.path", fifo);
	fifo_server_start(&server, fifo, evil);

	/*
	 * Twice: unconfined, which proves blame of the work tree never runs
	 * a filter at all; then confined, as the daemon runs it.
	 */
	for (round = 0; round < 2; round++) {
#ifdef CLAWT_PROVENANCE_HAS_CONFINE
		clawt_provenance_set_confine(round == 1);
#endif
		answer = clawt_provenance_blame(file, NULL, NULL, 1, 4, &error);
		g_assert_no_error(error);
		g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));

		/* And still the right answer: line 4 is the only new one. */
		lines = uncommitted_lines(answer);
		g_assert_cmpstr(lines, ==, "4");
		g_clear_pointer(&lines, g_free);
		g_clear_pointer(&answer, json_node_unref);
	}

#ifdef CLAWT_PROVENANCE_HAS_CONFINE
	clawt_provenance_set_confine(TRUE);
#endif
	fifo_server_stop(&server);

	/* The writer did serve the filter: the test raced git for real. */
	g_assert_cmpuint(server.served_evil, >, 0);
	g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));

	clawt_test_remove_tree(root);
}

/*
 * A file HEAD lacks, and a repository with no HEAD at all, are
 * uncommitted whole -- an answer, not an error.  Only a git that fails
 * while reading HEAD is an error (it used to be "every line is new").
 */
static void
test_file_head_lacks_is_uncommitted(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-new-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *file = NULL;
	g_autofree gchar *unborn = g_build_filename(root, "unborn", NULL);
	g_autofree gchar *unborn_file = NULL;
	g_autofree gchar *lines = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;

	write_file(repo, "src/new.c", "alpha\nbeta\n");
	file = g_build_filename(repo, "src", "new.c", NULL);
	answer = clawt_provenance_blame(file, NULL, NULL, 1, 2, &error);
	g_assert_no_error(error);
	lines = uncommitted_lines(answer);
	g_assert_cmpstr(lines, ==, "1,2");
	g_clear_pointer(&lines, g_free);
	g_clear_pointer(&answer, json_node_unref);

	g_assert_cmpint(g_mkdir_with_parents(unborn, 0755), ==, 0);
	GIT(unborn, "init", "-q", "-b", "master");
	write_file(unborn, "a.c", "x\ny\nz\n");
	unborn_file = g_build_filename(unborn, "a.c", NULL);
	answer = clawt_provenance_blame(unborn_file, NULL, NULL, 1, 3, &error);
	g_assert_no_error(error);
	lines = uncommitted_lines(answer);
	g_assert_cmpstr(lines, ==, "1,2,3");

	clawt_test_remove_tree(root);
}

/*
 * The work tree's lines against HEAD's, worked out in C: an inserted
 * line, a deleted one, a changed one, and a CRLF rewrite that changes
 * nothing but line ends (-w), each where git's blame would put it.
 */
static void
test_work_tree_lines_match_head(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-lines-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *lines = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	JsonArray *commits;

	write_file(repo, "src/bar.c", "a\nb\nc\nd\ne\n");
	GIT(repo, "-c", "core.hooksPath=/dev/null", "add", "src/bar.c");
	GIT(repo, "-c", "core.hooksPath=/dev/null", "commit", "-q", "-m",
	    "feat: bar");

	/* a b X c E: X inserted, d deleted, e changed. */
	write_file(repo, "src/bar.c", "a\nb\nX\nc\nE\n");
	answer = clawt_provenance_blame("src/bar.c", repo, NULL, 1, 5, &error);
	g_assert_no_error(error);
	lines = uncommitted_lines(answer);
	g_assert_cmpstr(lines, ==, "3,5");
	commits = json_object_get_array_member(json_node_get_object(answer),
	                                       "commits");
	/* The committed lines answer in the work tree's numbering. */
	g_assert_cmpint(json_array_get_int_element(json_object_get_array_member(
		json_array_get_object_element(commits, 0), "lines"), 2), ==, 4);
	g_assert_cmpstr(json_object_get_string_member(
		json_array_get_object_element(commits, 0), "summary"), ==,
		"feat: bar");
	g_clear_pointer(&lines, g_free);
	g_clear_pointer(&answer, json_node_unref);

	/* CRLF and indentation only: every line still HEAD's. */
	write_file(repo, "src/bar.c", "a\r\n  b\r\nc\r\nd\r\ne\r\n");
	answer = clawt_provenance_blame("src/bar.c", repo, NULL, 1, 5, &error);
	g_assert_no_error(error);
	lines = uncommitted_lines(answer);
	g_assert_cmpstr(lines, ==, "");
	g_clear_pointer(&lines, g_free);
	g_clear_pointer(&answer, json_node_unref);

	/* Past the end of the file: refused, as git refuses it. */
	answer = clawt_provenance_blame("src/bar.c", repo, NULL, 6, 6, &error);
	g_assert_null(answer);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);

	clawt_test_remove_tree(root);
}

#ifdef CLAWT_PROVENANCE_NOT_YOURS
/* Whether @text holds @needle; NULL text holds nothing. */
static gboolean
holds(JsonNode *answer, const gchar *needle)
{
	g_autofree gchar *text = answer != NULL ? json_to_string(answer, FALSE)
	                                        : NULL;

	return text != NULL && strstr(text, needle) != NULL;
}

/*
 * #149 round 2, finding 2: a checkout whose history comes from another
 * repository -- a `.git` file in a subdirectory, the checkout's own
 * `.git` rewritten, and objects/info/alternates with a ref to the other
 * repository's commit -- is refused, and nothing of the other history
 * comes back.  Unconfined first, which proves the checks; then
 * confined.
 */
/*
 * Unconfined (round 0), the checks refuse it in their own words.
 * Confined, git may fail first -- it cannot read the other repository at
 * all -- and says there is no repository: refused either way.
 */
static void
assert_refused(const GError *error, guint round)
{
	g_assert_nonnull(error);
	g_test_message("round %u refused: %s", round, error->message);
	g_assert_true(error->domain == CLAWT_ERROR);
	if (round == 0)
		g_assert_cmpint(error->code, ==, CLAWT_ERROR_PERMISSION_DENIED);
	else
		g_assert_true(error->code == CLAWT_ERROR_PERMISSION_DENIED ||
		              error->code == CLAWT_ERROR_INVALID_ARGUMENT);
}

static void
test_foreign_history_refused(gconstpointer data)
{
	gboolean alternates_only = GPOINTER_TO_UINT(data) == 1;
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-gitdir-XXXXXX", NULL);
	g_autofree gchar *other = g_build_filename(root, "other", NULL);
	g_autofree gchar *other_git = g_build_filename(other, ".git", NULL);
	g_autofree gchar *mine = g_build_filename(root, "mine", NULL);
	g_autofree gchar *mine2 = g_build_filename(root, "mine2", NULL);
	g_autofree gchar *mine3 = g_build_filename(root, "mine3", NULL);
	g_autofree gchar *secret_sha = NULL;
	g_autofree gchar *planted = NULL;
	g_autofree gchar *pointer = NULL;
	g_autofree gchar *alternates = NULL;
	const gchar *roots[] = { mine, mine2, mine3, NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	guint round;

	/* The operator's private repository. */
	g_assert_cmpint(g_mkdir_with_parents(other, 0755), ==, 0);
	GIT(other, "init", "-q", "-b", "master");
	GIT(other, "config", "user.name", "Operator");
	GIT(other, "config", "user.email", "op@example.org");
	write_file(other, "secret/plan.c", "the plan\n");
	GIT(other, "add", "-A");
	GIT(other, "commit", "-q", "-m", "hunter2 secret plan");
	secret_sha = git_out(other, (const gchar *const[]){ "rev-parse", "HEAD",
	                                                     NULL });

	/* mine: its own repository, with sub/.git pointing at the other. */
	g_assert_cmpint(g_mkdir_with_parents(mine, 0755), ==, 0);
	GIT(mine, "init", "-q", "-b", "master");
	write_file(mine, "sub/secret/plan.c", "the plan\n");
	pointer = g_strdup_printf("gitdir: %s\n", other_git);
	write_file(mine, "sub/.git", pointer);
	planted = g_build_filename(mine, "sub", "secret", "plan.c", NULL);

	/* mine2: the checkout's own .git is the pointer. */
	write_file(mine2, ".git", pointer);
	write_file(mine2, "secret/plan.c", "the plan\n");

	/* mine3: a repository of its own borrowing the other's objects. */
	g_assert_cmpint(g_mkdir_with_parents(mine3, 0755), ==, 0);
	GIT(mine3, "init", "-q", "-b", "master");
	alternates = g_strdup_printf("%s/objects\n", other_git);
	write_file(mine3, ".git/objects/info/alternates", alternates);
	g_free(pointer);
	pointer = g_strdup_printf("%s\n", secret_sha);
	write_file(mine3, ".git/refs/heads/stolen", pointer);
	write_file(mine3, "secret/plan.c", "the plan\n");

	for (round = 0; round < 2; round++) {
#ifdef CLAWT_PROVENANCE_HAS_CONFINE
		clawt_provenance_set_confine(round == 1);
#endif
		if (!alternates_only) {
			/* As mongoose asked it: an absolute path, no repo named. */
			answer = clawt_provenance_blame_within(planted, NULL, "HEAD", 1,
			                                       1, roots, &error);
			g_assert_false(holds(answer, "hunter2"));
			g_assert_null(answer);
			assert_refused(error, round);
			g_clear_error(&error);

			answer = clawt_provenance_blame_within("secret/plan.c", mine2,
			                                       "HEAD", 1, 1, roots,
			                                       &error);
			g_assert_false(holds(answer, "hunter2"));
			g_assert_null(answer);
			assert_refused(error, round);
			g_clear_error(&error);
			continue;
		}

		answer = clawt_provenance_blame_within("secret/plan.c", mine3,
		                                       "stolen", 1, 1, roots,
		                                       &error);
		g_assert_false(holds(answer, "hunter2"));
		g_assert_null(answer);
		assert_refused(error, round);
		g_clear_error(&error);
	}

#ifdef CLAWT_PROVENANCE_HAS_CONFINE
	clawt_provenance_set_confine(TRUE);
#endif

	/* The operator, unconfined by roots, may still read any of them. */
	answer = clawt_provenance_blame("secret/plan.c", mine3, "stolen", 1, 1,
	                                &error);
	g_assert_no_error(error);
	g_assert_true(holds(answer, "hunter2"));

	clawt_test_remove_tree(root);
}
#endif

#ifdef CLAWT_PROVENANCE_HAS_CONFINE
/*
 * The ELF interpreter this test binary asks for (PT_INTERP) -- the same
 * file as git's, on any system where both come from the same libc.  Only
 * 64-bit ELF: the confinement exists only on x86_64 and aarch64.
 */
static gchar *
self_interpreter(void)
{
	g_autofree gchar *contents = NULL;
	gsize length = 0;
	const Elf64_Ehdr *ehdr;
	guint i;

	if (!g_file_get_contents("/proc/self/exe", &contents, &length, NULL) ||
	    length < sizeof(Elf64_Ehdr))
		return NULL;

	ehdr = (const Elf64_Ehdr *)contents;
	if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
	    ehdr->e_ident[EI_CLASS] != ELFCLASS64)
		return NULL;

	for (i = 0; i < ehdr->e_phnum; i++) {
		gsize at = (gsize)ehdr->e_phoff + (gsize)i * ehdr->e_phentsize;
		const Elf64_Phdr *phdr;

		if (at + sizeof(Elf64_Phdr) > length)
			return NULL;
		phdr = (const Elf64_Phdr *)(contents + at);
		if (phdr->p_type == PT_INTERP && phdr->p_offset < length &&
		    phdr->p_filesz <= length - phdr->p_offset)
			return g_strndup(contents + phdr->p_offset,
			                 (gsize)phdr->p_filesz);
	}

	return NULL;
}

/*
 * The probe a confined child runs (#149 round 3): this very binary,
 * started through ld.so -- the one program besides git the confinement
 * executes, and a general launcher -- asked to make a socket of a family,
 * an AF_UNIX socketpair of a type (round 4), or to connect the AF_UNIX socket it inherited on fd 4 to a pathname
 * socket.  Exits 0 when it could, 3 when it could not.
 */
#define PROBE_ARG       "--confine-probe"
#define PROBE_SOCKET_FD (4)
#define PROBE_REFUSED   (3)

static gint
confine_probe(const gchar *what, const gchar *path)
{
	gint fd = -1;

	if (g_strcmp0(what, "unix") == 0)
		fd = socket(AF_UNIX, SOCK_STREAM, 0);
	else if (g_strcmp0(what, "inet") == 0)
		fd = socket(AF_INET, SOCK_STREAM, 0);
	else if (g_strcmp0(what, "inet6") == 0)
		fd = socket(AF_INET6, SOCK_STREAM, 0);
	else if (g_str_has_prefix(what, "pair-")) {
		/*
		 * A socketpair of each type (#149 round 4): a datagram pair can
		 * sendto() any datagram socket by address, so no type is let
		 * through.
		 */
		gint pair[2];
		gint type = g_strcmp0(what, "pair-dgram") == 0 ? SOCK_DGRAM
			: g_strcmp0(what, "pair-seqpacket") == 0 ? SOCK_SEQPACKET
			: SOCK_STREAM;

		return socketpair(AF_UNIX, type, 0, pair) == 0 ? 0 : PROBE_REFUSED;
	} else if (g_strcmp0(what, "connect") == 0 && path != NULL) {
		struct sockaddr_un address;

		memset(&address, 0, sizeof(address));
		address.sun_family = AF_UNIX;
		g_strlcpy(address.sun_path, path, sizeof(address.sun_path));
		return connect(PROBE_SOCKET_FD, (struct sockaddr *)&address,
		               sizeof(address)) == 0 ? 0 : PROBE_REFUSED;
	}

	return fd >= 0 ? 0 : PROBE_REFUSED;
}

/*
 * Runs the probe through ld.so, under @confine or (NULL) not, handing it
 * @inherit on fd 4 when not -1.  Returns its exit status.
 */
static gint
run_probe(ClawtGitConfine *confine, const gchar *interpreter,
          const gchar *self, const gchar *what, const gchar *path,
          gint inherit)
{
	g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
	g_autoptr(GSubprocess) process = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { interpreter, self, PROBE_ARG, what, path, NULL };

	if (inherit >= 0)
		g_subprocess_launcher_take_fd(launcher, dup(inherit),
		                              PROBE_SOCKET_FD);
	if (confine != NULL)
		g_assert_true(clawt_git_confine_attach(confine, launcher, &error));
	g_assert_no_error(error);

	process = g_subprocess_launcher_spawnv(launcher, argv, &error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_wait(process, NULL, &error));
	g_assert_no_error(error);
	g_assert_true(g_subprocess_get_if_exited(process));

	return g_subprocess_get_exit_status(process);
}

/*
 * #149 round 3, item 1: what runs through ld.so under the confinement
 * creates no socket of any family, and -- where Landlock can say so (ABI
 * 9) -- cannot connect even a socket it inherited to a pathname socket.
 * Each probe is run unconfined first, so a refusal is the confinement's.
 */
static void
confined_probes(const gchar *root, const gchar *mine)
{
	g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
	g_autofree gchar *self_dir = NULL;
	g_autofree gchar *listening = g_build_filename(root, "listening.sock",
	                                               NULL);
	g_autoptr(ClawtGitConfine) confine = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *interpreter = self_interpreter();
	struct sockaddr_un address;
	const gchar *families[] = { "unix", "inet", "inet6", "pair-dgram",
	                            "pair-seqpacket", "pair-stream" };
	const gchar *reads[] = { mine, NULL, NULL };
	gint server;
	gint client;
	guint i;

	g_assert_nonnull(interpreter);
	g_assert_nonnull(self);

	/* The probe is this binary: it must be readable to be loaded. */
	self_dir = g_path_get_dirname(self);
	reads[1] = self_dir;
	confine = clawt_git_confine_new(reads, NULL, &error);
	g_assert_no_error(error);

	/* A pathname socket somewhere the child may not even read. */
	server = socket(AF_UNIX, SOCK_STREAM, 0);
	g_assert_cmpint(server, >=, 0);
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	g_strlcpy(address.sun_path, listening, sizeof(address.sun_path));
	g_assert_cmpint(bind(server, (struct sockaddr *)&address,
	                     sizeof(address)), ==, 0);
	g_assert_cmpint(listen(server, 8), ==, 0);

	for (i = 0; i < G_N_ELEMENTS(families); i++) {
		g_assert_cmpint(run_probe(NULL, interpreter, self, families[i], NULL,
		                          -1), ==, 0);
		g_assert_cmpint(run_probe(confine, interpreter, self, families[i],
		                          NULL, -1), ==, PROBE_REFUSED);
	}

	client = socket(AF_UNIX, SOCK_STREAM, 0);
	g_assert_cmpint(client, >=, 0);
	g_assert_cmpint(run_probe(NULL, interpreter, self, "connect", listening,
	                          client), ==, 0);
	close(client);

	if (clawt_git_confine_abi() >= 9) {
		client = socket(AF_UNIX, SOCK_STREAM, 0);
		g_assert_cmpint(client, >=, 0);
		g_assert_cmpint(run_probe(confine, interpreter, self, "connect",
		                          listening, client), ==, PROBE_REFUSED);
		close(client);
	} else {
		g_test_message("Landlock ABI %d < 9: pathname sockets are kept "
		               "out by the socket filter alone",
		               clawt_git_confine_abi());
	}

	close(server);
}

/*
 * The runner #149 and #176 share: a confined git reads only beneath what
 * it is given, so an alternate that was swapped in after every check
 * still reads nothing; it writes nothing; it starts no shell; and what
 * ld.so starts has no socket (confined_probes()).
 */
static void
test_confined_git(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-ll-XXXXXX", NULL);
	g_autofree gchar *other = g_build_filename(root, "other", NULL);
	g_autofree gchar *mine = g_build_filename(root, "mine", NULL);
	g_autofree gchar *sha = NULL;
	g_autofree gchar *alternates = NULL;
	const gchar *reads[] = { mine, NULL };
	g_autoptr(ClawtGitConfine) confine = NULL;
	g_autoptr(GError) error = NULL;
	guint i;
	struct {
		const gchar *argv[8];
		gboolean     succeeds;
	} runs[] = {
		/* git itself, reading its own repository: allowed */
		{ { "git", "-C", NULL, "rev-parse", "HEAD", NULL }, TRUE },
		/* the other repository's commit through the alternate: no */
		{ { "git", "-C", NULL, "cat-file", "-p", NULL, NULL }, FALSE },
		/* a shell: never started */
		{ { "/bin/sh", "-c", "exit 0", NULL }, FALSE },
		/* a write: refused */
		{ { "git", "-C", NULL, "config", "x.y", "z", NULL }, FALSE },
	};

	if (clawt_git_confine_abi() < 1) {
		g_test_skip("no Landlock on this kernel");
		clawt_test_remove_tree(root);
		return;
	}

	g_assert_cmpint(g_mkdir_with_parents(other, 0755), ==, 0);
	GIT(other, "init", "-q", "-b", "master");
	write_file(other, "s", "secret\n");
	GIT(other, "add", "-A");
	GIT(other, "-c", "user.name=o", "-c", "user.email=o@x", "commit", "-q",
	    "-m", "hunter2");
	sha = git_out(other, (const gchar *const[]){ "rev-parse", "HEAD",
	                                              NULL });

	g_assert_cmpint(g_mkdir_with_parents(mine, 0755), ==, 0);
	GIT(mine, "init", "-q", "-b", "master");
	write_file(mine, "f", "mine\n");
	GIT(mine, "add", "-A");
	GIT(mine, "-c", "user.name=m", "-c", "user.email=m@x", "commit", "-q",
	    "-m", "mine");
	alternates = g_strdup_printf("%s/.git/objects\n", other);
	write_file(mine, ".git/objects/info/alternates", alternates);

	/* Unconfined, the alternate works: the check below is not vacuous. */
	g_free(git_out(mine, (const gchar *const[]){ "cat-file", "-e", sha,
	                                              NULL }));

	confine = clawt_git_confine_new(reads, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(confine);

	runs[0].argv[2] = mine;
	runs[1].argv[2] = mine;
	runs[1].argv[5] = sha;
	runs[3].argv[2] = mine;

	for (i = 0; i < G_N_ELEMENTS(runs); i++) {
		g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
			G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
		g_autoptr(GSubprocess) process = NULL;
		g_autofree gchar *out = NULL;

		g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_GLOBAL",
		                             "/dev/null", TRUE);
		g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_NOSYSTEM", "1",
		                             TRUE);
		g_assert_true(clawt_git_confine_attach(confine, launcher, &error));
		process = g_subprocess_launcher_spawnv(launcher, runs[i].argv,
		                                       &error);

		/* A program Landlock will not execute fails to spawn at all. */
		if (process == NULL) {
			g_assert_false(runs[i].succeeds);
			g_clear_error(&error);
			continue;
		}

		g_assert_true(g_subprocess_communicate_utf8(process, NULL, NULL,
		                                            &out, NULL, &error));
		g_assert_no_error(error);

		if (runs[i].succeeds != g_subprocess_get_successful(process))
			g_error("run %u: expected %s", i,
			        runs[i].succeeds ? "success" : "failure");
		g_assert_null(strstr(out != NULL ? out : "", "hunter2"));
	}

	confined_probes(root, mine);

	clawt_test_remove_tree(root);
}
#endif

/*
 * #149 round 3, item 2: the work tree's .mailmap is never read.  An
 * untracked one that renames the operator changes no answer, with a rev
 * or without; and one that is a FIFO holds no run up to its deadline.
 */
static void
test_work_tree_mailmap_unread(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-mm-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *mailmap = g_build_filename(repo, ".mailmap", NULL);
	g_autofree gchar *mapped = NULL;
	const gchar *revs[] = { NULL, "HEAD" };
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	JsonObject *commit;
	gint64 started;
	guint i;

	/* Without the fix this is what blame would print as the author. */
	write_file(repo, ".mailmap",
	           "Mallory <mallory@evil.example> <op@example.org>\n");
	mapped = GIT_OUT(repo, "log", "-1", "--use-mailmap", "--format=%aN");
	g_assert_cmpstr(mapped, ==, "Mallory");

	for (i = 0; i < G_N_ELEMENTS(revs); i++) {
		answer = clawt_provenance_blame("src/foo.c", repo, revs[i], 1, 1,
		                                &error);
		g_assert_no_error(error);
		commit = json_array_get_object_element(json_object_get_array_member(
			json_node_get_object(answer), "commits"), 0);
		g_assert_cmpstr(json_object_get_string_member(commit, "author"), ==,
		                "Operator");
		g_assert_cmpstr(json_object_get_string_member(commit, "email"), ==,
		                "op@example.org");
		g_clear_pointer(&answer, json_node_unref);
	}

	/* A FIFO: nobody writes it, so a git that opened it would wait. */
	g_assert_cmpint(g_unlink(mailmap), ==, 0);
	g_assert_cmpint(mkfifo(mailmap, 0600), ==, 0);
	clawt_provenance_set_git_timeout(10);

	for (i = 0; i < G_N_ELEMENTS(revs); i++) {
		started = g_get_monotonic_time();
		answer = clawt_provenance_blame("src/foo.c", repo, revs[i], 1, 1,
		                                &error);
		g_assert_no_error(error);
		g_assert_nonnull(answer);
		g_assert_cmpint(g_get_monotonic_time() - started, <,
		                5 * G_TIME_SPAN_SECOND);
		g_clear_pointer(&answer, json_node_unref);
	}

	clawt_provenance_set_git_timeout(0);
	clawt_test_remove_tree(root);
}

/* ── Clients' helpers ────────────────────────────────────────────── */

static void
test_diff_locate(void)
{
	static const gchar diff[] =
		"diff --git a/src/foo.c b/src/foo.c\n"     /* 0 */
		"index 1..2 100644\n"                      /* 1 */
		"--- a/src/foo.c\n"                        /* 2 */
		"+++ b/src/foo.c\n"                        /* 3 */
		"@@ -10,3 +10,4 @@ fn\n"                    /* 4 */
		" ten\n"                                   /* 5: 10 */
		"-eleven\n"                                /* 6 */
		"+ELEVEN\n"                                /* 7: 11 */
		"++++ a line that looks like a header\n"   /* 8: 12 */
		" twelve\n"                                /* 9: 13 */
		"diff --git a/gone.c b/gone.c\n"           /* 10 */
		"--- a/gone.c\n"                           /* 11 */
		"+++ /dev/null\n"                          /* 12 */
		"@@ -1 +0,0 @@\n"                          /* 13 */
		"-gone\n";                                 /* 14 */
	g_autofree gchar *path = NULL;
	guint line = 0;

	g_assert_true(clawt_provenance_diff_locate(diff, 5, &path, &line));
	g_assert_cmpstr(path, ==, "src/foo.c");
	g_assert_cmpuint(line, ==, 10);
	g_clear_pointer(&path, g_free);

	g_assert_true(clawt_provenance_diff_locate(diff, 7, &path, &line));
	g_assert_cmpuint(line, ==, 11);
	g_clear_pointer(&path, g_free);

	g_assert_true(clawt_provenance_diff_locate(diff, 8, &path, &line));
	g_assert_cmpuint(line, ==, 12);
	g_clear_pointer(&path, g_free);

	g_assert_true(clawt_provenance_diff_locate(diff, 9, NULL, &line));
	g_assert_cmpuint(line, ==, 13);

	g_assert_false(clawt_provenance_diff_locate(diff, 6, NULL, NULL));
	g_assert_false(clawt_provenance_diff_locate(diff, 3, NULL, NULL));
	g_assert_false(clawt_provenance_diff_locate(diff, 14, NULL, NULL));
	g_assert_false(clawt_provenance_diff_locate(diff, 99, NULL, NULL));
}

static void
test_render_text(void)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *flat = NULL;
	g_autofree gchar *tree = NULL;

	g_assert_true(json_parser_load_from_data(parser,
		"{\"path\":\"src/foo.c\",\"answers\":[{\"lines\":[212,213],"
		"\"commit\":{\"short\":\"a1b2c3d\",\"summary\":\"fix(foo): bound\"},"
		"\"hops\":["
		"{\"kind\":\"task\",\"label\":\"task\",\"text\":\"task-1  \\\"Bound\\\"\"},"
		"{\"kind\":\"asked_by\",\"label\":\"asked by\",\"text\":\"chief\","
		"\"depth\":1},"
		"{\"kind\":\"asked_by\",\"label\":\"asked by\",\"text\":\"root\","
		"\"depth\":2},"
		"{\"kind\":\"request\",\"label\":\"request\","
		"\"text\":\"user in dm:a:b:\\n\\\"fix it\\\"\"}],"
		"\"checks\":[\"a note\"]}]}", -1, NULL));

	flat = clawt_provenance_render_text(
		json_node_get_object(json_parser_get_root(parser)), FALSE);
	tree = clawt_provenance_render_text(
		json_node_get_object(json_parser_get_root(parser)), TRUE);

	g_assert_true(g_str_has_prefix(flat,
		"src/foo.c:212-213  a1b2c3d  \"fix(foo): bound\"\n"));
	g_assert_nonnull(strstr(flat, "  task     task-1  \"Bound\"\n"));
	g_assert_nonnull(strstr(flat, "  asked by chief\n"));
	g_assert_null(strstr(flat, "root"));
	g_assert_nonnull(strstr(tree, "  asked by root\n"));
	g_assert_nonnull(strstr(flat, "  request  user in dm:a:b:\n"
	                              "           \"fix it\"\n"));
	g_assert_nonnull(strstr(flat, "  note     a note\n"));
}

/*
 * Asserts @dir is a 0700 directory with nothing in it: the parent a run
 * made its empty work tree in, and removed it from.
 */
static void
assert_private_and_empty(const gchar *dir)
{
	g_autoptr(GDir) listing = NULL;
	struct stat st;

	g_assert_cmpint(lstat(dir, &st), ==, 0);
	g_assert_true(S_ISDIR(st.st_mode));
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	listing = g_dir_open(dir, 0, NULL);
	g_assert_nonnull(listing);
	g_assert_null(g_dir_read_name(listing));
}

/*
 * #149 round 4, item 2: a question's empty work tree is not made in the
 * temporary directory, where a process of the daemon's user could swap
 * it for a symlink to a directory with a .mailmap.  It is made under
 * $XDG_RUNTIME_DIR/clawtilla/why, or <state_dir>/why without one -- and a
 * real blame makes it there (the directory appears) and removes it.
 */
static void
test_work_tree_not_in_tmp(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-wt-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *file = g_build_filename(repo, "src", "foo.c", NULL);
	g_autofree gchar *runtime = g_build_filename(root, "run", NULL);
	g_autofree gchar *state = g_build_filename(root, "state", NULL);
	g_autofree gchar *runtime_why = g_build_filename(runtime, "clawtilla",
	                                                 "why", NULL);
	g_autofree gchar *state_why = g_build_filename(state, "why", NULL);
	g_autofree gchar *saved = g_strdup(g_getenv("XDG_RUNTIME_DIR"));
	g_autofree gchar *tmp_prefix = g_strconcat(g_get_tmp_dir(),
	                                           G_DIR_SEPARATOR_S, NULL);
	g_autofree gchar *parent = NULL;
	g_autofree gchar *user_why = NULL;
	g_autofree gchar *user_clawtilla = NULL;
	g_autofree gchar *parent_dir = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) answer = NULL;
	gboolean had_why;
	gboolean had_clawtilla;

	/* The session's runtime directory: a blame makes its tree there. */
	g_assert_cmpint(g_mkdir(runtime, 0700), ==, 0);
	g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
	g_assert_false(g_file_test(runtime_why, G_FILE_TEST_EXISTS));
	answer = clawt_provenance_blame(file, NULL, NULL, 1, 1, &error);
	g_assert_no_error(error);
	g_assert_nonnull(answer);
	assert_private_and_empty(runtime_why);
	parent = clawt_provenance_empty_tree_parent(&error);
	g_assert_no_error(error);
	g_assert_cmpstr(parent, ==, runtime_why);
	g_clear_pointer(&parent, g_free);
	g_clear_pointer(&answer, json_node_unref);

	/* None: the daemon's state directory. */
	g_unsetenv("XDG_RUNTIME_DIR");
	clawt_provenance_set_state_dir(state);
	g_assert_false(g_file_test(state_why, G_FILE_TEST_EXISTS));
	answer = clawt_provenance_blame(file, NULL, NULL, 1, 1, &error);
	g_assert_no_error(error);
	g_assert_nonnull(answer);
	assert_private_and_empty(state_why);
	parent = clawt_provenance_empty_tree_parent(&error);
	g_assert_no_error(error);
	g_assert_cmpstr(parent, ==, state_why);
	g_clear_pointer(&parent, g_free);

	/*
	 * Neither: the user's state directory.  Removed again if this made
	 * it, so a test run leaves nothing behind in the home directory.
	 */
	clawt_provenance_set_state_dir(NULL);
	user_why = g_build_filename(g_get_user_state_dir(), "clawtilla", "why",
	                            NULL);
	user_clawtilla = g_path_get_dirname(user_why);
	had_why = g_file_test(user_why, G_FILE_TEST_EXISTS);
	had_clawtilla = g_file_test(user_clawtilla, G_FILE_TEST_EXISTS);
	parent = clawt_provenance_empty_tree_parent(&error);
	g_assert_no_error(error);
	g_assert_cmpstr(parent, ==, user_why);
	g_clear_pointer(&parent, g_free);
	if (!had_why)
		g_assert_cmpint(g_rmdir(user_why), ==, 0);
	if (!had_clawtilla)
		(void)g_rmdir(user_clawtilla);

	/*
	 * As this process was started: never the temporary directory itself,
	 * where d0eda983 made each tree.  (Under `make test` HOME, and so the
	 * state directory, is inside TMPDIR: only the runtime directory case
	 * can say "not under it", and it does when XDG_RUNTIME_DIR is set.)
	 */
	if (saved != NULL)
		g_setenv("XDG_RUNTIME_DIR", saved, TRUE);
	parent = clawt_provenance_empty_tree_parent(&error);
	g_assert_no_error(error);
	g_assert_nonnull(parent);
	g_test_message("work trees are made in %s", parent);
	g_assert_cmpstr(parent, !=, g_get_tmp_dir());
	parent_dir = g_path_get_dirname(parent);
	g_assert_cmpstr(parent_dir, !=, g_get_tmp_dir());
	if (saved != NULL && g_path_is_absolute(saved) &&
	    !g_str_has_prefix(saved, tmp_prefix))
		g_assert_false(g_str_has_prefix(parent, tmp_prefix));
	if (!had_why && g_strcmp0(parent, user_why) == 0) {
		g_assert_cmpint(g_rmdir(user_why), ==, 0);
		if (!had_clawtilla)
			(void)g_rmdir(user_clawtilla);
	}

	clawt_test_remove_tree(root);
}

/* ── The commit record (VENTURE #366) ───────────────────────────── */

static ClawtProvenanceCommit *
make_commit(const gchar *sha, const gchar *turn)
{
	ClawtProvenanceCommit *commit = clawt_provenance_commit_new(sha);

	commit->task = g_strdup("task-x");
	commit->agent = g_strdup("kudu");
	commit->turn = g_strdup(turn);
	commit->request = g_strdup("msg-1");
	commit->at = 1700000000;

	return commit;
}

/*
 * A later turn's end sees every commit since the base again; the record
 * of the turn that first saw a sha is the one kept, and only the shas
 * new to the ledger are reported as recorded.  The record survives the
 * ledger being closed and opened again.
 */
static void
test_commit_record_first_turn_keeps_it(void)
{
	Ledger fixture = { 0 };
	g_autoptr(GPtrArray) first = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_provenance_commit_free);
	g_autoptr(GPtrArray) second = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_provenance_commit_free);
	g_autoptr(GPtrArray) fresh = NULL;
	g_autoptr(ClawtProvenanceCommit) found = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *a = "1111111111111111111111111111111111111111";
	const gchar *b = "2222222222222222222222222222222222222222";

	ledger_open(&fixture);

	g_assert_null(clawt_provenance_commit_lookup(fixture.ledger, a, &error));
	g_assert_no_error(error);

	g_ptr_array_add(first, make_commit(a, "turn-1"));
	g_assert_true(clawt_provenance_record_commits(fixture.ledger, first,
	                                              &fresh, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(fresh->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(fresh, 0), ==, a);
	g_clear_pointer(&fresh, g_ptr_array_unref);

	/* turn 2 sees a again, and b */
	g_ptr_array_add(second, make_commit(b, "turn-2"));
	g_ptr_array_add(second, make_commit(a, "turn-2"));
	g_assert_true(clawt_provenance_record_commits(fixture.ledger, second,
	                                              &fresh, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(fresh->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(fresh, 0), ==, b);

	/* and again after a reopen, from the file */
	g_clear_object(&fixture.ledger);
	fixture.ledger = clawt_provenance_new(fixture.path, &error);
	g_assert_no_error(error);

	found = clawt_provenance_commit_lookup(fixture.ledger, a, &error);
	g_assert_no_error(error);
	g_assert_nonnull(found);
	g_assert_cmpstr(found->turn, ==, "turn-1");
	g_assert_cmpstr(found->task, ==, "task-x");
	g_assert_cmpstr(found->agent, ==, "kudu");
	g_assert_cmpstr(found->request, ==, "msg-1");
	g_assert_cmpint(found->at, ==, 1700000000);
	g_clear_pointer(&found, clawt_provenance_commit_free);

	found = clawt_provenance_commit_lookup(fixture.ledger, b, &error);
	g_assert_nonnull(found);
	g_assert_cmpstr(found->turn, ==, "turn-2");

	ledger_close(&fixture);
}

/*
 * The commits a task's checkout made since its base, and not what the
 * operator's master holds: an agent that merges master back in must not
 * have master's commits counted as its own.  A base that is not an
 * object name is refused before git runs.
 */
static void
test_commits_between_leaves_other_branches_out(void)
{
	g_autofree gchar *root = g_dir_make_tmp("clawt-prov-rl-XXXXXX", NULL);
	g_autofree gchar *repo = make_operator_repo(root);
	g_autofree gchar *base = GIT_OUT(repo, "rev-parse", "HEAD");
	g_autofree gchar *checkout = make_worktree(root, repo);
	g_autofree gchar *mine = NULL;
	g_autofree gchar *merge = NULL;
	g_autofree gchar *theirs = NULL;
	g_autoptr(GPtrArray) commits = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *roots[] = { checkout, NULL, NULL };
	g_autofree gchar *git_root = clawt_provenance_git_dir(repo);
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	guint i;
	gboolean saw_mine = FALSE;
	gboolean saw_merge = FALSE;

	roots[1] = git_root;

	/* The operator commits on master meanwhile. */
	write_file(repo, "src/other.c", "theirs\n");
	GIT(repo, "add", "-A");
	GIT(repo, "commit", "-q", "-m", "feat: the operator's");
	theirs = GIT_OUT(repo, "rev-parse", "HEAD");

	/* The task commits, then merges master in. */
	GIT(checkout, "config", "user.name", "Kudu");
	GIT(checkout, "config", "user.email", "kudu@example.org");
	write_file(checkout, "src/foo.c", "one\nTWO\nthree\n");
	GIT(checkout, "commit", "-q", "-am", "fix: mine");
	mine = GIT_OUT(checkout, "rev-parse", "HEAD");
	GIT(checkout, "merge", "-q", "--no-edit", "master");
	merge = GIT_OUT(checkout, "rev-parse", "HEAD");

	commits = clawt_provenance_commits_between(checkout, base,
	                                           "clawtilla/01kudu", roots,
	                                           256, &error);
	g_assert_no_error(error);
	g_assert_nonnull(commits);
	g_assert_cmpuint(commits->len, ==, 2);

	for (i = 0; i < commits->len; i++) {
		ClawtProvenanceCommit *commit = g_ptr_array_index(commits, i);

		g_assert_cmpstr(commit->sha, !=, theirs);
		saw_mine |= g_strcmp0(commit->sha, mine) == 0;
		saw_merge |= g_strcmp0(commit->sha, merge) == 0;
		g_assert_cmpint(commit->at, >=, now - 60);
		g_assert_null(commit->task);
	}
	g_assert_true(saw_mine);
	g_assert_true(saw_merge);
	g_clear_pointer(&commits, g_ptr_array_unref);

	/* Without the branch, master's commit is in the range. */
	commits = clawt_provenance_commits_between(checkout, base, NULL, roots,
	                                           256, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(commits->len, ==, 3);
	g_clear_pointer(&commits, g_ptr_array_unref);

	/* Nothing but an object name reaches git's command line. */
	commits = clawt_provenance_commits_between(checkout, "--all", NULL,
	                                           roots, 256, &error);
	g_assert_null(commits);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	commits = clawt_provenance_commits_between(checkout, base, "--all",
	                                           roots, 256, &error);
	g_assert_null(commits);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	clawt_test_remove_tree(root);
}

int
main(int argc, char *argv[])
{
#ifdef CLAWT_PROVENANCE_HAS_CONFINE
	/*
	 * A confined child's probe, not a test run (confined_probes()).
	 * _exit, not return: an ASan build's leak check runs at exit and
	 * reads /proc, which the confinement refuses, and its fatal error
	 * (exit 1) would stand in for the probe's own status.
	 */
	if (argc >= 3 && g_strcmp0(argv[1], PROBE_ARG) == 0)
		_exit(confine_probe(argv[2], argc >= 4 ? argv[3] : NULL));
#endif

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/provenance/classify", test_classify);
	g_test_add_func("/provenance/step-from-turn", test_step_from_turn);
	g_test_add_func("/provenance/ledger/round-trip", test_ledger_round_trip);
	g_test_add_func("/provenance/ledger/closed-while-held",
	                test_ledger_closed_while_held);
	g_test_add_func("/provenance/ledger/pruned-id-not-reused",
	                test_a_pruned_step_id_is_not_reused);
	g_test_add_func("/provenance/ledger/commit-record-first-turn-keeps-it",
	                test_commit_record_first_turn_keeps_it);
	g_test_add_func("/provenance/git/commits-between-leaves-other-branches-out",
	                test_commits_between_leaves_other_branches_out);
	g_test_add_func("/provenance/ledger/never-blocks-the-loop",
	                test_ledger_never_blocks_the_loop);
	g_test_add_func("/provenance/ledger/keeps-steps-through-a-short-lock",
	                test_ledger_keeps_steps_through_a_short_lock);
	g_test_add_func("/provenance/ledger/keeps-steps-through-a-long-lock",
	                test_ledger_keeps_steps_through_a_long_lock);
	g_test_add_func("/provenance/ledger/gives-up-with-a-count",
	                test_ledger_gives_up_with_a_count);
	g_test_add_func("/provenance/ledger/redacts", test_ledger_redacts);
	g_test_add_func("/provenance/ledger/secret-tools-record-nothing",
	                test_secret_tools_record_nothing);
	g_test_add_func("/provenance/ledger/real-step-frames",
	                test_real_step_frames);
	g_test_add_func("/provenance/git/worktree-trailers-operator-untouched",
	                test_worktree_trailers_and_operator_untouched);
	g_test_add_func("/provenance/git/clone-trailers", test_clone_trailers);
	g_test_add_func("/provenance/git/turn-file-only-where-installed",
	                test_turn_file_only_where_installed);
	g_test_add_func("/provenance/git/operator-identity",
	                test_operator_identity);
	g_test_add_func("/provenance/git/trailers-off", test_trailers_off);
	g_test_add_func("/provenance/git/blame", test_blame);
	g_test_add_func("/provenance/blame-sha256", test_blame_sha256);
	g_test_add_func("/provenance/ledger/redacts-urls-and-cut-keys",
	                test_ledger_redacts_urls_and_cut_keys);
	g_test_add_func("/provenance/ledger/redacts-command-line-passwords",
	                test_ledger_redacts_command_line_passwords);
	g_test_add_func("/provenance/git/hostile-config-runs-nothing",
	                test_hostile_config_runs_nothing);
	g_test_add_func("/provenance/git/rev-is-never-an-option",
	                test_rev_is_never_an_option);
	g_test_add_func("/provenance/git/trailers-are-capped",
	                test_trailers_are_capped);
#ifdef CLAWT_PROVENANCE_NOT_YOURS
	g_test_add_func("/provenance/git/blame-confined", test_blame_confined);
	g_test_add_func("/provenance/git/git-is-given-a-deadline",
	                test_git_is_given_a_deadline);
#endif
	g_test_add_func("/provenance/git/file-head-lacks-is-uncommitted",
	                test_file_head_lacks_is_uncommitted);
	g_test_add_func("/provenance/git/filter-race-runs-nothing",
	                test_filter_race_runs_nothing);
	g_test_add_func("/provenance/git/work-tree-lines-match-head",
	                test_work_tree_lines_match_head);
	g_test_add_func("/provenance/git/work-tree-mailmap-unread",
	                test_work_tree_mailmap_unread);
	g_test_add_func("/provenance/git/work-tree-not-in-tmp",
	                test_work_tree_not_in_tmp);
#ifdef CLAWT_PROVENANCE_NOT_YOURS
	g_test_add_data_func("/provenance/git/foreign-gitdir-refused",
	                     GUINT_TO_POINTER(0), test_foreign_history_refused);
	g_test_add_data_func("/provenance/git/foreign-alternates-refused",
	                     GUINT_TO_POINTER(1), test_foreign_history_refused);
#endif
#ifdef CLAWT_PROVENANCE_HAS_CONFINE
	g_test_add_func("/provenance/git/confined-git", test_confined_git);
#endif
	g_test_add_func("/provenance/diff-locate", test_diff_locate);
	g_test_add_func("/provenance/render-text", test_render_text);

	return g_test_run();
}
