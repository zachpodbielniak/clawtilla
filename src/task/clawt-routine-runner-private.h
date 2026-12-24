/*
 * clawt-routine-runner-private.h - The runner's instance, shared with
 * the conditional check
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Not installed and not scanned.  The condition check lives in its own
 * file so the schedule's tick stays the simple path it already was.
 */

#pragma once

#include "clawtilla.h"

/*
 * What has run lives in records, beside the config.  The conditional
 * check's edge, counters and log live in condition_store when the daemon
 * handed one over, and in the two hashes when a test did not: a firing
 * test must not need sqlite, and a persistence test must survive a new
 * runner on the same tasks.db.
 *
 * condition_store is not owned.  The runner is unref'd first.
 */
struct _ClawtRoutineRunner {
	GObject parent_instance;

	ClawtConfig *config;
	gchar       *state_path;

	GHashTable *records;    /* routine id -> RunRecord* */
	GHashTable *announced;  /* routine id -> gchar* message */

	ClawtRoutineRunFunc run_func;
	gpointer            run_data;

	ClawtRoutineWithheldFunc withheld_func;
	gpointer                 withheld_data;

	GSource *tick;

	ClawtTaskStore             *condition_store;
	ClawtRoutineClockFunc       clock_func;
	gpointer                    clock_data;
	ClawtRoutineContextFunc     context_func;
	gpointer                    context_data;
	ClawtConditionCommandFunc   command_func;
	gpointer                    command_data;
	ClawtConditionQueryFunc     query_func;
	gpointer                    query_data;
	ClawtRoutineIncidentFunc    incident_func;
	gpointer                    incident_data;
	ClawtRoutineDisableFunc     disable_func;
	gpointer                    disable_data;
	ClawtRoutineFiredFunc       fired_func;
	gpointer                    fired_data;
	GHashTable                 *cond_state; /* id -> JsonObject */
	GHashTable                 *cond_log;   /* id -> GPtrArray of JsonObject */
	GHashTable                 *in_flight;  /* id -> its CondJob, or 1 */
	gchar                      *prompt_extra;

	/*
	 * Checks evaluating on a worker thread: scheduled ones and
	 * routine.test alike.  jobs_running is counted under jobs_lock by
	 * the workers themselves, so clawt_routine_runner_stop() can wait
	 * for them without the main loop; job_cancels and the two test
	 * counts are main-thread state.  generation moves at every stop,
	 * and a check that finishes into a newer one is dropped rather
	 * than applied to a daemon that has gone.
	 */
	GMutex                      jobs_lock;
	GCond                       jobs_cond;
	guint                       jobs_running;
	GPtrArray                  *job_cancels; /* GCancellable*, owned */
	GHashTable                 *tests_by_agent; /* agent -> count */
	guint                       tests_running;
	guint                       generation;
};

/*
 * Cancels every check on a worker and waits, bounded, for the workers
 * to leave the evaluation.  Called by clawt_routine_runner_stop().
 */
void clawt_routine_runner_drain(ClawtRoutineRunner *self);

gint64 clawt_routine_runner_now_us(ClawtRoutineRunner *self);

/*
 * Where a routine with no recorded run or check starts looking for its
 * first time, in Unix seconds: a minute before the runner first saw it
 * switched on in its present shape, which this call notes.
 */
gint64 clawt_routine_runner_watched_since(ClawtRoutineRunner *self,
                                          const gchar        *routine_id,
                                          gint64              now_s);

/*
 * When a conditional routine with an `every` is next checked, no earlier
 * than @after; NULL when it has no interval of its own.
 */
GDateTime *clawt_routine_runner_next_check(ClawtRoutineRunner *self,
                                           ClawtRoutine       *routine,
                                           GDateTime          *after);

/* The schedule's start, with the fence text consumed and cleared. */
const gchar *clawt_routine_runner_wake(ClawtRoutineRunner *self,
                                       ClawtRoutine       *routine,
                                       const gchar        *extra,
                                       GError            **error);

/*
 * One conditional routine, if its check is due.  Synchronous when a
 * clock is injected, so a test does not need a main loop.  Otherwise
 * the evaluation runs on a worker and the wake is applied back here.
 */
void clawt_routine_runner_consider(ClawtRoutineRunner *self,
                                   ClawtRoutine       *routine);
