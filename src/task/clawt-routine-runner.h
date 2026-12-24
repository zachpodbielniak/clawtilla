/*
 * clawt-routine-runner.h - Running the standing work
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The runner knows about time and about the config, and nothing about
 * agents: it decides *that* a routine is due and hands it to a callback.
 * That is what makes "did this fire when it should" answerable without a
 * fleet, and it keeps the daemon's idea of how to start work in one
 * place instead of two.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-types.h"
#include "config/clawt-config.h"
#include "task/clawt-task-store.h"
#include "wait/clawt-condition.h"

G_BEGIN_DECLS

/**
 * ClawtRoutineRunFunc:
 * @routine_id: which routine
 * @agent_id: who should do it
 * @prompt: what to ask for
 * @by_hand: %TRUE for a person's Run now (clawt_routine_runner_run_now()),
 *   %FALSE for the schedule -- a person's explicit action is not
 *   measured by the loop guard's cycle detector, and a refusal of one is
 *   answered to that person rather than filed as an incident
 * @user_data: data passed to clawt_routine_runner_set_run_func()
 * @error: (out) (optional): return location for a #GError
 *
 * Starts one run.
 *
 * Returns: (transfer none) (nullable): the task id, or %NULL with @error
 *   set
 */
typedef const gchar *(*ClawtRoutineRunFunc)(const gchar  *routine_id,
                                            const gchar  *agent_id,
                                            const gchar  *prompt,
                                            gboolean      by_hand,
                                            gpointer      user_data,
                                            GError      **error);

/**
 * ClawtRunEntry:
 * @slot: the scheduled time it was for, as a Unix time; 0 for a run
 *   nothing scheduled -- a person's Run now, or an automation
 * @at: when it was recorded, as a Unix time: the start, or for a missed
 *   time the moment the daemon noticed
 * @outcome: what happened
 * @by_hand: whether a person started it
 * @detail: (nullable): why, when it failed, was refused or was missed
 * @task_id: (nullable): the task the run became
 *
 * One line of a routine's history (since 0.78.0).
 *
 * The runner keeps these beside `last_run`, bounded by
 * `daemon.routine_history_days` and a fixed count per routine, so a
 * calendar can say what happened at a time that has passed rather than
 * only what happened last.
 */
typedef struct {
    gint64           slot;
    gint64           at;
    ClawtRunOutcome  outcome;
    gboolean         by_hand;
    gchar           *detail;
    gchar           *task_id;
} ClawtRunEntry;

#define CLAWT_TYPE_RUN_ENTRY (clawt_run_entry_get_type())

GType clawt_run_entry_get_type(void) G_GNUC_CONST;

/**
 * clawt_run_entry_copy:
 * @self: a #ClawtRunEntry
 *
 * Returns: (transfer full): a copy
 */
ClawtRunEntry *clawt_run_entry_copy(const ClawtRunEntry *self);

/**
 * clawt_run_entry_free:
 * @self: (nullable): a #ClawtRunEntry
 */
void clawt_run_entry_free(ClawtRunEntry *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtRunEntry, clawt_run_entry_free)

#define CLAWT_TYPE_ROUTINE_RUNNER (clawt_routine_runner_get_type())

G_DECLARE_FINAL_TYPE(ClawtRoutineRunner, clawt_routine_runner,
                     CLAWT, ROUTINE_RUNNER, GObject)

/**
 * clawt_routine_runner_new:
 * @config: the fleet configuration
 * @state_path: where to remember what has run
 *
 * Returns: (transfer full): a new #ClawtRoutineRunner
 */
ClawtRoutineRunner *clawt_routine_runner_new(ClawtConfig *config,
                                             const gchar *state_path);

/**
 * clawt_routine_runner_set_run_func:
 * @self: a #ClawtRoutineRunner
 * @func: (scope forever): how to start a run
 * @user_data: data for @func
 *
 * Set once, by the daemon, and never replaced -- hence `forever`.
 */
void clawt_routine_runner_set_run_func(ClawtRoutineRunner  *self,
                                       ClawtRoutineRunFunc  func,
                                       gpointer             user_data);

/**
 * ClawtRoutineWithheldFunc:
 * @agent_id: the routine's agent
 * @user_data: data passed to clawt_routine_runner_set_withheld_func()
 *
 * Whether @agent_id can take no work now.  A scheduled run for such an
 * agent is not started; its slots wait and fold into one run, for the
 * latest of them, once this answers %FALSE.
 *
 * Returns: %TRUE while nothing would be delivered to @agent_id
 */
