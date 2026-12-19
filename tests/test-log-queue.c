/*
 * test-log-queue.c - Log lines that do not wait for the journal
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #720: a g_warning() on the daemon's loop waited in journald's
 * sendmsg(), so a journal that had fallen behind stopped the loop.  The
 * sink here is a gate the test holds shut, standing in for a journal that
 * is not reading.  The assertions are about order, not time: a line
 * written while the gate is shut must come back before the gate opens,
 * and the gate opens on its own only after a watchdog's ten seconds --
 * so a writer that waits for the sink fails the assertion rather than
 * hanging the run.
 */

#include "clawt-log-queue.h"

#include <string.h>

/* The stand-in journal: records lines, and can be held shut. */
typedef struct {
	GMutex     lock;
	GCond      cond;
	gboolean   shut;
	gboolean   entered;          /* the sink is holding a line */
	gboolean   opened_by_watchdog;
	GPtrArray *lines;            /* "LEVEL:message" */
} Journal;

static void
journal_init(
	Journal *journal
){
	g_mutex_init(&journal->lock);
	g_cond_init(&journal->cond);
	journal->lines = g_ptr_array_new_with_free_func(g_free);
}

static void
journal_clear(
	Journal *journal
){
	g_ptr_array_unref(journal->lines);
	g_cond_clear(&journal->cond);
	g_mutex_clear(&journal->lock);
}

static GLogWriterOutput
journal_sink(
	GLogLevelFlags   log_level,
	const GLogField *fields,
	gsize            n_fields,
	gpointer         user_data
){
	Journal *journal = user_data;
	const gchar *message = "";
	gsize i;

	for (i = 0; i < n_fields; i++)
		if (g_strcmp0(fields[i].key, "MESSAGE") == 0)
			message = fields[i].value;

	g_mutex_lock(&journal->lock);
	journal->entered = TRUE;
	g_cond_broadcast(&journal->cond);
	while (journal->shut)
		g_cond_wait(&journal->cond, &journal->lock);
	g_ptr_array_add(journal->lines, g_strdup_printf("%s:%s",
		(log_level & G_LOG_LEVEL_CRITICAL) ? "C" :
		(log_level & G_LOG_LEVEL_WARNING) ? "W" : "M", message));
	journal->entered = FALSE;
	g_mutex_unlock(&journal->lock);

	return G_LOG_WRITER_HANDLED;
}

static void
journal_set_shut(
	Journal  *journal,
	gboolean  shut
){
	g_mutex_lock(&journal->lock);
	journal->shut = shut;
	g_cond_broadcast(&journal->cond);
	g_mutex_unlock(&journal->lock);
}

/* Waits (bounded) until the sink is holding a line behind the gate. */
static void
journal_wait_entered(
	Journal *journal
){
	gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	g_mutex_lock(&journal->lock);
	while (!journal->entered)
		if (!g_cond_wait_until(&journal->cond, &journal->lock, deadline))
			break;
	g_assert_true(journal->entered);
	g_mutex_unlock(&journal->lock);
}

/* Opens the gate after ten seconds, so a blocking writer cannot hang. */
static gpointer
watchdog_run(
	gpointer data
){
	Journal *journal = data;
	gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	g_mutex_lock(&journal->lock);
	while (journal->shut)
		if (!g_cond_wait_until(&journal->cond, &journal->lock, deadline))
			break;
	if (journal->shut) {
		journal->opened_by_watchdog = TRUE;
		journal->shut = FALSE;
		g_cond_broadcast(&journal->cond);
	}
	g_mutex_unlock(&journal->lock);

	return NULL;
}

static void
say(
	ClawtLogQueue  *queue,
	GLogLevelFlags  level,
	const gchar    *message
){
	GLogField fields[2];

	fields[0].key = "MESSAGE";
	fields[0].value = message;
	fields[0].length = -1;
	fields[1].key = "GLIB_DOMAIN";
	fields[1].value = "Clawtilla";
	fields[1].length = -1;

	g_assert_cmpint(clawt_log_queue_write(level, fields, 2, queue), ==,
	                G_LOG_WRITER_HANDLED);
}

static gboolean
watchdog_fired(
	Journal *journal
){
	gboolean fired;

	g_mutex_lock(&journal->lock);
	fired = journal->opened_by_watchdog;
	g_mutex_unlock(&journal->lock);

	return fired;
}

/*
 * The defect: with the gate shut, a line did not come back until the
 * journal took it.  Three lines come back with the gate still shut, and
 * reach the journal in order once it opens.
 */
