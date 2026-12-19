/*
 * clawt-log-queue.c - Log lines written on a thread of their own
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * See clawt-log-queue.h.  One thread, one FIFO, a capacity: order is
 * kept because a log read out of order is a log that lies about cause
 * and effect, and the capacity is what makes a stuck journal cost lines
 * rather than memory.
 */

#include "clawt-log-queue.h"

#include <string.h>

/* How long a fatal line waits for the lines ahead of it. */
#define FATAL_FLUSH_USEC (G_USEC_PER_SEC)

typedef struct {
	GLogLevelFlags  level;
	GLogField      *fields;    /* owned copies */
	gsize           n_fields;
	guint64         dropped_before;  /* lines lost just ahead of this one */
} LogLine;

struct _ClawtLogQueue {
	GLogWriterFunc  sink;
	gpointer        sink_data;
	guint           capacity;

	GMutex          lock;
	GCond           wake;      /* a line was queued, or closing */
	GCond           idle;      /* the queue emptied and nothing is in hand */
	GQueue          lines;     /* LogLine* */
	gboolean        writing;   /* the thread holds a line outside the lock */
	gboolean        closing;
	guint64         dropped;   /* since made */
	guint64         unsaid;    /* dropped since the last queued line */
	GThread        *thread;
};

static void
log_line_free(
	LogLine *line
){
	gsize i;

	for (i = 0; i < line->n_fields; i++) {
		g_free((gchar *)line->fields[i].key);
		g_free((gpointer)line->fields[i].value);
	}
	g_free(line->fields);
	g_free(line);
}

/*
 * A deep copy: GLib's fields point into the caller's stack and its
 * formatted message, both gone by the time the thread writes the line.
 * A value with a length is bytes; one with -1 is a string.
 */
static LogLine *
log_line_copy(
	GLogLevelFlags   level,
	const GLogField *fields,
	gsize            n_fields
){
	LogLine *line = g_new0(LogLine, 1);
	gsize i;

	line->level = level;
	line->n_fields = n_fields;
	line->fields = g_new0(GLogField, MAX(n_fields, 1));

	for (i = 0; i < n_fields; i++) {
		line->fields[i].key = g_strdup(fields[i].key);
		line->fields[i].length = fields[i].length;
		if (fields[i].value == NULL)
			line->fields[i].value = NULL;
		else if (fields[i].length < 0)
			line->fields[i].value = g_strdup(fields[i].value);
		else
			line->fields[i].value = g_memdup2(fields[i].value,
			                                  (gsize)fields[i].length);
	}

	return line;
}

/*
 * The count of lines a full queue cost, said where they went missing.
 * Written through the sink like any line, at warning: somebody reading
 * the journal afterwards needs to know it has a hole in it.
 */
static void
say_dropped(
	ClawtLogQueue *self,
	guint64        count
){
	g_autofree gchar *message = NULL;
	GLogField fields[3];

	message = g_strdup_printf("%" G_GUINT64_FORMAT " log line%s dropped "
	                          "here: the log was not taking lines as fast "
	                          "as they came (VENTURE #720)",
	                          count, count == 1 ? " was" : "s were");
	fields[0].key = "MESSAGE";
	fields[0].value = message;
	fields[0].length = -1;
	fields[1].key = "PRIORITY";
	fields[1].value = "4";
	fields[1].length = -1;
	fields[2].key = "GLIB_DOMAIN";
	fields[2].value = "Clawtilla";
	fields[2].length = -1;

	(void)self->sink(G_LOG_LEVEL_WARNING, fields, G_N_ELEMENTS(fields),
	                 self->sink_data);
}

/* The thread: one line at a time, outside the lock, in queue order. */
static gpointer
log_queue_run(
	gpointer data
){
	ClawtLogQueue *self = data;

	g_mutex_lock(&self->lock);
	for (;;) {
		LogLine *line;

		while (g_queue_is_empty(&self->lines) && !self->closing)
			g_cond_wait(&self->wake, &self->lock);

		line = g_queue_pop_head(&self->lines);
		if (line == NULL)
			break;   /* closing, and nothing left */

		self->writing = TRUE;
		g_mutex_unlock(&self->lock);

		if (line->dropped_before > 0)
			say_dropped(self, line->dropped_before);
		(void)self->sink(line->level, line->fields, line->n_fields,
		                 self->sink_data);
		log_line_free(line);

		g_mutex_lock(&self->lock);
		self->writing = FALSE;
		if (g_queue_is_empty(&self->lines))
			g_cond_broadcast(&self->idle);
	}
	self->writing = FALSE;
	g_cond_broadcast(&self->idle);
	g_mutex_unlock(&self->lock);

	return NULL;
}

