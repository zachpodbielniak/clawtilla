/*
 * clawt-store-writer.h - The one serial thread the daemon's stores write on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private to the library: not in <clawtilla.h>, not scanned into the GIR.
 *
 * The daemon's main context never touches a database file (VENTURE
 * #361).  What used to run there -- an agent's mailbox writes, the usage
 * drain after each reply, an office character's media spend -- is a job
 * pushed here instead, and runs on one thread, in the order it was
 * pushed.  One thread and not a pool, because order is the point: a
 * lease written after an acknowledgement of the same item must land
 * after it, and a read queued after a write must see it.
 *
 * A job that has something to say back says it with
 * clawt_store_writer_return() on the context that pushed it; the writer
 * itself knows nothing of main contexts.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/*
 * ClawtStoreJobFunc:
 * @data: the job's data
 *
 * One job, run on the writer thread.  It owns nothing of the caller's
 * but @data, and must not touch main-context-only state.
 */
typedef void (*ClawtStoreJobFunc)(gpointer data);

/*
 * clawt_store_writer_push:
 * @run: what to do on the writer thread
 * @data: (transfer full): passed to @run
 * @destroy: (nullable): frees @data after @run, on the writer thread
 *
 * Queues @run behind everything pushed before it.  Never blocks.
 */
void clawt_store_writer_push(ClawtStoreJobFunc run,
                             gpointer          data,
                             GDestroyNotify    destroy);

/*
 * clawt_store_writer_push_removal:
 * @run: what to do on the remover thread
 * @data: (transfer full): passed to @run
 * @destroy: (nullable): frees @data after @run, on the remover thread
 *
 * As clawt_store_writer_push(), on a thread of its own that runs one job
 * at a time in the order they came, and that the stores do not wait for.
 * For removing directories, whose size an agent decides.  What has to
 * come after the writes already queued is pushed from a job of the
 * writer, and what the stores are to do afterwards from this one.
 */
void clawt_store_writer_push_removal(ClawtStoreJobFunc run,
                                     gpointer          data,
                                     GDestroyNotify    destroy);

/*
 * clawt_store_writer_return:
 * @context: (nullable): where @func is to run; %NULL for the global default
 * @func: what to run there
 * @data: (transfer full): passed to @func
 * @destroy: (nullable): frees @data after @func, on @context
 *
 * How a job hands its answer back: an idle source on @context, always.
 * Not g_main_context_invoke(), which runs @func on the calling thread
 * when that thread already owns @context, and when @context is the
 * caller's thread-default (unset counts as the global default) and
 * acquire succeeds.  The priority is ignored on that path.  This always
 * attaches a source instead (VENTURE #1153).  @func runs with @context
 * pushed as the thread-default (VENTURE #369), so an async call it
 * starts completes there and not on a loop nobody runs.
 *
 * clawt_store_writer_return_at() is the same hand-back at a priority of
 * the caller's choosing.  This one is that at %G_PRIORITY_DEFAULT.
 */
void clawt_store_writer_return(GMainContext   *context,
                               GSourceFunc     func,
                               gpointer        data,
                               GDestroyNotify  destroy);

/*
 * clawt_store_writer_return_at:
 * @context: (nullable): where @func is to run; %NULL for the global default
 * @priority: the source priority, as g_source_set_priority() takes
 * @func: what to run there
 * @data: (transfer full): passed to @func
 * @destroy: (nullable): frees @data after @func, on @context, and also
 *     when @context is dropped before the source runs
 *
 * clawt_store_writer_return() at @priority.  Always an idle source
 * attached to @context, never run on the caller.  A hand-back that must
 * land after the default-priority work already queued -- removing a
 * scratch agent once task-changed has returned -- passes
 * %G_PRIORITY_DEFAULT_IDLE.  Dropping @context before that source runs
 * calls @destroy once and does not call @func.  The hand-back does not
 * keep @context alive.
 */
void clawt_store_writer_return_at(GMainContext   *context,
                                  gint            priority,
                                  GSourceFunc     func,
                                  gpointer        data,
                                  GDestroyNotify  destroy);

/*
 * clawt_store_writer_flush:
 *
 * Waits until every job pushed before the call has run, but not for the
 * removals.  A blocking
 * wait: for teardown (clawt_daemon_stop(), a mailbox closing its file)
 * and tests, never for a main context that is still serving.  Calling
 * it from the writer thread is refused rather than deadlocking.
 */
void clawt_store_writer_flush(void);

/*
 * clawt_store_writer_flush_removals:
 *
 * clawt_store_writer_flush(), and for the removals too, with everything
 * one thread hands to the other.  For a stop and for tests.
 */
void clawt_store_writer_flush_removals(void);

/*
 * clawt_store_writer_get_flush_limit:
 *
 * Returns: what clawt_store_writer_set_flush_limit() set
 */
guint clawt_store_writer_get_flush_limit(void);

/*
 * clawt_store_writer_set_flush_limit:
 * @seconds: the longest one flush waits; 0 for no bound (the default)
 *
 * For a process on its way out (VENTURE #719).  A stopping daemon
 * waited in clawt_store_writer_flush() behind a writer stuck in a
 * journald sendmsg(), until systemd gave up and aborted it.  With a
 * limit set, a flush waits at most @seconds and then returns with the
 * job still running; and once one has given up, a later flush returns
 * at once unless the writer has finished a job since -- a writer stuck
 * on one job costs one wait, not one per flush.  A job's data is its
 * own, so returning early frees nothing it is using; what it had still
 * to write is lost, as it would be in a crash.
 *
 * Only clawt_daemon_run() sets it, as its stop begins: every caller
 * that reads what a flush waited for (an in-place notice, a rename)
 * runs while the daemon serves, with no limit.  Setting it (to any
 * value) forgets an earlier give-up.
 */
void clawt_store_writer_set_flush_limit(guint seconds);

/*
 * clawt_store_writer_is_current:
 *
 * Returns: whether the calling thread is the writer thread
 */
gboolean clawt_store_writer_is_current(void);

/*
 * clawt_store_writer_set_delay:
 * @milliseconds: how long each job sleeps before it runs; 0 for none
 *
 * A test hook: a slow disk, on the writer and nowhere else, so a test
 * can show the main context keeps running while the store is slow.
 */
void clawt_store_writer_set_delay(guint milliseconds);

/*
 * clawt_store_writer_remove_tree:
 * @path: the directory to remove
 * @root: the directory it must be inside
 * @what: (nullable): named in the log when it cannot be removed
 *
 * clawt_remove_tree() on the remover thread, behind everything pushed to
 * the writer before it (VENTURE #416): a scratch agent's or a rehearsal copy's
 * workspace and state went synchronously, on the daemon's context, when
 * the test or the rehearsal ended.  Never blocks; a failure is logged
 * with g_message() there.
 */
void clawt_store_writer_remove_tree(const gchar *path,
                                    const gchar *root,
                                    const gchar *what);

G_END_DECLS
