/*
 * clawt-stuck-watch.h - Noticing a stuck task the minute it is stuck
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Three ways a task stops moving without anything failing, each read
 * from what the daemon already knows -- an agent's activity (idle,
 * waiting, working) and its task records:
 *
 *   - **Orphaned.**  An agent is idle while it still owns an open task
 *     (pending or running, with nothing of it handed on).  Nobody is
 *     doing the work and nothing will remind anybody it exists.
 *   - **Missed hand-back.**  A task's child settled, and the parent's
 *     owner has not started a turn since -- whether it was idle or
 *     waiting.  The result is sitting in a mailbox nobody is reading.
 *   - **Hung turn.**  An agent is working, but nothing has been heard of
 *     it or its task for a long time and its processes are not using
 *     the CPU.  A test suite that runs for an hour is busy; a CLI blocked
 *     on a dead socket is not.
 *
 * None of them is a sweep.  Each is one GLib timeout source per task (the
 * first two) or per agent (the third), armed when its condition starts
 * and taken down the moment it stops, so a healthy fleet holds no timer
 * but one per working agent, and an event costs a timestamp.  A timer fires once
 * per stall: it is armed again only when the condition has cleared and
 * started over -- or, for a hung turn, when the next event about it
 * shows it was not hung after all.
 *
 * The watch knows nothing of the daemon.  It is handed facts -- an
 * agent's activity, a task's owner and state, that something was heard
 * -- and says #ClawtStuckWatch::stuck.  daemon-stuck.c feeds it from the
 * event bus and turns the signal into the `task.stuck` event.
 *
 * Not called "stalled": `stalled` is a task state, a limit stopping the
 * work (see #ClawtTaskState).  A stuck task is still open; nothing
 * stopped it, nobody is moving it.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>

#include "clawt-types.h"
#include "clawt-enums.h"

G_BEGIN_DECLS

/**
 * ClawtStuckSignal:
 * @CLAWT_STUCK_NONE: not stuck
 * @CLAWT_STUCK_ORPHANED: the owner is idle with the task still open
 * @CLAWT_STUCK_MISSED_HANDBACK: a child settled and the owner has not
 *   started a turn since
 * @CLAWT_STUCK_HUNG_TURN: the owner is working, nothing has been heard
 *   for the budget, and its processes are not using the CPU
 *
 * Which of the three ways a task is stuck (since 0.82.0).  Spelled on
 * the wire by clawt_stuck_signal_nick().
 */
typedef enum {
    CLAWT_STUCK_NONE = 0,
    CLAWT_STUCK_ORPHANED,
    CLAWT_STUCK_MISSED_HANDBACK,
    CLAWT_STUCK_HUNG_TURN
} ClawtStuckSignal;

/**
 * clawt_stuck_signal_nick:
 * @signal: a #ClawtStuckSignal
 *
 * Returns: (transfer none): `orphaned`, `missed_handback`, `hung_turn`,
 *   or `none`
 */
const gchar *clawt_stuck_signal_nick(ClawtStuckSignal signal);

/**
 * ClawtStuckCpuFunc:
 * @agent_id: the agent whose turn has gone quiet
 * @begin: %TRUE to take a baseline, %FALSE to compare with it
 * @user_data: what was passed to clawt_stuck_watch_set_cpu_func()
 *
 * Whether the agent's processes are using the CPU.  Called once with
 * @begin %TRUE at the start of the measuring window, whose answer is
 * ignored, and with @begin %FALSE at its end -- and again at the end of
 * each further window while the answer stays %TRUE, each call measuring
 * from the one before.
 *
 * Returns: %TRUE when they used the CPU since the last call
 */
typedef gboolean (*ClawtStuckCpuFunc)(const gchar *agent_id,
                                      gboolean     begin,
                                      gpointer     user_data);

#define CLAWT_TYPE_STUCK_WATCH (clawt_stuck_watch_get_type())

G_DECLARE_FINAL_TYPE(ClawtStuckWatch, clawt_stuck_watch,
                     CLAWT, STUCK_WATCH, GObject)

/**
 * clawt_stuck_watch_new:
 * @context: (nullable): where the timers are attached, or %NULL for the
 *   thread-default context at the time of the call
 *
 * A watch with every signal off until clawt_stuck_watch_set_budgets().
 *
 * Returns: (transfer full): a new #ClawtStuckWatch
 */
ClawtStuckWatch *clawt_stuck_watch_new(GMainContext *context);

/**
 * clawt_stuck_watch_set_budgets:
 * @self: a #ClawtStuckWatch
 * @orphaned_ms: how long an owner may be idle with an open task, 0 off
 * @handback_ms: how long an owner may go without a turn after a child
 *   settled, 0 off
 * @hung_turn_ms: how long a working agent may go unheard of, 0 off
 *
 * In milliseconds, so a test can reach them; the daemon hands over
 * minutes from the configuration.  A timer already armed is re-armed
 * against the new budget, counted from when its condition began, and a
 * signal turned off takes its timers down.
 */