typedef gboolean (*ClawtRoutineWithheldFunc)(const gchar *agent_id,
                                             gpointer     user_data);

/**
 * clawt_routine_runner_set_withheld_func:
 * @self: a #ClawtRoutineRunner
 * @func: (scope forever) (nullable): the check, or %NULL to treat no
 *   agent as withheld
 * @user_data: data for @func
 *
 * Set once, by the daemon.
 */
void clawt_routine_runner_set_withheld_func(ClawtRoutineRunner       *self,
                                            ClawtRoutineWithheldFunc  func,
                                            gpointer                  user_data);

/**
 * clawt_routine_runner_set_config:
 * @self: a #ClawtRoutineRunner
 * @config: the fleet configuration
 *
 * Points it at a reloaded config.
 */
void clawt_routine_runner_set_config(ClawtRoutineRunner *self,
                                     ClawtConfig        *config);

/**
 * clawt_routine_runner_start:
 * @self: a #ClawtRoutineRunner
 * @context: (nullable): the main context to tick on
 *
 * Begins ticking, once a minute.
 *
 * A minute is the resolution cron has, so anything finer would be work
 * done to arrive at the same answer.  The tick is cheap: it is a
 * comparison per routine.
 */
void clawt_routine_runner_start(ClawtRoutineRunner *self,
                                GMainContext       *context);

void clawt_routine_runner_stop(ClawtRoutineRunner *self);

/**
 * clawt_routine_runner_forget:
 * @self: a #ClawtRoutineRunner
 * @routine_id: a routine that has been removed, or is new
 *
 * Drops everything kept about the routine: its last run, history and
 * failed starts, and a conditional routine's edge, counters and log.  A
 * routine added later under the same id starts as one that has never
 * run, rather than one that missed a run or has already fired.
 *
 * Since: 0.102.0
 */
void clawt_routine_runner_forget(ClawtRoutineRunner *self,
                                 const gchar        *routine_id);

/**
 * clawt_routine_runner_tick:
 * @self: a #ClawtRoutineRunner
 *
 * Considers every routine once, exactly as the timer does.
 *
 * This is what the timer calls, named rather than hidden so that "did
 * this fire when it should" stays answerable without waiting a minute
 * for a tick -- which is the whole reason the runner knows nothing about
 * agents.
 *
 * A routine with `jitter_seconds` is *held* rather than started: it is
 * armed here and runs when its delay elapses, so a tick that arms one
 * has done its job and started nothing.
 */
void clawt_routine_runner_tick(ClawtRoutineRunner *self);

/**
 * clawt_routine_runner_next_run:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 *
 * When it is next due.
 *
 * Returns: (transfer full) (nullable): the time, or %NULL for a manual
 *   or disabled routine
 */
GDateTime *clawt_routine_runner_next_run(ClawtRoutineRunner *self,
                                         const gchar        *routine_id);

/**
 * clawt_routine_runner_next_run_after:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @after: the time to search from, exclusive
 *
 * When it is next due after @after -- clawt_routine_runner_next_run()
 * with the clock passed in, so two answers asked for at one moment are
 * the same answer (since 0.78.0).  `routine.list`'s `next_run` and
 * `routine.upcoming` both come from here.
 *
 * Returns: (transfer full) (nullable): the time, or %NULL for a manual
 *   or disabled routine
 */
GDateTime *clawt_routine_runner_next_run_after(ClawtRoutineRunner *self,
                                               const gchar        *routine_id,
                                               GDateTime          *after);

/**
 * clawt_routine_runner_get_history:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @from: the start, as a Unix time, inclusive
 * @to: the end, as a Unix time, exclusive
 *
 * What the runner remembers of a routine's runs whose time falls in
 * [@from, @to): its scheduled time, or when it started for one nothing
 * scheduled (since 0.78.0).
 *
 * Returns: (transfer full) (element-type ClawtRunEntry): the entries,
 *   oldest first
 */
GPtrArray *clawt_routine_runner_get_history(ClawtRoutineRunner *self,
                                            const gchar        *routine_id,
                                            gint64              from,
                                            gint64              to);

/**
 * clawt_routine_runner_get_pending_slot:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 *
 * The scheduled time a routine is waiting out its jitter for, if it is
 * (since 0.78.0).
 *
 * Returns: the time as a Unix time, or 0 when nothing is pending
 */