static void
test_a_stuck_journal_does_not_block(void)
{
	Journal journal = { 0 };
	ClawtLogQueue *queue;
	GThread *watchdog;

	journal_init(&journal);
	journal.shut = TRUE;
	watchdog = g_thread_new("watchdog", watchdog_run, &journal);
	queue = clawt_log_queue_new(journal_sink, &journal, 16);

	say(queue, G_LOG_LEVEL_WARNING, "one");
	say(queue, G_LOG_LEVEL_MESSAGE, "two");
	say(queue, G_LOG_LEVEL_WARNING, "three");

	/* back, and nobody opened the gate: the writer did not wait */
	g_assert_false(watchdog_fired(&journal));

	/* still shut: a bounded flush says so instead of waiting */
	g_assert_false(clawt_log_queue_flush(queue, 50 * 1000));

	journal_set_shut(&journal, FALSE);
	g_thread_join(watchdog);
	g_assert_true(clawt_log_queue_flush(queue, 30 * G_USEC_PER_SEC));

	g_assert_cmpuint(journal.lines->len, ==, 3);
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 0), ==, "W:one");
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 1), ==, "M:two");
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 2), ==, "W:three");
	g_assert_cmpuint(clawt_log_queue_get_dropped(queue), ==, 0);

	clawt_log_queue_free(queue);
	journal_clear(&journal);
}

/*
 * A full queue drops and counts, and the count is written where the
 * lines went missing: before the next line that fit.
 */
static void
test_a_full_queue_drops_and_says_so(void)
{
	Journal journal = { 0 };
	ClawtLogQueue *queue;
	GThread *watchdog;
	guint i;

	journal_init(&journal);
	journal.shut = TRUE;
	watchdog = g_thread_new("watchdog", watchdog_run, &journal);
	queue = clawt_log_queue_new(journal_sink, &journal, 4);

	/* the thread takes the first and sits on it behind the gate */
	say(queue, G_LOG_LEVEL_WARNING, "held");
	journal_wait_entered(&journal);

	/* four fit, three do not */
	for (i = 0; i < 7; i++) {
		g_autofree gchar *line = g_strdup_printf("q%u", i);

		say(queue, G_LOG_LEVEL_WARNING, line);
	}
	g_assert_false(watchdog_fired(&journal));
	g_assert_cmpuint(clawt_log_queue_get_dropped(queue), ==, 3);

	journal_set_shut(&journal, FALSE);
	g_thread_join(watchdog);
	g_assert_true(clawt_log_queue_flush(queue, 30 * G_USEC_PER_SEC));

	/* the journal takes lines again: the next one carries the count */
	say(queue, G_LOG_LEVEL_WARNING, "after");
	g_assert_true(clawt_log_queue_flush(queue, 30 * G_USEC_PER_SEC));

	g_assert_cmpuint(journal.lines->len, ==, 7);
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 0), ==, "W:held");
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 1), ==, "W:q0");
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 4), ==, "W:q3");
	g_assert_true(g_str_has_prefix(g_ptr_array_index(journal.lines, 5),
	                               "W:3 log lines were dropped here"));
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 6), ==, "W:after");

	clawt_log_queue_free(queue);
	journal_clear(&journal);
}

/*
 * A critical may be the process's last line: it is written before the
 * call returns, behind the lines already queued.
 */
static void
test_last_words_are_written_before_returning(void)
{
	Journal journal = { 0 };
	ClawtLogQueue *queue;

	journal_init(&journal);
	queue = clawt_log_queue_new(journal_sink, &journal, 16);

	say(queue, G_LOG_LEVEL_MESSAGE, "before");
	say(queue, G_LOG_LEVEL_CRITICAL, "dying");

	g_mutex_lock(&journal.lock);
	g_assert_cmpuint(journal.lines->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 0), ==, "M:before");
	g_assert_cmpstr(g_ptr_array_index(journal.lines, 1), ==, "C:dying");
	g_mutex_unlock(&journal.lock);

	clawt_log_queue_free(queue);
	journal_clear(&journal);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/log-queue/a-stuck-journal-does-not-block",
	                test_a_stuck_journal_does_not_block);
	g_test_add_func("/log-queue/a-full-queue-drops-and-says-so",
	                test_a_full_queue_drops_and_says_so);
	g_test_add_func("/log-queue/last-words-are-written-before-returning",
	                test_last_words_are_written_before_returning);

	return g_test_run();
}
