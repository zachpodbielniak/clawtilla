/*
 * clawt-log-queue.h - Log lines written on a thread of their own
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Private: not in <clawtilla.h>, not scanned into the GIR.  Used by
 * clawtillad's main(), which owns the process's logging.
 *
 * GLib's journald writer is a blocking sendmsg() on the journal's
 * socket, so every g_warning() on the daemon's loop waited for journald
 * -- and a journal twenty minutes behind on a stalled disk stopped the
 * loop with it: hellos and status requests went unanswered, and the
 * store writer, logging a warning per skill per agent, held shutdown
 * until systemd aborted it (VENTURE #720, #719).  A writer installed
 * from here copies each line into a bounded queue and returns; one
 * thread hands the lines to the real writer, in order.  When the queue
 * is full the line is dropped and counted, and the count is written
 * where the gap is, once the journal takes lines again.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Lines held for the writer thread before new ones are dropped. */
#define CLAWT_LOG_QUEUE_DEFAULT_CAPACITY (4096)

typedef struct _ClawtLogQueue ClawtLogQueue;

/*
 * clawt_log_queue_new:
 * @sink: the writer the lines are handed to, on the queue's thread
 * @sink_data: (nullable): passed to @sink
 * @capacity: how many lines may wait; 0 means the default
 *
 * Starts the thread.  When no thread can be made, every line is written
 * straight to @sink, as if there were no queue.
 *
 * Returns: (transfer full): the queue
 */
ClawtLogQueue   *clawt_log_queue_new(GLogWriterFunc sink,
                                     gpointer       sink_data,
                                     guint          capacity);

/*
 * clawt_log_queue_write:
 * @log_level: the line's level
 * @fields: (array length=n_fields): its fields
 * @n_fields: how many
 * @user_data: the #ClawtLogQueue
 *
 * A #GLogWriterFunc.  Copies the line into the queue and returns without
 * waiting for the sink.  A line at %G_LOG_LEVEL_ERROR or
 * %G_LOG_LEVEL_CRITICAL, or one flagged fatal, is written before this
 * returns, after the lines ahead of it (waited for at most a second):
 * the process may abort straight after, and the line saying why is the
 * one that must not be lost.  Called on the queue's own thread -- a sink
 * that logs -- the line goes straight to the sink.
 *
 * Returns: %G_LOG_WRITER_HANDLED, also for a line dropped because the
 * queue was full
 */
GLogWriterOutput clawt_log_queue_write(GLogLevelFlags   log_level,
                                       const GLogField *fields,
                                       gsize            n_fields,
                                       gpointer         user_data);

/*
 * clawt_log_queue_flush:
 * @self: the queue
 * @timeout_usec: the longest to wait, in microseconds
 *
 * Waits until every queued line has been handed to the sink, or until
 * @timeout_usec has passed.  Bounded, because a journal that is not
 * reading is the reason the queue exists.
 *
 * Returns: %TRUE when the queue drained in time
 */
gboolean         clawt_log_queue_flush(ClawtLogQueue *self,
                                       gint64         timeout_usec);

/*
 * clawt_log_queue_get_dropped:
 * @self: the queue
 *
 * Returns: how many lines have been dropped since @self was made
 */
guint64          clawt_log_queue_get_dropped(ClawtLogQueue *self);

/*
 * clawt_log_queue_free:
 * @self: (transfer full): the queue
 *
 * Writes what is queued, stops the thread and frees @self.  Waits for
 * the sink without a bound, so it is for a sink known to return -- a
 * test's.  A process exiting with a journal that may be stuck calls
 * clawt_log_queue_flush() and leaves the queue to the exit.
 */
void             clawt_log_queue_free(ClawtLogQueue *self);

G_END_DECLS