ClawtLogQueue *
clawt_log_queue_new(
	GLogWriterFunc sink,
	gpointer       sink_data,
	guint          capacity
){
	ClawtLogQueue *self;

	g_return_val_if_fail(sink != NULL, NULL);

	self = g_new0(ClawtLogQueue, 1);
	self->sink = sink;
	self->sink_data = sink_data;
	self->capacity = capacity > 0 ? capacity : CLAWT_LOG_QUEUE_DEFAULT_CAPACITY;
	g_mutex_init(&self->lock);
	g_cond_init(&self->wake);
	g_cond_init(&self->idle);
	g_queue_init(&self->lines);

	/*
	 * try_new, not new: g_thread_new() aborts when the process cannot
	 * make a thread, and losing the daemon because its logger could not
	 * start would be the wrong way round.  Without one, lines go
	 * straight to the sink, as they did before this existed.
	 */
	self->thread = g_thread_try_new("clawt-log", log_queue_run, self, NULL);

	return self;
}

/* Whether @log_level is a line the process may not live past. */
static gboolean
level_is_last_words(
	GLogLevelFlags log_level
){
	return (log_level & (G_LOG_FLAG_FATAL | G_LOG_LEVEL_ERROR |
	                     G_LOG_LEVEL_CRITICAL)) != 0;
}

GLogWriterOutput
clawt_log_queue_write(
	GLogLevelFlags   log_level,
	const GLogField *fields,
	gsize            n_fields,
	gpointer         user_data
){
	ClawtLogQueue *self = user_data;
	LogLine *line;

	g_return_val_if_fail(self != NULL, G_LOG_WRITER_UNHANDLED);

	/*
	 * No thread, or the thread itself logging (a sink that warns):
	 * queueing there would wait on the very thread that has to drain it.
	 */
	if (self->thread == NULL || g_thread_self() == self->thread)
		return self->sink(log_level, fields, n_fields, self->sink_data);

	/*
	 * Last words are written before returning, behind what is already
	 * queued -- bounded, since the journal may be the thing that is
	 * stuck, and a line out of order beats a line never written.
	 */
	if (level_is_last_words(log_level)) {
		(void)clawt_log_queue_flush(self, FATAL_FLUSH_USEC);
		return self->sink(log_level, fields, n_fields, self->sink_data);
	}

	g_mutex_lock(&self->lock);

	/*
	 * Full: the journal is not reading.  Dropped and counted -- the
	 * count is carried by the next line that does fit, so the notice
	 * lands in the gap.  The copy is made only once there is room, so a
	 * stalled journal costs a counter, not an allocation per line.
	 */
	if (g_queue_get_length(&self->lines) >= self->capacity || self->closing) {
		self->dropped++;
		self->unsaid++;
		g_mutex_unlock(&self->lock);
		return G_LOG_WRITER_HANDLED;
	}

	line = log_line_copy(log_level, fields, n_fields);
	line->dropped_before = self->unsaid;
	self->unsaid = 0;
	g_queue_push_tail(&self->lines, line);
	g_cond_signal(&self->wake);
	g_mutex_unlock(&self->lock);

	return G_LOG_WRITER_HANDLED;
}

gboolean
clawt_log_queue_flush(
	ClawtLogQueue *self,
	gint64         timeout_usec
){
	gint64 deadline;
	gboolean drained;

	g_return_val_if_fail(self != NULL, FALSE);

	if (self->thread == NULL || g_thread_self() == self->thread)
		return TRUE;

	deadline = g_get_monotonic_time() + MAX(timeout_usec, 0);

	g_mutex_lock(&self->lock);
	while (!g_queue_is_empty(&self->lines) || self->writing) {
		if (!g_cond_wait_until(&self->idle, &self->lock, deadline))
			break;
	}
	drained = g_queue_is_empty(&self->lines) && !self->writing;
	g_mutex_unlock(&self->lock);

	return drained;
}

guint64
clawt_log_queue_get_dropped(
	ClawtLogQueue *self
){
	guint64 dropped;

	g_return_val_if_fail(self != NULL, 0);

	g_mutex_lock(&self->lock);
	dropped = self->dropped;
	g_mutex_unlock(&self->lock);

	return dropped;
}

void
clawt_log_queue_free(
	ClawtLogQueue *self
){
	if (self == NULL)
		return;

	if (self->thread != NULL) {
		g_mutex_lock(&self->lock);
		self->closing = TRUE;
		g_cond_broadcast(&self->wake);
		g_mutex_unlock(&self->lock);
		g_thread_join(self->thread);
	}

	g_queue_clear_full(&self->lines, (GDestroyNotify)log_line_free);
	g_cond_clear(&self->idle);
	g_cond_clear(&self->wake);
	g_mutex_clear(&self->lock);
	g_free(self);
}
