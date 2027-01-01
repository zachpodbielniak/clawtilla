/*
 * test-store-return.c - A worker's hand-back is a source, not invoke
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * g_main_context_invoke_full() runs the callback on the caller when that
 * thread owns the context, and it ignores the priority on that path
 * (glib 2.88, VENTURE #1153).  clawt_store_writer_return_at() attaches an
 * idle instead.  These tests are the difference: nothing has run when
 * the call returns on a thread that owns the context, a later
 * G_PRIORITY_DEFAULT source still runs before one handed back at
 * G_PRIORITY_DEFAULT_IDLE, the destroy notify runs once after the
 * function, and dropping the context first runs the notify once and
 * never the function.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-store-writer.h"

/* What one hand-back did, and where it sat in the dispatch order. */
typedef struct {
	gint at;
	gint func_runs;
	gint destroy_runs;
	gint func_runs_seen_by_destroy;
} Watch;

/* Shared so two sources can say which ran first. */
static gint dispatch_seq = 0;

static gboolean
watch_func(
	gpointer data
){
	Watch *watch = data;

	dispatch_seq++;
	watch->func_runs++;
	watch->at = dispatch_seq;

	return G_SOURCE_REMOVE;
}

static void
watch_destroy(
	gpointer data
){
	Watch *watch = data;

	watch->destroy_runs++;
	watch->func_runs_seen_by_destroy = watch->func_runs;
}

/* Dispatches ready sources, and gives up rather than waiting. */
static void
dispatch_ready(
	GMainContext *context,
	const Watch  *left,
	const Watch  *right
){
	gint i;

	for (i = 0; i < 20; i++) {
		if (left->func_runs > 0 &&
		    (right == NULL || right->func_runs > 0))
			return;
		g_main_context_iteration(context, FALSE);
	}
}

/*
 * Owning the context is the path invoke takes inline.  The hand-back
 * has not run when the call returns.  The context is not the
 * thread-default: ownership alone is the condition.
 */
static void
test_owned_does_not_run_inline(void)
{
	GMainContext *context;
	Watch watch;
	gint i;

	memset(&watch, 0, sizeof(watch));
	context = g_main_context_new();
	g_assert_true(g_main_context_acquire(context));

	clawt_store_writer_return_at(context, G_PRIORITY_DEFAULT, watch_func,
	                             &watch, watch_destroy);
	g_assert_cmpint(watch.func_runs, ==, 0);
	g_assert_cmpint(watch.destroy_runs, ==, 0);

	for (i = 0; i < 20 && watch.func_runs == 0; i++)
		g_main_context_iteration(context, FALSE);

	g_assert_cmpint(watch.func_runs, ==, 1);
	g_main_context_release(context);
	g_main_context_unref(context);
}

/*
 * The idle-priority hand-back is attached first.  A default-priority
 * source attached afterwards still runs before it.  The same priority
 * for both would run the earlier source first.
 */
static void
test_default_runs_before_idle(void)
{
	GMainContext *context;
	Watch idle_watch;
	Watch default_watch;
	GSource *source;

	memset(&idle_watch, 0, sizeof(idle_watch));
	memset(&default_watch, 0, sizeof(default_watch));
	dispatch_seq = 0;
	context = g_main_context_new();

	clawt_store_writer_return_at(context, G_PRIORITY_DEFAULT_IDLE,
	                             watch_func, &idle_watch, watch_destroy);

	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, watch_func, &default_watch, watch_destroy);
	g_source_attach(source, context);
	g_source_unref(source);

	dispatch_ready(context, &default_watch, &idle_watch);

	g_assert_cmpint(default_watch.at, >, 0);
	g_assert_cmpint(idle_watch.at, >, 0);
	g_assert_cmpint(default_watch.at, <, idle_watch.at);
	g_main_context_unref(context);
}

/* Once, and only after the function has returned. */
static void
test_destroy_once_after_func(void)
{
	GMainContext *context;
	Watch watch;

	memset(&watch, 0, sizeof(watch));
	context = g_main_context_new();

	clawt_store_writer_return_at(context, G_PRIORITY_DEFAULT, watch_func,
	                             &watch, watch_destroy);
	dispatch_ready(context, &watch, NULL);

	g_assert_cmpint(watch.func_runs, ==, 1);
	g_assert_cmpint(watch.destroy_runs, ==, 1);
	g_assert_cmpint(watch.func_runs_seen_by_destroy, ==, 1);
	g_main_context_unref(context);
}

/*
 * The caller drops its context before anyone iterates it.  The notify
 * runs once and the function does not.  A hand-back that kept its own
 * reference would leave the context alive and the notify at zero.
 */
static void
test_dropped_context_notifies_once(void)
{
	GMainContext *context;
	Watch watch;

	memset(&watch, 0, sizeof(watch));
	context = g_main_context_new();

	clawt_store_writer_return_at(context, G_PRIORITY_DEFAULT, watch_func,
	                             &watch, watch_destroy);
	g_main_context_unref(context);

	g_assert_cmpint(watch.func_runs, ==, 0);
	g_assert_cmpint(watch.destroy_runs, ==, 1);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/store-writer/return-at/owned-does-not-run-inline",
	                test_owned_does_not_run_inline);
	g_test_add_func("/store-writer/return-at/default-before-idle",
	                test_default_runs_before_idle);
	g_test_add_func("/store-writer/return-at/destroy-once-after",
	                test_destroy_once_after_func);
	g_test_add_func("/store-writer/return-at/dropped-context",
	                test_dropped_context_notifies_once);

	return g_test_run();
}