gint64 clawt_routine_runner_get_pending_slot(ClawtRoutineRunner *self,
                                             const gchar        *routine_id);

/**
 * clawt_routine_runner_last_run:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @out_state: (out) (optional): how it went
 * @out_detail: (out) (optional) (transfer none): why, when it failed
 *
 * Returns: when it last ran, as a Unix time, or 0
 */
gint64 clawt_routine_runner_last_run(ClawtRoutineRunner  *self,
                                     const gchar         *routine_id,
                                     ClawtRunState       *out_state,
                                     const gchar        **out_detail);

/**
 * clawt_routine_runner_last_task:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 *
 * The task the last run became.  clawt_routine_runner_last_run() says
 * whether that run *started*; how it went is this task's state.
 *
 * Returns: (transfer none) (nullable): the task's id, or %NULL when the
 *   routine has never run or its last run did not start
 *
 * Since: 0.102.0
 */
const gchar *clawt_routine_runner_last_task(ClawtRoutineRunner *self,
                                            const gchar        *routine_id);

/**
 * clawt_routine_runner_run_now:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @error: (out) (optional): return location for a #GError
 *
 * Runs one immediately, whatever its schedule says and whether or not it
 * is enabled.
 *
 * Being able to run a disabled routine is the point: it is how you try
 * one before trusting it with a schedule.
 *
 * A person's Run now: the run function is told @by_hand, so a second
 * press inside the loop guard's cycle window is not refused as a
 * repeat, and a refusal goes back to the person rather than becoming an
 * incident.  Something automated starting a run uses
 * clawt_routine_runner_run_unscheduled() instead.
 *
 * Returns: (transfer none) (nullable): the task id
 */
const gchar *clawt_routine_runner_run_now(ClawtRoutineRunner  *self,
                                          const gchar         *routine_id,
                                          GError             **error);

/**
 * clawt_routine_runner_run_unscheduled:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @by_hand: whether a person's explicit action started it
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_routine_runner_run_now(), saying whether a person asked.  An
 * automation's `run_routine` action is not a person, and is measured by
 * every limit a scheduled run is.
 *
 * Returns: (transfer none) (nullable): the task id
 */
const gchar *clawt_routine_runner_run_unscheduled(
    ClawtRoutineRunner  *self,
    const gchar         *routine_id,
    gboolean             by_hand,
    GError             **error);

/**
 * clawt_routine_runner_catch_up:
 * @self: a #ClawtRoutineRunner
 *
 * Deals with everything whose time passed while the daemon was down.
 *
 * A routine with `catch_up` runs once, however many it missed -- a
 * laptop opened after a long weekend should not deliver a stack of good
 * mornings at once.  Everything else is recorded as missed, which is
 * deliberately not the same as failed: a routine that did not run
 * because the machine was asleep is not broken, and showing it as broken
 * would train somebody to ignore the one that is.
 */
void clawt_routine_runner_catch_up(ClawtRoutineRunner *self);

/**
 * clawt_routine_runner_note_start:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @run_at_us: when the run began, as g_get_real_time() microseconds
 * @computer_error: (nullable): why the agent's computer did not start,
 *   or %NULL when it did
 *
 * Records whether one run's computer came up.
 *
 * A run whose computer started sets the routine's count of failed
 * starts back to zero; one whose computer did not adds one.  A run that
 * began before the routine was last edited counts for nothing either
 * way, because the edit may well have been the fix -- a new agent, a
 * different computer -- and a failure from the old shape must not count
 * against the new one.
 *
 * When the count reaches `routines.max_start_failures` (0 is never) the
 * routine is remembered as turned off, with the error, and this returns
 * %TRUE.  The runner does not change the config itself: the caller turns
 * the routine off through the same save every client uses, so the change
 * is announced, reloaded and visible like any other edit.
 *
 * Returns: %TRUE when this failure reached the limit
 */
gboolean clawt_routine_runner_note_start(
	ClawtRoutineRunner *self,
	const gchar        *routine_id,
	gint64              run_at_us,
	const gchar        *computer_error
);

/**
 * clawt_routine_runner_get_start_failures:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 *
 * Runs in a row whose computer did not start, since the last one that
 * did or the last edit.
 *
 * Returns: the count
 */
guint clawt_routine_runner_get_start_failures(
	ClawtRoutineRunner *self,
	const gchar        *routine_id
);