void clawt_stuck_watch_set_budgets(ClawtStuckWatch *self,
                                   guint            orphaned_ms,
                                   guint            handback_ms,
                                   guint            hung_turn_ms);

/**
 * clawt_stuck_watch_get_budget:
 * @self: a #ClawtStuckWatch
 * @signal: which budget
 *
 * Returns: the budget in milliseconds, 0 when that signal is off
 */
guint clawt_stuck_watch_get_budget(ClawtStuckWatch  *self,
                                   ClawtStuckSignal  signal);

/**
 * clawt_stuck_watch_set_cpu_func:
 * @self: a #ClawtStuckWatch
 * @func: (nullable) (scope notified) (closure user_data): asks whether an
 *   agent's processes are using the CPU, or %NULL to count every quiet
 *   turn as idle
 * @user_data: passed to @func
 * @notify: (nullable): frees @user_data
 *
 * With a function, a quiet turn is measured over the last sixth of its
 * budget before it is called hung, and one still using the CPU is
 * measured again every sixth until it says something or goes still.
 */
void clawt_stuck_watch_set_cpu_func(ClawtStuckWatch   *self,
                                    ClawtStuckCpuFunc  func,
                                    gpointer           user_data,
                                    GDestroyNotify     notify);

/**
 * clawt_stuck_watch_set_activity:
 * @self: a #ClawtStuckWatch
 * @agent_id: the agent
 * @activity: what it is doing now
 *
 * The input every signal turns on.  Into %CLAWT_AGENT_ACTIVITY_WORKING
 * is a turn starting: it clears a missed hand-back and arms the hung-turn
 * timer.  Out of it takes that timer down.  Into
 * %CLAWT_AGENT_ACTIVITY_IDLE arms an orphan timer for each open task it
 * owns.  Setting what is already set changes nothing.
 */
void clawt_stuck_watch_set_activity(ClawtStuckWatch    *self,
                                    const gchar        *agent_id,
                                    ClawtAgentActivity  activity);

/**
 * clawt_stuck_watch_set_turn_task:
 * @self: a #ClawtStuckWatch
 * @agent_id: the agent
 * @task_id: (nullable): the task its running turn is about, or %NULL
 *
 * Which task a hung turn is reported against.  Without one the watch
 * names an open task the agent owns, and a working agent that owns none
 * is not reported: this watch is about tasks.
 */
void clawt_stuck_watch_set_turn_task(ClawtStuckWatch *self,
                                     const gchar     *agent_id,
                                     const gchar     *task_id);

/**
 * clawt_stuck_watch_update_task:
 * @self: a #ClawtStuckWatch
 * @task_id: the task
 * @owner: (nullable): its assignee, when that is an agent of this fleet
 * @parent_id: (nullable): the task it was delegated from
 * @state: its state now
 * @hands_back: whether its settling owes the parent's owner a turn --
 *   %FALSE when that owner cancelled it, since an agent is not owed news
 *   of what it did itself
 *
 * What a task is now.  A task first seen finished is not a hand-back:
 * the watch was not there when it settled.  A finished task is dropped,
 * so a retried one is simply new again.
 */
void clawt_stuck_watch_update_task(ClawtStuckWatch *self,
                                   const gchar     *task_id,
                                   const gchar     *owner,
                                   const gchar     *parent_id,
                                   ClawtTaskState   state,
                                   gboolean         hands_back);

/**
 * clawt_stuck_watch_forget_agent:
 * @self: a #ClawtStuckWatch
 * @agent_id: an agent removed from the fleet
 *
 * Takes down its timer and its tasks' timers.
 */
void clawt_stuck_watch_forget_agent(ClawtStuckWatch *self,
                                    const gchar     *agent_id);

/**
 * clawt_stuck_watch_note_event:
 * @self: a #ClawtStuckWatch
 * @agent_id: (nullable): the agent an event was about
 * @task_id: (nullable): the task it was about
 *
 * Something was heard: the hung-turn clock of @agent_id, and of
 * @task_id's owner, starts again.  Costs a timestamp; the timer is not
 * touched until it fires and finds it has to wait longer.
 */
void clawt_stuck_watch_note_event(ClawtStuckWatch *self,
                                  const gchar     *agent_id,
                                  const gchar     *task_id);

/**
 * clawt_stuck_watch_rearm:
 * @self: a #ClawtStuckWatch
 * @task_id: a task whose reported stall is over
 *
 * The task moved while its owner stayed as it was -- a progress note on
 * its behalf -- so a stall already reported is forgotten and its clock
 * starts again from now.  Does nothing for a task not reported.
 */
void clawt_stuck_watch_rearm(ClawtStuckWatch *self,
                             const gchar     *task_id);

/**
 * clawt_stuck_watch_count_timers:
 * @self: a #ClawtStuckWatch
 *
 * For tests, and for anyone checking that a healthy fleet costs nothing.
 *
 * Returns: how many timeout sources are armed
 */
guint clawt_stuck_watch_count_timers(ClawtStuckWatch *self);

G_END_DECLS
