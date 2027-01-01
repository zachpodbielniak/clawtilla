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
 *
 * Trees are removed on a second thread like it.  How long one takes is up
 * to whoever filled it, and an agent's messages waited behind the files of
 * another that had been removed (VENTURE #1030).
 */

#include "clawtilla.h"
#include "clawt-store-writer.h"

typedef struct {
	ClawtStoreJobFunc run;
	gpointer          data;
	GDestroyNotify    destroy;
	gboolean          removal;   /* on the remover, not the writer */
} StoreJob;

static GThreadPool *store_writer = NULL;
static GMutex       store_lock;
static GCond        store_idle;
static guint        store_pending = 0;
static GThreadPool *store_remover = NULL;  /* trees being removed */
static guint        removals_pending = 0;
static guint        store_delay_ms = 0;
static GThread     *store_thread = NULL;   /* set by the writer itself */
static guint        store_flush_limit_s = 0;   /* 0: a flush waits for ever */
static guint64      store_completed = 0;       /* jobs run, ever */
static gboolean     store_gave_up = FALSE;     /* a bounded flush ran out... */
static guint64      store_gave_up_at = 0;      /* ...with this many run */

/*
 * One less outstanding.  Every one wakes the flushes, not just the
 * last: a bounded flush (VENTURE #719) needs to see the writer moving.
 */
static void
store_done(
	gboolean removal
){
	g_mutex_lock(&store_lock);
	if (removal)
		removals_pending--;
	else
		store_pending--;
	store_completed++;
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
	gboolean removal = job->removal;
	guint delay;

	(void)user_data;

	g_mutex_lock(&store_lock);
	if (!removal)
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

	store_done(removal);
}

static gpointer
make_writer(
	gpointer data
){
	(void)data;

	/* One thread, exclusive: the queue's order is the write order. */
	return g_thread_pool_new(store_run, NULL, 1, TRUE, NULL);
}

static void
store_push(
	ClawtStoreJobFunc run,
	gpointer          data,
	GDestroyNotify    destroy,
	gboolean          removal
){
	static GOnce once = G_ONCE_INIT;
	static GOnce removals_once = G_ONCE_INIT;
	GThreadPool *pool;
	StoreJob *job;

	if (removal)
		pool = store_remover = g_once(&removals_once, make_writer, NULL);
	else
		pool = store_writer = g_once(&once, make_writer, NULL);

	job = g_new0(StoreJob, 1);
	job->run = run;
	job->data = data;
	job->destroy = destroy;
	job->removal = removal;

	/*
	 * Counted before the pool can run it: a decrement that won the race
	 * would turn the count over, and a flush would never return.
	 */
	g_mutex_lock(&store_lock);
	if (removal)
		removals_pending++;
	else
		store_pending++;
	g_mutex_unlock(&store_lock);

	if (pool == NULL || !g_thread_pool_push(pool, job, NULL)) {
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
		store_done(removal);
	}
}

void
clawt_store_writer_push(
	ClawtStoreJobFunc run,
	gpointer          data,
	GDestroyNotify    destroy
){
	g_return_if_fail(run != NULL);

	store_push(run, data, destroy, FALSE);
}

void
clawt_store_writer_push_removal(
	ClawtStoreJobFunc run,
	gpointer          data,
	GDestroyNotify    destroy
){
	g_return_if_fail(run != NULL);

	store_push(run, data, destroy, TRUE);
}

/*
 * A job's answer on its way back, and where it is going.  @context is
 * not a reference: the context owns the source, and a reference held
 * here would keep it alive after its caller dropped it, so the destroy
 * notify would never see that drop (VENTURE #1153).  While the source
 * runs, the iteration holds the context.  NULL is the global default.
 */
typedef struct {
	GMainContext   *context;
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
clawt_store_writer_return_at(
	GMainContext   *context,
	gint            priority,
	GSourceFunc     func,
	gpointer        data,
	GDestroyNotify  destroy
){
	StoreReturn *back;
	GSource *source;

	g_return_if_fail(func != NULL);

	back = g_new0(StoreReturn, 1);
	back->context = context;
	back->func = func;
	back->data = data;
	back->destroy = destroy;

	source = g_idle_source_new();
	g_source_set_priority(source, priority);
	g_source_set_callback(source, store_return_run, back, store_return_free);
	g_source_set_static_name(source, "clawt-store-writer-return");
	g_source_attach(source, context);
	g_source_unref(source);
}

void
clawt_store_writer_return(
	GMainContext   *context,
	GSourceFunc     func,
	gpointer        data,
	GDestroyNotify  destroy
){
	clawt_store_writer_return_at(context, G_PRIORITY_DEFAULT, func, data,
	                             destroy);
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

/* What a flush has still to wait for; with store_lock held. */
static guint
store_left(
	gboolean removals
){
	return store_pending + (removals ? removals_pending : 0);
}

static void
store_flush(
	gboolean removals
){
	/* the writer waiting for itself would wait for ever */
	g_return_if_fail(!clawt_store_writer_is_current());

	g_mutex_lock(&store_lock);

	if (store_flush_limit_s == 0) {
		while (store_left(removals) > 0)
			g_cond_wait(&store_idle, &store_lock);
		g_mutex_unlock(&store_lock);
		return;
	}

	/*
	 * Bounded (VENTURE #719).  Still stuck on the job an earlier flush
	 * gave up on: no second wait for the same job.
	 */
	if (store_left(removals) > 0 && store_gave_up &&
	    store_completed == store_gave_up_at) {
		g_mutex_unlock(&store_lock);
		return;
	}

	{
		gint64 deadline = g_get_monotonic_time() +
		                  (gint64)store_flush_limit_s * G_USEC_PER_SEC;
		guint pending;
		guint removing;

		while (store_left(removals) > 0) {
			if (!g_cond_wait_until(&store_idle, &store_lock, deadline))
				break;
		}

		if (store_left(removals) == 0) {
			store_gave_up = FALSE;
			g_mutex_unlock(&store_lock);
			return;
		}

		pending = store_pending;
		removing = removals ? removals_pending : 0;
		/* Only the writer's own: a long removal says nothing of it. */
		store_gave_up = pending > 0;
		store_gave_up_at = store_completed;
		g_mutex_unlock(&store_lock);

		/* through the log queue in clawtillad, so this cannot block too */
		if (pending > 0)
			g_warning("store: %u write%s still queued after %u s; not "
			          "waiting any longer -- what %s not written is lost, "
			          "as in a crash", pending, pending == 1 ? "" : "s",
			          store_flush_limit_s, pending == 1 ? "it held is" :
			          "they held are");
		if (removing > 0)
			g_message("%u director%s still being removed after %u s; not "
			          "waiting any longer -- the next start goes on with "
			          "a removed agent's", removing,
			          removing == 1 ? "y is" : "ies are",
			          store_flush_limit_s);
	}
}

void
clawt_store_writer_flush(void)
{
	store_flush(FALSE);
}

void
clawt_store_writer_flush_removals(void)
{
	store_flush(TRUE);
}

guint
clawt_store_writer_get_flush_limit(void)
{
	guint seconds;

	g_mutex_lock(&store_lock);
	seconds = store_flush_limit_s;
	g_mutex_unlock(&store_lock);

	return seconds;
}

void
clawt_store_writer_set_flush_limit(
	guint seconds
){
	g_mutex_lock(&store_lock);
	store_flush_limit_s = seconds;
	store_gave_up = FALSE;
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

/* The writer's turn has come; the tree itself is the remover's. */
static void
remove_tree_queue(
	gpointer data
){
	clawt_store_writer_push_removal(remove_tree_run, data, remove_tree_free);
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
	clawt_store_writer_push(remove_tree_queue, job, NULL);
}
