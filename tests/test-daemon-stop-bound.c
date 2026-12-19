/*
 * test-daemon-stop-bound.c - A stopping daemon does not wait for ever on its store writer
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #719: clawt_daemon_stop() dropped the read store, whose
 * dispose flushed the store writer with no bound -- and the writer was
 * stuck in journald's sendmsg(), so the stop waited until systemd
 * aborted the daemon.  Here the writer is held by a job that waits on a
 * gate, and clawt_daemon_run() is asked to quit.  The assertion is about
 * order, not time: run() must come back while the gate is still shut.
 * A watchdog opens the gate after thirty seconds, so an unbounded stop
 * fails the assertion rather than hanging the run.
 *
 * VENTURE #728: the usage ledger's tags have a writer of their own, and
 * its flush in the stop stayed unbounded.  The same, with that writer
 * held on a gate before its tag.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"
#include "usage/clawt-usage-private.h"

#include <string.h>

typedef struct {
	GMutex   lock;
	GCond    cond;
	gboolean shut;
	gboolean entered;
	gboolean opened_by_watchdog;
} Gate;

/* The stuck job: holds the writer until the gate opens. */
static void
gate_job(
	gpointer data
){
	Gate *gate = data;

	g_mutex_lock(&gate->lock);
	gate->entered = TRUE;
	g_cond_broadcast(&gate->cond);
	while (gate->shut)
		g_cond_wait(&gate->cond, &gate->lock);
	g_mutex_unlock(&gate->lock);
}

static gpointer
watchdog_run(
	gpointer data
){
	Gate *gate = data;
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	g_mutex_lock(&gate->lock);
	while (gate->shut)
		if (!g_cond_wait_until(&gate->cond, &gate->lock, deadline))
			break;
	if (gate->shut) {
		gate->opened_by_watchdog = TRUE;
		gate->shut = FALSE;
		g_cond_broadcast(&gate->cond);
	}
	g_mutex_unlock(&gate->lock);

	return NULL;
}

typedef struct {
	ClawtDaemon *daemon;
	Gate        *gate;
} Quit;

/* On the serving loop: jam the writer, then ask the daemon to stop. */
static gboolean
jam_and_quit(
	gpointer data
){
	Quit *quit = data;
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	clawt_store_writer_push(gate_job, quit->gate, NULL);

	/* the writer is inside the job before the stop begins */
	g_mutex_lock(&quit->gate->lock);
	while (!quit->gate->entered)
		if (!g_cond_wait_until(&quit->gate->cond, &quit->gate->lock,
		                       deadline))
			break;
	g_assert_true(quit->gate->entered);
	g_mutex_unlock(&quit->gate->lock);

	clawt_daemon_quit(quit->daemon);

	return G_SOURCE_REMOVE;
}

/* The ledger's writer, held the same way before its tag (#728). */
static void
gate_ledger_hook(
	gpointer tag,
	gpointer data
){
	(void)tag;
	gate_job(data);
}

typedef struct {
	ClawtDaemon *daemon;
	Gate        *gate;
	gchar       *ledger_path;
} LedgerQuit;

/* On the serving loop: jam the ledger's writer, then ask for the stop. */
static gboolean
jam_ledger_and_quit(
	gpointer data
){
	LedgerQuit *quit = data;
	g_autoptr(ClawtUsageOrigin) origin =
		clawt_usage_origin_new(CLAWT_USAGE_ORIGIN_OPERATOR, NULL);
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	clawt_usage_ledger_set_write_hook(gate_ledger_hook, quit->gate);
	clawt_usage_ledger_record_queued(quit->ledger_path, 1,
	                                 g_get_real_time() / G_USEC_PER_SEC,
	                                 NULL, origin);

	g_mutex_lock(&quit->gate->lock);
	while (!quit->gate->entered)
		if (!g_cond_wait_until(&quit->gate->cond, &quit->gate->lock,
		                       deadline))
			break;
	g_assert_true(quit->gate->entered);
	g_mutex_unlock(&quit->gate->lock);

	clawt_daemon_quit(quit->daemon);

	return G_SOURCE_REMOVE;
}

