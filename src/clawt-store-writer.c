/*
 * clawt-store-writer.c - The one serial thread the daemon's stores write on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-store-writer.h.  The shape is the usage ledger's writer
 * (VENTURE #212): a GThreadPool of one exclusive thread, whose queue
 * order is the run order, and a pending count a flush waits on.
 */

#include "clawtilla.h"
#include "clawt-store-writer.h"

typedef struct {
	ClawtStoreJobFunc run;
	gpointer          data;
	GDestroyNotify    destroy;
} StoreJob;

static GThreadPool *store_writer = NULL;
static GMutex       store_lock;
static GCond        store_idle;
static guint        store_pending = 0;
static guint        store_delay_ms = 0;
static GThread     *store_thread = NULL;   /* set by the writer itself */

/* One less outstanding; the last one wakes a flush. */
static void
store_done(void)
{
	g_mutex_lock(&store_lock);
	store_pending--;
	if (store_pending == 0)
		g_cond_broadcast(&store_idle);
	g_mutex_unlock(&store_lock);
}

/* On the writer thread: one job, in the order it was pushed. */
static void
store_run(
	gpointer data,
	gpointer user_data
){
	StoreJob *job = data;
	guint delay;

	(void)user_data;

	g_mutex_lock(&store_lock);
	store_thread = g_thread_self();
	delay = store_delay_ms;
	g_mutex_unlock(&store_lock);

	/* the test hook's slow disk (clawt_store_writer_set_delay()) */
	if (delay > 0)
		g_usleep((gulong)delay * 1000);

	job->run(job->data);

	if (job->destroy != NULL)
		job->destroy(job->data);
	g_free(job);

	store_done();
}

static gpointer
make_writer(
	gpointer data
){
	(void)data;

	/* One thread, exclusive: the queue's order is the write order. */
	return g_thread_pool_new(store_run, NULL, 1, TRUE, NULL);
}

void
clawt_store_writer_push(
	ClawtStoreJobFunc run,
	gpointer          data,
	GDestroyNotify    destroy
){
	static GOnce once = G_ONCE_INIT;
	StoreJob *job;

	g_return_if_fail(run != NULL);

	store_writer = g_once(&once, make_writer, NULL);

	job = g_new0(StoreJob, 1);
	job->run = run;
	job->data = data;
	job->destroy = destroy;

	/*
	 * Counted before the pool can run it: a decrement that won the race
	 * would turn the count over, and a flush would never return.
	 */
	g_mutex_lock(&store_lock);
	store_pending++;
	g_mutex_unlock(&store_lock);

	if (store_writer == NULL || !g_thread_pool_push(store_writer, job, NULL)) {
		/*
		 * No thread to run it on.  Run here rather than drop it: a
		 * mailbox write lost silently is a message delivered twice or
		 * never, and this only happens when the process cannot make a
		 * thread at all.
		 */
		g_warning("store: no writer thread; running a store job inline");
		job->run(job->data);
		if (job->destroy != NULL)
			job->destroy(job->data);
		g_free(job);
		store_done();
	}
}

/* A job's answer on its way back, and where it is going. */
typedef struct {
	GMainContext   *context;   /* owned; NULL for the global default */
	GSourceFunc     func;
	gpointer        data;
	GDestroyNotify  destroy;
} StoreReturn;

static void
store_return_free(
	gpointer data
){
	StoreReturn *back = data;

	if (back->destroy != NULL)
		back->destroy(back->data);
	if (back->context != NULL)
		g_main_context_unref(back->context);
	g_free(back);
}

/*
 * Runs the answer with its context pushed as the thread-default.
 * Dispatching a source does not push the source's context, and anything
 * the answer starts that is async -- an IPC reply's write, a GTask --
 * takes the thread-default for its completion.  Unpushed, that was the
 * global default, which nobody runs in an embedded daemon or a test: a
 * deferred notice reply was written and its completion never ran, so
 * every later reply to that client queued behind it (VENTURE #369).
 */
static gboolean
store_return_run(
	gpointer data
){
	StoreReturn *back = data;
	gboolean again;

	if (back->context != NULL)
		g_main_context_push_thread_default(back->context);
	again = back->func(back->data);
	if (back->context != NULL)
		g_main_context_pop_thread_default(back->context);

	return again;
}

void
clawt_store_writer_return(
	GMainContext   *context,
	GSourceFunc     func,
	gpointer        data,
	GDestroyNotify  destroy
){
	StoreReturn *back;
	GSource *source;

	g_return_if_fail(func != NULL);

	back = g_new0(StoreReturn, 1);
	back->context = context != NULL ? g_main_context_ref(context) : NULL;
	back->func = func;
	back->data = data;
	back->destroy = destroy;

	source = g_idle_source_new();
	g_source_set_priority(source, G_PRIORITY_DEFAULT);
	g_source_set_callback(source, store_return_run, back, store_return_free);
	g_source_set_static_name(source, "clawt-store-writer-return");
	g_source_attach(source, context);
	g_source_unref(source);
}

gboolean
clawt_store_writer_is_current(void)
{
	gboolean current;

	g_mutex_lock(&store_lock);
	current = store_thread != NULL && store_thread == g_thread_self();
	g_mutex_unlock(&store_lock);

	return current;
}

void
clawt_store_writer_flush(void)
{
	/* the writer waiting for itself would wait for ever */
	g_return_if_fail(!clawt_store_writer_is_current());

	g_mutex_lock(&store_lock);
	while (store_pending > 0)
		g_cond_wait(&store_idle, &store_lock);
	g_mutex_unlock(&store_lock);
}

void
clawt_store_writer_set_delay(
	guint milliseconds
){
	g_mutex_lock(&store_lock);
	store_delay_ms = milliseconds;
	g_mutex_unlock(&store_lock);
}

/* ── Removing a tree ─────────────────────────────────────────────── */

typedef struct {
	gchar *path;
	gchar *root;
	gchar *what;
} RemoveTree;

static void
remove_tree_free(
	gpointer data
){
	RemoveTree *job = data;

	g_free(job->path);
	g_free(job->root);
	g_free(job->what);
	g_free(job);
}

static void
remove_tree_run(
	gpointer data
){
	RemoveTree *job = data;
	g_autoptr(GError) error = NULL;

	if (!clawt_remove_tree(job->path, job->root, &error))
		g_message("%s was not removed: %s",
		          job->what != NULL ? job->what : job->path,
		          error->message);
}

void
clawt_store_writer_remove_tree(
	const gchar *path,
	const gchar *root,
	const gchar *what
){
	RemoveTree *job;

	g_return_if_fail(path != NULL);
	g_return_if_fail(root != NULL);

	job = g_new0(RemoveTree, 1);
	job->path = g_strdup(path);
	job->root = g_strdup(root);
	job->what = g_strdup(what);
	clawt_store_writer_push(remove_tree_run, job, remove_tree_free);
}
