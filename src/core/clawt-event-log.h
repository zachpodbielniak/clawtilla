/*
 * clawt-event-log.h - The durable record of what happened
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

#include "clawt-types.h"
#include "core/clawt-event.h"
#include "core/clawt-event-bus.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_EVENT_LOG (clawt_event_log_get_type())

G_DECLARE_FINAL_TYPE(ClawtEventLog, clawt_event_log, CLAWT, EVENT_LOG,
                     GObject)

/**
 * clawt_event_log_new:
 * @dir: directory to write NDJSON files into
 * @retention_days: how long to keep them; 0 keeps everything
 *
 * Returns: (transfer full): a new #ClawtEventLog
 */
ClawtEventLog *clawt_event_log_new(const gchar *dir, gint retention_days);

/**
 * clawt_event_log_attach:
 * @self: a #ClawtEventLog
 * @bus: (transfer none): the bus to record
 *
 * Records everything published on @bus from now on.
 */
void clawt_event_log_attach(ClawtEventLog *self, ClawtEventBus *bus);

/**
 * clawt_event_log_append:
 * @self: a #ClawtEventLog
 * @event: the event to record
 * @error: (out) (optional): return location for a #GError
 *
 * Appends one event.
 *
 * Returns: %TRUE if it was written
 */
gboolean clawt_event_log_append(ClawtEventLog  *self,
                                ClawtEvent     *event,
                                GError        **error);

/**
 * clawt_event_log_read:
 * @self: a #ClawtEventLog
 * @subject: (nullable): only events about this agent, room or task
 * @limit: how many of the most recent to return, or 0 for all
 *
 * Reads events back off disk: clawt_event_log_read_since() with no window.
 *
 * Returns: (transfer full) (element-type ClawtEvent): the events, oldest first
 */
GPtrArray *clawt_event_log_read(ClawtEventLog *self,
                                const gchar   *subject,
                                guint          limit);

/**
 * clawt_event_log_read_since:
 * @self: a #ClawtEventLog
 * @subject: (nullable): only events about this agent, room or task
 * @since_us: only events after this time, in microseconds since the
 *   epoch, or 0 for any time
 * @limit: how many of the most recent to return, or 0 for all
 * @cancellable: (nullable): ends the read early, with what it has
 *
 * Reads events back off disk, a bounded piece at a time from the newest:
 * what it holds is the events it returns, one chunk and one line, however
 * large the files are.  A line longer than 4 MiB is skipped.  A day that
 * ended before @since_us is not opened.
 *
 * It waits for the disk, for as long as the disk takes, and a subject
 * that is not in the log is looked for in every day kept: call it on a
 * worker thread, never on a main context that is serving.  It is safe
 * there while events are appended on another thread.
 *
 * Returns: (transfer full) (element-type ClawtEvent): the events, oldest first
 *
 * Since: 0.99.0
 */
GPtrArray *clawt_event_log_read_since(ClawtEventLog *self,
                                      const gchar   *subject,
                                      gint64         since_us,
                                      guint          limit,
                                      GCancellable  *cancellable);

/**
 * clawt_event_log_sweep:
 * @self: a #ClawtEventLog
 *
 * Deletes log files older than the retention period.
 *
 * Returns: how many files were removed
 */
guint clawt_event_log_sweep(ClawtEventLog *self);

G_END_DECLS