/**
 * clawt_routine_runner_get_turned_off:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @out_failures: (out) (optional): how many failed starts turned it off
 * @out_error: (out) (optional) (transfer none): the computer's last error
 *
 * Whether the routine was turned off for failing to start, and is still
 * off.  Turning it back on -- `enabled: true`, from any client -- clears
 * this along with the count.
 *
 * Returns: %TRUE when it was turned off for that reason
 */
gboolean clawt_routine_runner_get_turned_off(
	ClawtRoutineRunner  *self,
	const gchar         *routine_id,
	guint               *out_failures,
	const gchar        **out_error
);

/**
 * clawt_routine_jitter_seconds:
 * @routine: a #ClawtRoutine
 *
 * The longest a scheduled run of @routine is held back, in seconds:
 * `jitter_seconds`, clamped to an hour and with a negative value read as
 * none (since 0.78.0).  One copy, so the scheduler and a calendar's
 * jitter window cannot disagree.
 *
 * Returns: the jitter, 0 for none
 */
guint clawt_routine_jitter_seconds(ClawtRoutine *routine);

/**
 * clawt_routine_max_start_failures:
 * @routine: a #ClawtRoutine
 *
 * The routine's `max_start_failures`, with a negative value read as the
 * schema default -- a typo must not quietly turn the guard off.
 *
 * Returns: the limit, 0 for never
 */
guint clawt_routine_max_start_failures(ClawtRoutine *routine);

/**
 * clawt_routine_turned_off_note:
 * @failures: how many failed starts turned it off
 * @error: (nullable): the computer's error
 *
 * What a routine turned off for failing to start says about itself, in
 * every client's list: "turned off after 3 failed starts: <error>".
 *
 * Returns: (transfer full): the sentence
 */
gchar *clawt_routine_turned_off_note(
	guint        failures,
	const gchar *error
);

/**
 * clawt_routine_turned_off_alert:
 * @routine_id: which routine
 * @failures: how many failed starts turned it off
 * @error: (nullable): the computer's error
 *
 * The alert raised when a routine is turned off, naming the routine, the
 * count and the computer's error, and what to do about it.
 *
 * Returns: (transfer full): the sentence
 */
gchar *clawt_routine_turned_off_alert(
	const gchar *routine_id,
	guint        failures,
	const gchar *error
);

/**
 * clawt_routine_start_failures_hint:
 *
 * The short explanation every routine editor shows under the
 * `max_start_failures` field.  One copy, so three clients cannot
 * describe the setting three ways.
 *
 * Returns: (transfer none): the sentence
 */
const gchar *clawt_routine_start_failures_hint(void);

/**
 * ClawtRoutineClockFunc:
 * @user_data: what was passed to the setter
 *
 * The clock a conditional check uses, in microseconds since the epoch.
 * A test injects one.  The daemon leaves it unset and the check uses
 * the real clock.
 *
 * Returns: microseconds since the epoch
 */
typedef gint64 (*ClawtRoutineClockFunc)(gpointer user_data);

/**
 * ClawtRoutineContextFunc:
 * @runner: the runner asking
 * @agent_id: the routine's agent
 * @user_data: what was passed to the setter
 *
 * Builds the services a check runs against.  The daemon wires the real
 * computer, the task store and the event log.  A test wires fakes
 * through clawt_routine_runner_set_command() instead, and this stays
 * unset.
 *
 * Returns: (transfer full): the context
 */
typedef ClawtConditionContext *(*ClawtRoutineContextFunc)(
	ClawtRoutineRunner *runner,
	const gchar        *agent_id,
	gpointer            user_data);

/**
 * ClawtRoutineIncidentFunc:
 * @runner: the runner
 * @routine_id: the routine whose checks failed
 * @agent_id: that routine's agent
 * @reason: why the incident is being raised
 * @user_data: what was passed to the setter
 *
 * Raised after `routines.error_limit` consecutive ERRORs.  The agent
 * is not woken.
 */
typedef void (*ClawtRoutineIncidentFunc)(ClawtRoutineRunner *runner,
                                         const gchar        *routine_id,
                                         const gchar        *agent_id,
                                         const gchar        *reason,
                                         gpointer            user_data);

/**
 * ClawtRoutineDisableFunc:
 * @runner: the runner
 * @routine_id: the routine that fired once
 * @user_data: what was passed to the setter
 *
 * A `once` routine that is not locked, after it has woken the agent.
 * The runner has already set `enabled` false.  This persists that.
 */
