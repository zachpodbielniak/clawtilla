/*
 * test-store-busy.c - A lock another connection holds is waited for
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #829, item 3.  The handoff, decision and memory stores set no
 * busy timeout, so a write that met a lock another connection held -- a
 * backup, a checkpoint, somebody running sqlite3 on the file -- failed
 * at once with SQLITE_BUSY.  And the handoff store reported every failed
 * update as "there is no handoff", sending the reader after a row that
 * was there.  Each case holds the file's write lock from a connection
 * of its own on a thread, for a little while or for longer than any
 * store waits.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

#include "clawt-test-util.h"

typedef struct {
	gchar   *path;
	guint    hold_ms;
	GMutex   lock;
	GCond    cond;
	gboolean held;
} Locker;

/* Takes the write lock, says so, holds it @hold_ms, lets it go. */
static gpointer
locker_run(
	gpointer data
){
	Locker *locker = data;
	sqlite3 *db = NULL;

	g_assert_cmpint(sqlite3_open(locker->path, &db), ==, SQLITE_OK);
	g_assert_cmpint(sqlite3_exec(db, "BEGIN EXCLUSIVE", NULL, NULL, NULL),
	                ==, SQLITE_OK);

	g_mutex_lock(&locker->lock);
	locker->held = TRUE;
	g_cond_signal(&locker->cond);
	g_mutex_unlock(&locker->lock);

	g_usleep((gulong)locker->hold_ms * 1000);

	sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
	sqlite3_close_v2(db);

	return NULL;
}

/* Starts a locker on @path and returns once it holds the lock. */
static GThread *
lock_for(
	Locker      *locker,
	const gchar *path,
	guint        hold_ms
){
	GThread *thread;

	locker->path = g_strdup(path);
	locker->hold_ms = hold_ms;
	locker->held = FALSE;
	g_mutex_init(&locker->lock);
	g_cond_init(&locker->cond);

	thread = g_thread_new("clawt-test-locker", locker_run, locker);

	g_mutex_lock(&locker->lock);
	while (!locker->held)
		g_cond_wait(&locker->cond, &locker->lock);
	g_mutex_unlock(&locker->lock);

	return thread;
}

static void
locker_done(
	Locker  *locker,
	GThread *thread
){
	g_thread_join(thread);
	g_mutex_clear(&locker->lock);
	g_cond_clear(&locker->cond);
	g_free(locker->path);
}

static void
test_a_handoff_update_waits_and_says_why(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-busy-handoff-XXXXXX",
	                                       NULL);
	g_autofree gchar *path = g_build_filename(dir, "handoffs.db", NULL);
	g_autoptr(ClawtHandoffStore) store = NULL;
	g_autoptr(ClawtHandoff) handoff = NULL;
	g_autoptr(GError) error = NULL;
	Locker locker = { 0 };
	GThread *thread;

	store = clawt_handoff_store_new(path, &error);
	g_assert_no_error(error);
	handoff = clawt_handoff_new("task-1", "chief", "worker", "you know it");
	g_assert_true(clawt_handoff_store_queue(store, handoff, &error));
	g_assert_no_error(error);

	/* A short lock is waited out. */
	thread = lock_for(&locker, path, 300);
	clawt_handoff_set_attempts(handoff, 1);
	g_assert_true(clawt_handoff_store_update(store, handoff, &error));
	g_assert_no_error(error);
	locker_done(&locker, thread);

	/* One held past the wait is a failure, not a missing handoff. */
	thread = lock_for(&locker, path, 3500);
	clawt_handoff_set_attempts(handoff, 2);
	g_assert_false(clawt_handoff_store_update(store, handoff, &error));
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED);
	g_clear_error(&error);
	locker_done(&locker, thread);

	g_clear_object(&store);
	clawt_test_remove_tree(dir);
}

static void
test_a_decision_waits_for_the_lock(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-busy-decision-XXXXXX",
	                                       NULL);
	g_autofree gchar *path = g_build_filename(dir, "decisions.db", NULL);
	g_autoptr(ClawtDecisionStore) store = NULL;
	g_autoptr(ClawtDecision) decision = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	Locker locker = { 0 };
	GThread *thread;

	store = clawt_decision_store_new(path, &error);
	g_assert_no_error(error);

	thread = lock_for(&locker, path, 300);
	decision = clawt_decision_new(NULL, "chief", "Which way?");
	id = clawt_decision_store_post(store, decision, &error);
	g_assert_no_error(error);
	g_assert_nonnull(id);
	locker_done(&locker, thread);

	g_clear_object(&store);
	clawt_test_remove_tree(dir);
}

static void
test_a_memory_waits_for_the_lock(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-busy-memory-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "memories.db", NULL);
	g_autoptr(ClawtMemoryStore) store = NULL;
	g_autoptr(ClawtMemory) memory = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	Locker locker = { 0 };
	GThread *thread;

	store = clawt_memory_store_new(path, &error);
	g_assert_no_error(error);
	memory = clawt_memory_new("the first one");
	g_free(clawt_memory_store_add(store, memory, &error));
	g_assert_no_error(error);

	thread = lock_for(&locker, path, 300);
	g_clear_pointer(&memory, clawt_memory_free);
	memory = clawt_memory_new("written while somebody held the file");
	id = clawt_memory_store_add(store, memory, &error);
	g_assert_no_error(error);
	g_assert_nonnull(id);
	locker_done(&locker, thread);

	g_clear_object(&store);
	clawt_test_remove_tree(dir);
}

int
main(int argc, char *argv[])
{
	clawt_test_init(&argc, &argv);

	g_test_add_func("/store-busy/handoff-update",
	                test_a_handoff_update_waits_and_says_why);
	g_test_add_func("/store-busy/decision-post",
	                test_a_decision_waits_for_the_lock);
	g_test_add_func("/store-busy/memory-add",
	                test_a_memory_waits_for_the_lock);

	return g_test_run();
}