/* The give-up's own warning is the expected one; anything else counts. */
static void
swallow_give_up(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	guint *unexpected = user_data;

	(void)domain;
	(void)level;

	if (strstr(message, "still queued after") != NULL)
		return;
	/* the held tag's file, written once the gate opens after the stop */
	if (strstr(message, "is untagged in") != NULL)
		return;

	g_printerr("unexpected warning: %s\n", message);
	(*unexpected)++;
}

static void
test_a_stuck_writer_does_not_hold_the_stop(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-stop-bound-XXXXXX", NULL);
	g_autofree gchar *config_path = g_build_filename(dir, "config.yaml", NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;
	GMainContext *context;
	ClawtDaemon *daemon;
	GThread *watchdog;
	GSource *source;
	Gate gate = { 0 };
	Quit quit;
	GLogLevelFlags fatal;
	guint handler;
	guint unexpected = 0;
	gint status;

	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		dir, dir, dir, dir);
	g_assert_true(g_file_set_contents(config_path, yaml, -1, &error));
	g_assert_no_error(error);

	g_mutex_init(&gate.lock);
	g_cond_init(&gate.cond);
	gate.shut = TRUE;
	watchdog = g_thread_new("watchdog", watchdog_run, &gate);

	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
	                            swallow_give_up, &unexpected);

	context = g_main_context_new();
	daemon = clawt_daemon_new(config_path, context);
	daemon->stop_store_wait_seconds = 1;

	quit.daemon = daemon;
	quit.gate = &gate;
	source = g_idle_source_new();
	g_source_set_callback(source, jam_and_quit, &quit, NULL);
	g_source_attach(source, context);
	g_source_unref(source);

	status = clawt_daemon_run(daemon);
	g_assert_cmpint(status, ==, 0);

	/* back, and nobody had to open the gate: the stop gave up waiting */
	g_mutex_lock(&gate.lock);
	g_assert_false(gate.opened_by_watchdog);
	gate.shut = FALSE;
	g_cond_broadcast(&gate.cond);
	g_mutex_unlock(&gate.lock);
	g_thread_join(watchdog);

	/* the rest of the suite's flushes wait again, and everything lands */
	clawt_store_writer_set_flush_limit(0);
	clawt_store_writer_flush();

	clawt_test_daemon_stopped();
	g_object_unref(daemon);
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_unref(context);

	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(unexpected, ==, 0);

	g_cond_clear(&gate.cond);
	g_mutex_clear(&gate.lock);
	clawt_test_remove_tree(dir);
}

/*
 * The bound in the writer itself: a flush gives up, a second flush on
 * the same stuck job does not wait again, and once the job finishes a
 * flush waits for the rest as before.
 */
static void
test_a_bounded_flush_waits_once_per_stuck_job(void)
{
	Gate gate = { 0 };
	GThread *watchdog;
	GLogLevelFlags fatal;
	guint handler;
	guint unexpected = 0;

	g_mutex_init(&gate.lock);
	g_cond_init(&gate.cond);
	gate.shut = TRUE;
	watchdog = g_thread_new("watchdog", watchdog_run, &gate);

	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
	                            swallow_give_up, &unexpected);

	clawt_store_writer_set_flush_limit(1);
	clawt_store_writer_push(gate_job, &gate, NULL);
	clawt_store_writer_flush();      /* waits its second, gives up */
	clawt_store_writer_flush();      /* same job: returns at once */

	g_mutex_lock(&gate.lock);
	g_assert_false(gate.opened_by_watchdog);
	g_assert_true(gate.entered);
	gate.shut = FALSE;
	g_cond_broadcast(&gate.cond);
	g_mutex_unlock(&gate.lock);
	g_thread_join(watchdog);

	/*
	 * Unbounded before the last flush.  Still bounded, it returned at
	 * once whenever the opened job had not finished yet (no second wait
	 * on the job it gave up on), and the job then read the gate in this
	 * frame after it had returned: ASan's stack-use-after-return, in a
	 * loaded parallel run.
	 */
	clawt_store_writer_set_flush_limit(0);
	clawt_store_writer_flush();      /* moving again: waited for */

	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(unexpected, ==, 0);

	g_cond_clear(&gate.cond);
	g_mutex_clear(&gate.lock);
}