typedef void (*ClawtRoutineDisableFunc)(ClawtRoutineRunner *runner,
                                        const gchar        *routine_id,
                                        gpointer            user_data);

/**
 * clawt_routine_runner_set_clock:
 * @self: a #ClawtRoutineRunner
 * @func: (scope forever): the clock, or %NULL for the real one
 * @user_data: data for @func
 *
 * A test injects the clock.  The tick and check_now both read it.
 */
void clawt_routine_runner_set_clock(ClawtRoutineRunner    *self,
                                    ClawtRoutineClockFunc  func,
                                    gpointer               user_data);

/**
 * clawt_routine_runner_set_context_func:
 * @self: a #ClawtRoutineRunner
 * @func: (scope forever): builds a check's services
 * @user_data: data for @func
 *
 * The daemon sets this.  A test leaves it unset and sets the command
 * and the query instead.
 */
void clawt_routine_runner_set_context_func(ClawtRoutineRunner      *self,
                                           ClawtRoutineContextFunc  func,
                                           gpointer                 user_data);

/**
 * clawt_routine_runner_set_command:
 * @self: a #ClawtRoutineRunner
 * @func: (scope forever): runs a command on the routine's own computer
 * @user_data: data for @func
 *
 * Applied to a context the runner builds itself.  A context function
 * that already set a command is left alone when this is %NULL.
 */
void clawt_routine_runner_set_command(ClawtRoutineRunner        *self,
                                      ClawtConditionCommandFunc  func,
                                      gpointer                   user_data);

/**
 * clawt_routine_runner_set_query:
 * @self: a #ClawtRoutineRunner
 * @func: (scope forever): gathers one fact for a leaf
 * @user_data: data for @func
 */
void clawt_routine_runner_set_query(ClawtRoutineRunner      *self,
                                    ClawtConditionQueryFunc  func,
                                    gpointer                 user_data);

/**
 * clawt_routine_runner_set_store:
 * @self: a #ClawtRoutineRunner
 * @store: (nullable) (transfer none): the task store
 *
 * Where a conditional routine's edge, counters and evaluation log are
 * kept.  Not referenced: the caller keeps the store alive for longer
 * than the runner.  %NULL keeps them in memory, which is what a firing
 * test wants.
 */
void clawt_routine_runner_set_store(ClawtRoutineRunner *self,
                                    ClawtTaskStore     *store);

/**
 * clawt_routine_runner_set_incident_func:
 * @self: a #ClawtRoutineRunner
 * @func: (scope forever): files the incident
 * @user_data: data for @func
 *
 * Called once when consecutive ERRORs reach the routine's limit, and
 * not again until a check is not an error.
 */
void clawt_routine_runner_set_incident_func(ClawtRoutineRunner       *self,
                                            ClawtRoutineIncidentFunc  func,
                                            gpointer                  user_data);

/**
 * clawt_routine_runner_set_disable_func:
 * @self: a #ClawtRoutineRunner
 * @func: (scope forever): persists `enabled: false`
 * @user_data: data for @func
 *
 * A locked routine is not passed here and is not disabled.
 */
void clawt_routine_runner_set_disable_func(ClawtRoutineRunner      *self,
                                           ClawtRoutineDisableFunc  func,
                                           gpointer                 user_data);

/**
 * ClawtRoutineFiredFunc:
 * @self: the #ClawtRoutineRunner
 * @routine_id: which routine
 * @agent_id: (nullable): the agent it woke
 * @eval: (transfer none): the check that woke it, leaves and all
 * @user_data: data given to clawt_routine_runner_set_fired_func()
 *
 * A conditional routine's check has woken its agent.
 *
 * Since: 0.102.0
 */
typedef void (*ClawtRoutineFiredFunc)(ClawtRoutineRunner *self,
                                      const gchar        *routine_id,
                                      const gchar        *agent_id,
                                      JsonNode           *eval,
                                      gpointer            user_data);

/**
 * clawt_routine_runner_set_fired_func:
 * @self: a #ClawtRoutineRunner
 * @func: (nullable) (scope forever): told of each wake
 * @user_data: data for @func
 *
 * Called after a true check has started a run, and never for one that
 * was suppressed, that failed to start, or that clawt_routine_runner_test()
 * made: what a check only looked at is not dealt with until somebody
 * has been told.
 *
 * Since: 0.102.0
 */
void clawt_routine_runner_set_fired_func(ClawtRoutineRunner    *self,
                                         ClawtRoutineFiredFunc  func,
                                         gpointer               user_data);

/**
 * clawt_routine_runner_check_now:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @error: (out) (optional): return location for a #GError
 *
 * Evaluates a conditional routine now, ignoring its schedule, and wakes
 * the agent when the firing policy says so.  A simple routine is an
 * error and does not wake.
 *
 * The object is the evaluation (`result`, `leaves`, `prior`) plus
 * `fired` and, when a true check did not wake, `suppress`.
 *
 * Returns: (transfer full) (nullable): the check, or %NULL with @error
 */
JsonNode *clawt_routine_runner_check_now(ClawtRoutineRunner *self,
                                         const gchar        *routine_id,
                                         GError            **error);

/**
 * clawt_routine_runner_test:
 * @self: a #ClawtRoutineRunner
 * @routine_id: (nullable): a routine, for its agent and its tree
 * @when: (nullable): a tree that overrides the routine's
 * @agent_id: (nullable): the agent, when there is no routine
 * @error: (out) (optional): return location for a #GError
 *
 * Evaluates once and wakes nobody.  Nothing is persisted and the edge
 * is not moved.  `fired` on the result is false.
 *
 * Returns: (transfer full) (nullable): the evaluation
 */
JsonNode *clawt_routine_runner_test(ClawtRoutineRunner *self,
                                    const gchar        *routine_id,
                                    JsonNode           *when,
                                    const gchar        *agent_id,
                                    GError            **error);

/**
 * CLAWT_ROUTINE_TEST_PER_AGENT:
 *
 * How many routine tests may run at once as one agent.
 */
#define CLAWT_ROUTINE_TEST_PER_AGENT (1)

/**
 * CLAWT_ROUTINE_TEST_MAX:
 *
 * How many routine tests may run at once in the whole daemon.
 */
#define CLAWT_ROUTINE_TEST_MAX (4)

/**
 * clawt_routine_runner_test_async:
 * @self: a #ClawtRoutineRunner
 * @routine_id: (nullable): a routine, for its agent and its tree
 * @when: (nullable): a tree that overrides the routine's
 * @agent_id: (nullable): the agent, when there is no routine
 * @cancellable: (nullable): cancels the evaluation
 * @callback: (scope async): called with the answer
 * @user_data: data for @callback
 *
 * clawt_routine_runner_test(), with the evaluation on a worker thread so
 * the caller's main loop goes on running while a leaf waits on a
 * command, a URL or a service.  The tree and the agent are resolved
 * before this returns; @callback is called on the thread-default main
 * context of this call.
 *
 * Refused, not queued, with %CLAWT_ERROR_LOOP_LIMIT when a test is
 * already running as the same agent (%CLAWT_ROUTINE_TEST_PER_AGENT) or
 * %CLAWT_ROUTINE_TEST_MAX are running in all.
 * clawt_routine_runner_stop() cancels a test in flight, which then
 * answers with what its leaves could judge.
 */
void clawt_routine_runner_test_async(ClawtRoutineRunner  *self,
                                     const gchar         *routine_id,
                                     JsonNode            *when,
                                     const gchar         *agent_id,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data);

/**
 * clawt_routine_runner_test_finish:
 * @self: a #ClawtRoutineRunner
 * @result: the result passed to the callback
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the evaluation, as
 *   clawt_routine_runner_test() returns it
 */
JsonNode *clawt_routine_runner_test_finish(ClawtRoutineRunner  *self,
                                           GAsyncResult        *result,
                                           GError             **error);

/**
 * clawt_routine_runner_tests_running:
 * @self: a #ClawtRoutineRunner
 *
 * Returns: how many routine tests are in flight
 */
guint clawt_routine_runner_tests_running(ClawtRoutineRunner *self);

/**
 * clawt_routine_runner_history:
 * @self: a #ClawtRoutineRunner
 * @routine_id: which routine
 * @limit: how many of the newest checks, or 0 for the ones kept
 *
 * The checks, oldest first among the ones returned.  Each is `at`,
 * `result`, `fired`, `suppress` when a true check did not wake, and
 * `leaves`.
 *
 * Returns: (transfer full) (nullable): `{id, checks}`
 */
JsonNode *clawt_routine_runner_history(ClawtRoutineRunner *self,
                                       const gchar        *routine_id,
                                       guint               limit);

G_END_DECLS