/*
 * The ledger's writer held on its tag: clawt_daemon_run() must come back
 * with the gate still shut (VENTURE #728).
 */
static void
test_a_stuck_ledger_writer_does_not_hold_the_stop(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("clawt-stop-bound-XXXXXX", NULL);
	g_autofree gchar *config_path = g_build_filename(dir, "config.yaml", NULL);
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) error = NULL;
	GMainContext *context;
	ClawtDaemon *daemon;
	GThread *watchdog;
	GSource *source;
	Gate gate = { 0 };
	LedgerQuit quit;
	GLogLevelFlags fatal;
	guint handler;
	guint unexpected = 0;
	gint status;

	yaml = g_strdup_printf(
		"daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
		"  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
		"defaults:\n  workspace_root: \"%s/agents\"\n",
		dir, dir, dir, dir);
	g_assert_true(g_file_set_contents(config_path, yaml, -1, &error));
	g_assert_no_error(error);

	g_mutex_init(&gate.lock);
	g_cond_init(&gate.cond);
	gate.shut = TRUE;
	watchdog = g_thread_new("watchdog", watchdog_run, &gate);

	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	handler = g_log_set_handler(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
	                            swallow_give_up, &unexpected);

	context = g_main_context_new();
	daemon = clawt_daemon_new(config_path, context);
	daemon->stop_store_wait_seconds = 1;

	quit.daemon = daemon;
	quit.gate = &gate;
	quit.ledger_path = g_build_filename(dir, "ledger.db", NULL);
	source = g_idle_source_new();
	g_source_set_callback(source, jam_ledger_and_quit, &quit, NULL);
	g_source_attach(source, context);
	g_source_unref(source);

	status = clawt_daemon_run(daemon);
	g_assert_cmpint(status, ==, 0);

	/* back, and nobody had to open the gate: the stop gave up waiting */
	g_mutex_lock(&gate.lock);
	g_assert_false(gate.opened_by_watchdog);
	gate.shut = FALSE;
	g_cond_broadcast(&gate.cond);
	g_mutex_unlock(&gate.lock);
	g_thread_join(watchdog);

	/* unbounded again after run(), and the held tag lands */
	clawt_usage_ledger_flush();
	clawt_usage_ledger_set_write_hook(NULL, NULL);

	clawt_test_daemon_stopped();
	g_object_unref(daemon);
	while (g_main_context_iteration(context, FALSE))
		;
	g_main_context_unref(context);

	g_log_remove_handler(G_LOG_DOMAIN, handler);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(unexpected, ==, 0);

	g_free(quit.ledger_path);
	g_cond_clear(&gate.cond);
	g_mutex_clear(&gate.lock);
	clawt_test_remove_tree(dir);
}

int
main(int argc, char **argv)
{
	g_unsetenv("NOTIFY_SOCKET");
	clawt_test_init(&argc, &argv);

	g_test_add_func("/daemon-stop-bound/stuck-writer-does-not-hold-the-stop",
	                test_a_stuck_writer_does_not_hold_the_stop);
	g_test_add_func("/daemon-stop-bound/bounded-flush-waits-once",
	                test_a_bounded_flush_waits_once_per_stuck_job);
	g_test_add_func("/daemon-stop-bound/stuck-ledger-writer-does-not-hold-the-stop",
	                test_a_stuck_ledger_writer_does_not_hold_the_stop);

	return g_test_run();
}
