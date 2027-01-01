/*
 * clawt-task-manager.h - Every delegated task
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

#include <glib-object.h>

#include "clawt-types.h"
#include "task/clawt-task.h"
#include "task/clawt-task-store.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_TASK_MANAGER (clawt_task_manager_get_type())

G_DECLARE_FINAL_TYPE(ClawtTaskManager, clawt_task_manager,
                     CLAWT, TASK_MANAGER, GObject)

/**
 * clawt_task_manager_new:
 *
 * Live tasks are served from memory.  Give the manager a store
 * (clawt_task_manager_set_store()) and every change is also written
 * there, the live set is restored from it on start, and older tasks are
 * read back from it on demand; without one, a restart forgets them.
 *
 * Returns: (transfer full): a new #ClawtTaskManager
 */
ClawtTaskManager *clawt_task_manager_new(void);

/**
 * clawt_task_manager_create:
 * @self: a #ClawtTaskManager
 * @origin_agent: who delegated it
 * @assignee: (nullable): who is to do it, or %NULL for the backlog
 * @prompt: what to do
 * @parent_id: (nullable): the task this one was spawned from
 * @error: (out) (optional): return location for a #GError
 *
 * Creates a task, inheriting depth from its parent.  With a %NULL
 * @assignee the task goes on the operator's backlog as
 * %CLAWT_TASK_UNASSIGNED until clawt_task_manager_assign() gives it one.
 *
 * Returns: (transfer none) (nullable): the task, or %NULL if it would be
 *   too deep
 */
ClawtTask *clawt_task_manager_create(ClawtTaskManager  *self,
                                     const gchar       *origin_agent,
                                     const gchar       *assignee,
                                     const gchar       *prompt,
                                     const gchar       *parent_id,
                                     GError           **error);

/**
 * clawt_task_manager_get:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 *
 * The live set first, then any task read back from the store earlier.
 * Nothing is read from the store here (VENTURE #242): a task that
 * finished long ago is answerable (its result, its reason) once
 * clawt_task_manager_fetch_async() has read it back, without reappearing
 * in a live listing.  A borrowed pointer stays valid until the next
 * clawt_task_manager_forget_finished().
 *
 * Returns: (transfer none) (nullable): the task, or %NULL
 */
ClawtTask *clawt_task_manager_get(ClawtTaskManager *self,
                                  const gchar      *task_id);

/**
 * clawt_task_manager_list:
 * @self: a #ClawtTaskManager
 * @assignee: (nullable): only this agent's tasks, or %NULL for all
 * @include_finished: whether to include tasks that have ended
 *
 * Returns: (transfer container) (element-type ClawtTask): matching tasks,
 *   newest first
 */
GPtrArray *clawt_task_manager_list(ClawtTaskManager *self,
                                   const gchar      *assignee,
                                   gboolean          include_finished);

/**
 * clawt_task_manager_list_involving:
 * @self: a #ClawtTaskManager
 * @agent_id: the agent whose tasks are wanted
 * @include_finished: whether to include tasks that have ended
 *
 * Every task @agent_id delegated **or** was assigned, newest first.
 *
 * Both roles, because "my tasks" means both to the agent asking and the
 * two are answered from the same place.  clawt_task_manager_list() takes
 * an assignee alone, which is the operator's question -- an agent that
 * handed work out is not the assignee of any of it, so filtering that
 * way returns nothing to the caller who most needs an answer.
 *
 * The caller tells the two apart by comparing the origin itself; that is
 * presentation rather than filtering.
 *
 * Returns: (transfer container) (element-type ClawtTask): matching tasks
 */
GPtrArray *clawt_task_manager_list_involving(ClawtTaskManager *self,
                                             const gchar      *agent_id,
                                             gboolean          include_finished);

/**
 * clawt_task_manager_list_descendants:
 * @self: a #ClawtTaskManager
 * @agent_id: the agent whose fan-out is wanted
 * @include_finished: whether to include tasks that have ended
 *
 * Every task somewhere below a task @agent_id delegated, newest first.
 *
 * Deliberately excludes what @agent_id is itself a party to --
 * clawt_task_manager_list_involving() answers that, and a task returned
 * by both would be drawn twice under headings that mean different
 * things.  Together they are the whole tree an agent can account for.
 *
 * Without this a delegator could see one level and no further: a chief
 * that gave a lead a job could not list what the lead gave anybody, so a
 * fan-out was unobservable from the one place watching it.
 *
 * Returns: (transfer container) (element-type ClawtTask): matching tasks
 */
GPtrArray *clawt_task_manager_list_descendants(ClawtTaskManager *self,
                                               const gchar      *agent_id,
                                               gboolean          include_finished);

/**
 * clawt_task_manager_count_unfinished_children:
 * @self: a #ClawtTaskManager
 * @task_id: (nullable): a task id
 *
 * How many tasks @task_id handed on have not ended.
 *
 * Direct children only, which is enough by induction: a task cannot end
 * by inference while a child of its own is running, so an unfinished
 * grandchild keeps its parent unfinished and this sees the parent.
 *
 * Returns: the number of unfinished children, or 0 for an unknown task
 */
guint clawt_task_manager_count_unfinished_children(ClawtTaskManager *self,
                                                   const gchar      *task_id);

/**
 * clawt_task_manager_list_children:
 * @self: a #ClawtTaskManager
 * @task_id: (nullable): a task id
 *
 * The tasks @task_id handed on directly, in any state, in the order they
 * were made -- from the live set only, so a child that finished more
 * than a day ago is not among them (since 0.78.0).
 *
 * Returns: (transfer container) (element-type ClawtTask): the children,
 *   borrowed from the manager
 */
GPtrArray *clawt_task_manager_list_children(ClawtTaskManager *self,
                                            const gchar      *task_id);

/**
 * clawt_task_manager_get_checkout_task:
 * @self: a #ClawtTaskManager
 * @origin: (nullable): the agent that handed the work out
 * @assignee: (nullable): the agent doing it
 *
 * The task whose own room takes what @origin says to @assignee without
 * naming one (VENTURE #920): work @origin gave @assignee, with a checkout
 * and a room of its own, that has been started and not ended -- running,
 * or waiting on somebody its assignee named.  Said in the direct room the
 * two share it would start a second session on the same checkout.  With
 * several, the one started last.
 *
 * Returns: (transfer none) (nullable): the task, or %NULL when what
 *   @origin says goes where it was sent
 *
 * Since: 0.99.0
 */
ClawtTask *clawt_task_manager_get_checkout_task(ClawtTaskManager *self,
                                                const gchar      *origin,
                                                const gchar      *assignee);

/**
 * clawt_task_manager_best_of_set:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @state: the state to record
 * @result: (nullable): a result to record, or %NULL to leave it
 * @reason: (nullable): a reason to record, or %NULL to leave it
 *
 * Moves a best-of group or candidate to @state.  Unlike
 * clawt_task_manager_complete(), it does not refuse a task that is not
 * with its assignee, and a reviewer on the task does not bounce it
 * into an ordinary review.
 *
 * Returns: %TRUE if the task existed
 */
gboolean clawt_task_manager_best_of_set(ClawtTaskManager *self,
                                        const gchar      *task_id,
                                        ClawtTaskState    state,
                                        const gchar      *result,
                                        const gchar      *reason);

/**
 * clawt_task_manager_note_progress:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @progress: (nullable): what the assignee wants the delegator to know
 *
 * Records progress without ending the task, and holds off the
 * turn-end inference for one turn.
 *
 * Also moves a pending task to running, because a progress note is proof
 * somebody picked it up.  clawtilla_delegate does not mark a task
 * running -- only the operator and routine paths do -- so an
 * agent-delegated task otherwise reads `pending` for its whole life, and
 * a delegator taking that at face value delegates it a second time.
 *
 * A best-of group is refused: progress belongs on an attempt.
 *
 * Returns: %TRUE if the task existed, had not ended, and was not a
 *   best-of group
 */
gboolean clawt_task_manager_note_progress(ClawtTaskManager *self,
                                          const gchar      *task_id,
                                          const gchar      *progress);

/**
 * clawt_task_manager_note_progress_in_phase:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @progress: (nullable): what the assignee wants the delegator to know
 * @phase: where it says the work has got to, or %CLAWT_TASK_PHASE_NONE
 *   to leave the phase as it is
 *
 * clawt_task_manager_note_progress() with clawtilla_task_progress's
 * `phase` (since 0.78.0): the phase is set after a pending task moves to
 * running, and the one save and ::task-changed carry both.  Validating
 * the spelling is the caller's (clawt_task_phase_parse()).
 *
 * Returns: %TRUE if the task existed and had not ended
 */
gboolean clawt_task_manager_note_progress_in_phase(ClawtTaskManager *self,
                                                   const gchar      *task_id,
                                                   const gchar      *progress,
                                                   ClawtTaskPhase    phase);

/**
 * clawt_task_manager_set_phase:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @phase: the phase reported
 * @error: (out) (optional): return location for a #GError
 *
 * Records a phase report on its own -- the path for a report that comes
 * with something other than a progress note, such as a wait.  Saved,
 * journalled ("phase gating") and announced with ::task-changed when it
 * changes the phase; the same phase again is accepted and changes
 * nothing.  Refused for a task that has finished or is on the backlog.
 *
 * Returns: %TRUE unless refused
 */
gboolean clawt_task_manager_set_phase(ClawtTaskManager  *self,
                                      const gchar       *task_id,
                                      ClawtTaskPhase     phase,
                                      GError           **error);

/**
 * clawt_task_manager_note_activity:
 * @self: a #ClawtTaskManager
 * @task_id: (nullable): the task a turn is on
 * @who: (nullable): whose turn it is
 * @when: when the step was taken, in g_get_real_time() microseconds
 *
 * A streamed step of a turn on @task_id: the agent board's sign of life
 * for it (clawt_task_get_activity_at()).  Only the assignee's steps
 * count.  Memory only and silent.
 *
 * Returns: %TRUE when recorded
 */
gboolean clawt_task_manager_note_activity(ClawtTaskManager *self,
                                          const gchar      *task_id,
                                          const gchar      *who,
                                          gint64            when);

/**
 * clawt_task_manager_note_turn_work:
 * @self: a #ClawtTaskManager
 * @task_id: (nullable): the task the turn is working on
 * @who: whose turn it is
 * @when: when the work was done, in g_get_real_time() microseconds
 *
 * Records that the assignee's turn did work, releasing a progress hold
 * armed earlier in that turn.
 *
 * clawtilla_task_progress is asked for in two places that mean different
 * things: "call it when you stop with work open", and "post progress
 * every twenty minutes".  The second is written partway through a turn
 * that goes on working and ends with the report -- and the hold the note
 * armed swallowed that ending, so the task read running with its result
 * sitting in the room.  A note followed by work was not the turn
 * stopping, so it does not hold the turn's end.
 *
 * Work in a later turn of the task also ends what an earlier turn
 * recorded by stopping with it open (clawt_task_keep_open()).
 *
 * Returns: %TRUE if a hold was released
 */
gboolean clawt_task_manager_note_turn_work(ClawtTaskManager *self,
                                           const gchar      *task_id,
                                           const gchar      *who,
                                           gint64            when);

/**
 * clawt_task_manager_complete_on_turn_end:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @who: the agent whose turn ended
 * @result: what that turn ended with
 * @held_reason: (out) (optional) (transfer full): why it was not
 *   completed, when it was not
 *
 * Completes a task because its assignee's turn ended -- unless something
 * says the work is still going.  An AI CLI cannot end a turn without
 * writing something, so the last thing the assignee wrote is the only
 * evidence there is; right for work-answer-done, and wrong for the
 * assignee that hands part of the job on and reports once at the end --
 * such a turn closed the task under itself, the delegator stopped
 * polling, and the real answer arrived against a task nothing was
 * waiting on.
 *
 * Only the assignee's turn is evidence at all, which is why the caller
 * says whose it was.  Everyone in a task's thread ends turns there --
 * the delegator's, started by a progress note, ends with an
 * acknowledgement -- and completing on any of them recorded "Thanks,
 * carry on" as the result of running work.  Anyone else's turn end
 * leaves the task as it was, with @held_reason naming whose could end
 * it -- and it is checked before the hold below, which is consumed by
 * being checked: another agent's turn must not spend it.
 *
 * A best-of group is vetoed before either of those, and nothing is
 * written onto it: ranking finishes a group, not the delegator's turn.
 *
 * Two things then veto it for the assignee itself, here rather than at
 * the call site so there is one answer: it said so through
 * clawtilla_task_progress, and the task has children of its own still
 * running.  Only the second records @result as the task's progress note
 * -- a task held open by its own fan-out has no deliberate note, while
 * the first already carries one chosen for the purpose, and overwriting
 * that with whatever an AI CLI wrote to end its turn is a strictly
 * worse answer.  The child veto could not fire at all until
 * clawtilla_delegate began recording a parent.
 *
 * A third vetoes it and records @result like the second: a wait the
 * assignee set from a turn on the task is still pending
 * (clawt_task_manager_set_pending_waits_func()).
 *
 * A fourth vetoes it and records nothing: the turn was a one-way notice
 * about this task and carried no other work for it
 * (clawt_task_manager_set_one_way_turn_func()).  It is asked after the
 * hold, so a progress report in that same turn still consumes the hold,
 * and before the child and wait vetoes, so @result is not written over
 * the progress note.  No function is not one-way.
 *
 * Past every veto the result is an inference, marked so
 * (clawt_task_get_result_inferred()), and since 0.95.1 it is not taken
 * as the work being done (VENTURE #491): the task goes to `review`, its
 * reviewer the one it already has or else whoever delegated it, as
 * clawt_task_manager_set_inferred_reviewer_func() names them -- marked
 * clawt_task_get_review_inferred().  Only when nobody is named (a
 * routine's run, another fleet's work, a best-of candidate, a manager
 * with no function) does it complete on the inference, as before.
 *
 * Returns: %TRUE if the task was settled -- completed, or put in review
 */
gboolean clawt_task_manager_complete_on_turn_end(ClawtTaskManager  *self,
                                                 const gchar       *task_id,
                                                 const gchar       *who,
                                                 const gchar       *result,
                                                 gchar            **held_reason);

/**
 * clawt_task_manager_fail_on_turn_end:
 * @self: a #ClawtTaskManager
 * @task_id: a task
 * @who: whose turn ended
 * @reason: why there is no answer
 * @held_reason: (out) (optional) (nullable) (transfer full): why the task
 *   was left open instead
 *
 * The turn that was working on a task ended with nothing said: its
 * assignee was stopped before any answer was accepted.  There is no
 * result to infer, so the task fails with @reason rather than completing
 * on an empty one.
 *
 * What keeps a task open past a turn that ended with words keeps it open
 * past this one: everything clawt_task_manager_complete_on_turn_end()
 * checks before it takes a result, with @reason as the progress note
 * where that records one.
 *
 * Returns: %TRUE if the task failed
 *
 * Since: 0.101.0
 */
gboolean clawt_task_manager_fail_on_turn_end(ClawtTaskManager  *self,
                                             const gchar       *task_id,
                                             const gchar       *who,
                                             const gchar       *reason,
                                             gchar            **held_reason);

/**
 * clawt_task_manager_report_in_review:
 * @self: a #ClawtTaskManager
 * @task_id: a task in review on an inferred result
 * @who: who is reporting -- must be the task's assignee
 * @result: the report
 * @phase: the phase reported with it, or %CLAWT_TASK_PHASE_NONE
 * @error: (out) (optional): why it was refused
 *
 * The assignee's clawtilla_task_complete while the result
 * clawt_task_manager_complete_on_turn_end() inferred is waiting for its
 * reviewer (VENTURE #491).  The report replaces the turn's last words
 * and clears the inferred mark.  When the review was brought in by the
 * inference (clawt_task_get_review_inferred()) the reviewer goes too and
 * the task completes, an ordinary completion with the usual settle
 * notice; when the task has a reviewer of its own it stays in review and
 * that reviewer is asked again (::review-requested), about the report.
 *
 * Refused for anybody but the assignee, and for a task that is not in
 * review on an inferred result.
 *
 * Since: 0.95.1
 *
 * Returns: %TRUE if the report was taken
 */
gboolean clawt_task_manager_report_in_review(ClawtTaskManager  *self,
                                             const gchar       *task_id,
                                             const gchar       *who,
                                             const gchar       *result,
                                             ClawtTaskPhase     phase,
                                             GError           **error);

/**
 * clawt_task_manager_get_open_in_room:
 * @self: a #ClawtTaskManager
 * @room_id: (nullable): the room a turn is in
 * @agent_id: (nullable): whose turn it is
 *
 * The task a turn of @agent_id's in @room_id is a turn *of*: the open
 * task whose own room (`task:<id>`, clawt_task_get_thread_room()) is
 * @room_id and whose assignee is @agent_id.  Open means a turn can be
 * working on it (clawt_task_state_is_active()), the same states
 * clawt_task_manager_complete_on_turn_end() will settle.
 *
 * This is how a notice of the daemon's own -- a wait ending above all --
 * that lands in a task's room knows it is about that task: the turn it
 * starts is the assignee's turn on the task like any other, so what the
 * turn ends with is the result unless clawtilla_task_progress held it
 * (VENTURE #193).  A notice that carries no task id would otherwise
 * start a turn whose closing text went nowhere.
 *
 * Returns: (transfer none) (nullable): the task, or %NULL when @room_id
 *   is not an open task's room or @agent_id is not its assignee
 */
ClawtTask *clawt_task_manager_get_open_in_room(ClawtTaskManager *self,
                                               const gchar      *room_id,
                                               const gchar      *agent_id);

/**
 * clawt_task_manager_note_continuation:
 * @self: a #ClawtTaskManager
 * @task_id: the task the turn was on
 * @who: whose turn it was
 * @known: whether the turn was observed at all (a streamed step or a
 *   clawtilla call) -- %FALSE is neither a strike nor a reset
 * @work_calls: successful tool calls the turn made, not counting
 *   clawtilla_task_progress
 * @error: (nullable): the text of the turn's last failure
 *
 * The progress guard, for a turn that ended with its task still open:
 * a *continuation*.  Two in a row with no successful tool call, or
 * three in a row ending in the same error, end the task as stalled with
 * a reason that says which -- the settle notice then tells the
 * delegator, as for any other stall.
 *
 * Only the assignee's own turns count.  A turn that waits on the task's
 * own children is not a continuation and clears the record, and so
 * does the task ending.  This is the cross-turn half of what
 * #ClawtRepeatWatch does inside one turn; neither sees the other's
 * case.
 *
 * Returns: %TRUE when the task was stalled by this call
 */
gboolean clawt_task_manager_note_continuation(ClawtTaskManager *self,
                                              const gchar      *task_id,
                                              const gchar      *who,
                                              gboolean          known,
                                              guint             work_calls,
                                              const gchar      *error);

/**
 * clawt_task_manager_note_turn_continued:
 * @self: a #ClawtTaskManager
 * @task_id: the task the turn is on
 * @who: whose turn it is
 * @reason: (nullable): why the CLI started another turn, from the runtime
 *
 * The assignee's CLI ended a turn and then began another one by itself,
 * in the same run: a sub-agent or background shell it started finished,
 * and the CLI ran the turn its notification asked for (VENTURE #58).
 * From the daemon's side that is still one turn -- the runtime sends one
 * reply when the run ends -- but it is two to the agent, and a
 * clawtilla_task_progress call in the first was a hold for *that* turn.
 * Left armed, it would veto the later turn's reply, which is the report,
 * and the task would sit running with nothing left to end it.
 *
 * So the hold is spent here, as the end of the earlier turn would have
 * spent it.  A progress call in the later turn arms a fresh one, which
 * still holds the reply.  A note records what happened.  Only the
 * assignee's run counts; anyone else's leaves the task alone.
 *
 * Returns: %TRUE if a hold was spent
 */
gboolean clawt_task_manager_note_turn_continued(ClawtTaskManager *self,
                                                const gchar      *task_id,
                                                const gchar      *who,
                                                const gchar      *reason);

/**
 * clawt_task_manager_abandon_background:
 * @self: a #ClawtTaskManager
 * @task_id: the task the turn is on
 * @who: whose turn it is
 * @what: (nullable): what the runtime stopped waiting for, for the reason
 *
 * The assignee's CLI ended a turn with background work still running, and
 * the runtime stopped waiting for it at its bound
 * (`agents.runtime.background_wait_ms`).  Whatever that work would have
 * produced will not arrive, so the task is failed with @what as its
 * reason -- not left running for a turn nothing will start, and not
 * completed on a reply that says in so many words that the work was not
 * finished.  The settle notice tells the delegator; a failed task can be
 * retried.  Only the assignee's run counts.
 *
 * Returns: %TRUE if the task was failed
 */
gboolean clawt_task_manager_abandon_background(ClawtTaskManager *self,
                                               const gchar      *task_id,
                                               const gchar      *who,
                                               const gchar      *what);

/**
 * clawt_task_manager_complete:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @result: what it produced
 *
 * Returns: %TRUE if the task existed and was running
 */
gboolean clawt_task_manager_complete(ClawtTaskManager *self,
                                     const gchar      *task_id,
                                     const gchar      *result);

/**
 * clawt_task_manager_complete_in_phase:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @result: what it produced
 * @phase: the phase reported with it, or %CLAWT_TASK_PHASE_NONE
 *
 * clawt_task_manager_complete() with clawtilla_task_complete's `phase`
 * (since 0.78.0), recorded before the state moves so the timeline shows
 * the phase the work ended in.
 *
 * A best-of group is refused.  Ranking, or every candidate failing, is
 * what finishes a group; this is the assignee's verb and the group's
 * assignee is the delegator.
 *
 * Returns: %TRUE if the task existed, was running, and was not a
 *   best-of group
 */
gboolean clawt_task_manager_complete_in_phase(ClawtTaskManager *self,
                                              const gchar      *task_id,
                                              const gchar      *result,
                                              ClawtTaskPhase    phase);

/**
 * clawt_task_manager_can_retry:
 * @self: a #ClawtTaskManager
 * @task_id: the task
 * @error: (out) (optional): why it cannot be
 *
 * Whether clawt_task_manager_retry() would take @task_id now.  Asked by
 * whatever offers a Retry, because the state alone does not say: a failed
 * best-of group cannot be retried, nor an attempt whose group is decided.
 *
 * Returns: %TRUE when it can be retried
 *
 * Since: 0.106.0
 */
gboolean clawt_task_manager_can_retry(ClawtTaskManager  *self,
                                      const gchar       *task_id,
                                      GError           **error);

/**
 * clawt_task_manager_retry:
 * @self: a #ClawtTaskManager
 * @task_id: the task
 * @who: who is retrying it: an agent id, or "user"
 * @error: (out) (optional): why it was refused
 *
 * Puts a failed or stalled task back to `pending`, for its assignee to
 * be handed the work again.  The one way a finished task becomes
 * unfinished, and deliberately narrow: a completed task would be redone,
 * a cancelled one was stopped on purpose, and a pending or running one
 * has nothing to retry.  Nor is a best-of group retried, which would start
 * none of its attempts: the work is delegated again.  Emits ::task-changed.
 *
 * Returns: %TRUE if the task was reopened
 */
gboolean clawt_task_manager_retry(ClawtTaskManager  *self,
                                  const gchar       *task_id,
                                  const gchar       *who,
                                  GError           **error);

/**
 * clawt_task_manager_requeue_cut:
 * @self: a #ClawtTaskManager
 * @task_id: the task
 * @cause: what cut its turn, for its journal
 * @error: (out) (optional): why it was refused
 *
 * Puts a task that is still `pending` or `running` back to `pending` for
 * another attempt, counted as a retry by "clawtilla", with "re-queued by
 * clawtilla: @cause" in its journal.  For a turn something outside the
 * task cut short -- a restart (VENTURE #230), an agent stop (VENTURE
 * #219) -- where the task never ended, so clawt_task_manager_retry(),
 * which reopens ended work, does not apply.  Emits ::task-changed; the
 * delegator is not told the task failed, because it did not.
 *
 * Re-queueing alone sends nothing: clawt_incident_desk_requeue_cut()
 * does both.
 *
 * Returns: %TRUE if the task was re-queued
 */
gboolean clawt_task_manager_requeue_cut(ClawtTaskManager  *self,
                                        const gchar       *task_id,
                                        const gchar       *cause,
                                        GError           **error);

/**
 * clawt_task_manager_stall:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @reason: which limit ended it, in words somebody can act on
 *
 * Ends a task that a loop limit stopped. Distinct from
 * clawt_task_manager_fail() on purpose: stalled work can be picked up
 * and finished, failed work has to be diagnosed first, and a reader who
 * cannot tell them apart goes looking for the wrong thing.
 *
 * Returns: %TRUE if the task existed and had not already ended
 */
gboolean clawt_task_manager_stall(ClawtTaskManager *self,
                                  const gchar      *task_id,
                                  const gchar      *reason);

/**
 * clawt_task_manager_stall_by:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @stopped_by: who stopped it: "clawtilla", or "fleet:ALIAS"
 * @room: (nullable): the exchange whose ending stopped it, or %NULL when
 *   it was not an exchange that ended
 * @reason: which limit ended it, in words somebody can act on
 *
 * clawt_task_manager_stall() with its author and, for a task the loop
 * guard stopped, the room to reopen.  Both are on the task before
 * ::task-changed is emitted and are kept by the store.
 *
 * Returns: %TRUE if the task existed and had not already ended
 */
gboolean clawt_task_manager_stall_by(ClawtTaskManager *self,
                                     const gchar      *task_id,
                                     const gchar      *stopped_by,
                                     const gchar      *room,
                                     const gchar      *reason);

/**
 * clawt_task_manager_note_unasked:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @party: who could not be asked
 * @question: (nullable): what the assignee wanted to ask
 *
 * Records a `waiting_on` question that was refused, so the delegator can
 * be told if the task then blocks on something outside the fleet.
 */
void clawt_task_manager_note_unasked(ClawtTaskManager *self,
                                     const gchar      *task_id,
                                     const gchar      *party,
                                     const gchar      *question);

/**
 * clawt_task_manager_fail:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @reason: what went wrong
 *
 * Ends the task as failed.  A best-of group is refused: ranking, or
 * every candidate failing, finishes a group, and this would leave the
 * attempts running.
 *
 * Returns: %TRUE if the task existed, had not already ended, and was
 *   not a best-of group
 */
gboolean clawt_task_manager_fail(ClawtTaskManager *self,
                                 const gchar      *task_id,
                                 const gchar      *reason);

/**
 * clawt_task_manager_cancel:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 * @reason: (nullable): why
 * @who: (nullable): who is cancelling -- an agent id, or "user"
 *
 * Cancels a task and everything it spawned: each of them that
 * clawt_task_state_is_cancellable() allows, a stalled one included.
 *
 * Cancelling only the parent would leave its children running and reporting
 * into a task nobody is waiting for -- which is exactly the runaway
 * cancellation is meant to stop.  @who is recorded on every task in the
 * cascade, so the settle notice can tell a delegator being informed
 * from a delegator being told what it just did itself.
 *
 * Returns: how many tasks were cancelled; 0 is a cancel that did
 *   nothing, and clawt_task_manager_cancel_refusal() says why
 */
guint clawt_task_manager_cancel(ClawtTaskManager *self,
                                const gchar      *task_id,
                                const gchar      *reason,
                                const gchar      *who);

/**
 * clawt_task_manager_cancel_refusal:
 * @self: a #ClawtTaskManager
 * @task_id: (nullable): the task a cancel was asked for
 *
 * What to say when clawt_task_manager_cancel() answered 0: that there is
 * no such task, or the state it is already in.  One sentence for every
 * door, so none of them reports "cancelled 0" as a success (VENTURE
 * #921).
 *
 * Returns: (transfer full): the refusal
 *
 * Since: 0.99.0
 */
gchar *clawt_task_manager_cancel_refusal(ClawtTaskManager *self,
                                         const gchar      *task_id);

/**
 * clawt_task_manager_start_in_turn:
 * @self: a #ClawtTaskManager
 * @task_id: (nullable): a task id
 * @turn_id: (nullable): the turn now working on it
 *
 * As clawt_task_manager_start(), and the journal entry it writes names
 * @turn_id (0.82.0, VENTURE #149): `running in turn <id>`.  A task that
 * is running already -- started at delivery, or on its second turn --
 * gets a journal entry `turn <id>` instead, so every turn that worked on
 * a task is in its history.  A finished or unknown task is left alone.
 *
 * Returns: %TRUE if it was pending
 *
 * Since: 0.82.0
 */
gboolean clawt_task_manager_start_in_turn(ClawtTaskManager *self,
                                          const gchar      *task_id,
                                          const gchar      *turn_id);

/**
 * clawt_task_manager_start:
 * @self: a #ClawtTaskManager
 * @task_id: a task id
 *
 * Marks a task as being worked on.
 *
 * Returns: %TRUE if it was pending
 */
gboolean clawt_task_manager_start(ClawtTaskManager *self,
                                  const gchar      *task_id);

/**
 * clawt_task_manager_requeue_stopped:
 * @self: a #ClawtTaskManager
 * @task_id: an active task
 * @what: the history line, saying a stop interrupted it
 *
 * Puts an active task back to pending, keeping its assignee, for an
 * agent that was stopped (VENTURE #219): the work is handed back when
 * the agent next starts rather than failed.
 *
 * Returns: %TRUE when the task was active and is now pending
 */
gboolean clawt_task_manager_requeue_stopped(ClawtTaskManager *self,
                                            const gchar      *task_id,
                                            const gchar      *what);

/**
 * clawt_task_manager_fail_agent_tasks:
 * @self: a #ClawtTaskManager
 * @agent_id: the assignee
 * @reason: why they fail
 *
 * Fails every unfinished task @agent_id is assigned, with @reason: for an
 * agent that is not coming back.  A task in review is left, because its
 * work is done and its reviewer can still accept it, and so is a best-of
 * group, which its attempts carry.
 *
 * Returns: how many were failed
 */
guint clawt_task_manager_fail_agent_tasks(ClawtTaskManager *self,
                                          const gchar      *agent_id,
                                          const gchar      *reason);

/**
 * clawt_task_manager_orphan_agent_tasks:
 * @self: a #ClawtTaskManager
 * @agent_id: an agent that has gone away
 *
 * Fails the running tasks of an agent that has stopped.
 *
 * Without this a delegator waits for a result that can never arrive,
 * because the agent that owed it no longer exists.
 *
 * Returns: how many tasks were failed
 */
guint clawt_task_manager_orphan_agent_tasks(ClawtTaskManager *self,
                                            const gchar      *agent_id);

/**
 * clawt_task_manager_set_max_depth:
 * @self: a #ClawtTaskManager
 * @max_depth: how deep delegation may nest
 */
void clawt_task_manager_set_max_depth(ClawtTaskManager *self,
                                      guint             max_depth);

/**
 * ClawtTaskPendingWaitsFunc:
 * @task_id: an open task
 * @user_data: the data given to clawt_task_manager_set_pending_waits_func()
 *
 * Returns: how many waits set for @task_id by its assignee are pending
 *
 * Since: 0.85.0
 */
typedef guint (*ClawtTaskPendingWaitsFunc)(const gchar *task_id,
                                           gpointer     user_data);

/**
 * clawt_task_manager_set_pending_waits_func:
 * @self: a #ClawtTaskManager
 * @func: (nullable) (scope notified) (closure user_data): counts a
 *   task's pending waits, or %NULL for none
 * @user_data: passed to @func
 * @destroy: (nullable): frees @user_data when @func is replaced or the
 *   manager is finalized
 *
 * Sets how clawt_task_manager_complete_on_turn_end() counts the waits
 * the assignee has pending for a task.  A manager without a function
 * counts none.
 *
 * Since: 0.85.0
 */
void clawt_task_manager_set_pending_waits_func(ClawtTaskManager          *self,
                                               ClawtTaskPendingWaitsFunc  func,
                                               gpointer                   user_data,
                                               GDestroyNotify             destroy);

/**
 * ClawtTaskInferredReviewerFunc:
 * @task: an open task whose assignee's turn just ended without a report
 * @user_data: the data given to
 *   clawt_task_manager_set_inferred_reviewer_func()
 *
 * Who judges a result inferred from the end of a turn: the agent that
 * delegated @task, `user` when the operator or a person did, or %NULL
 * when nobody here is waiting to judge it (a routine's run, another
 * fleet's work, a rehearsal's copy).
 *
 * Since: 0.95.1
 *
 * Returns: (transfer full) (nullable): the reviewer, or %NULL
 */
typedef gchar *(*ClawtTaskInferredReviewerFunc)(ClawtTask *task,
                                                gpointer   user_data);

/**
 * clawt_task_manager_set_inferred_reviewer_func:
 * @self: a #ClawtTaskManager
 * @func: (nullable) (scope notified) (closure user_data): names the
 *   reviewer of an inferred result, or %NULL for none
 * @user_data: passed to @func
 * @destroy: (nullable): frees @user_data when @func is replaced or the
 *   manager is finalized
 *
 * Sets who clawt_task_manager_complete_on_turn_end() hands an inferred
 * result to (VENTURE #491).  A task with a reviewer of its own keeps
 * it; a manager without a function, or a %NULL answer, completes the
 * task on the inference as before.
 *
 * Since: 0.95.1
 */
void clawt_task_manager_set_inferred_reviewer_func(
    ClawtTaskManager              *self,
    ClawtTaskInferredReviewerFunc  func,
    gpointer                       user_data,
    GDestroyNotify                 destroy);

/**
 * ClawtTaskRunFunc:
 * @task: a task
 * @user_data: the data given to clawt_task_manager_set_run_func()
 *
 * Whether @task is a run a routine or a trigger started, which nobody
 * waits on, rather than work somebody delegated.
 *
 * Since: 0.110.4
 *
 * Returns: %TRUE for a run
 */
typedef gboolean (*ClawtTaskRunFunc)(ClawtTask *task,
                                     gpointer   user_data);

/**
 * clawt_task_manager_set_run_func:
 * @self: a #ClawtTaskManager
 * @func: (nullable) (scope notified) (closure user_data): tells a run from
 *   delegated work, or %NULL when nothing is a run
 * @user_data: passed to @func
 * @destroy: (nullable): frees @user_data when @func is replaced or the
 *   manager is finalized
 *
 * Sets how clawt_task_manager_forget_finished() knows a stalled run from a
 * stalled task.  A task waits in the live list for somebody to decide about
 * it; a run's next one is its retry, so it leaves with the finished work.
 *
 * Since: 0.110.4
 */
void clawt_task_manager_set_run_func(ClawtTaskManager *self,
                                     ClawtTaskRunFunc  func,
                                     gpointer          user_data,
                                     GDestroyNotify    destroy);

/**
 * ClawtTaskOneWayTurnFunc:
 * @task: an open task whose assignee's turn just ended
 * @user_data: the data given to
 *   clawt_task_manager_set_one_way_turn_func()
 *
 * Whether that turn was started by a one-way notice about @task and
 * carried no other work for it.  The closing text must not settle
 * @task, and must not replace its progress note.
 *
 * Since: 0.110.10
 *
 * Returns: %TRUE when the turn is one-way about @task
 */
typedef gboolean (*ClawtTaskOneWayTurnFunc)(ClawtTask *task,
                                            gpointer   user_data);

/**
 * clawt_task_manager_set_one_way_turn_func:
 * @self: a #ClawtTaskManager
 * @func: (nullable) (scope notified) (closure user_data): says whether
 *   the assignee's turn was a one-way notice about the task, or %NULL
 *   for never
 * @user_data: passed to @func
 * @destroy: (nullable): frees @user_data when @func is replaced or the
 *   manager is finalized
 *
 * Sets how clawt_task_manager_complete_on_turn_end() and
 * clawt_task_manager_fail_on_turn_end() tell a one-way notice from work.
 * A manager without a function treats no turn as one-way.  The hold from
 * clawtilla_task_progress is still consumed first, and the progress note
 * is left as it was.
 *
 * Since: 0.110.10
 */
void clawt_task_manager_set_one_way_turn_func(ClawtTaskManager        *self,
                                              ClawtTaskOneWayTurnFunc  func,
                                              gpointer                 user_data,
                                              GDestroyNotify           destroy);

/**
 * clawt_task_manager_set_amend_minutes:
 * @self: a #ClawtTaskManager
 * @minutes: how long after a task was closed by its assignee's turn
 *   ending that clawt_task_manager_amend_result() still accepts a
 *   report, in minutes; 0 refuses every amendment
 *
 * `orchestration.task_amend_minutes` (VENTURE #194).  Since 0.83.0.
 */
void clawt_task_manager_set_amend_minutes(ClawtTaskManager *self,
                                          guint             minutes);

/**
 * clawt_task_manager_get_amend_minutes:
 * @self: a #ClawtTaskManager
 *
 * Returns: the amendment window, in minutes
 */
guint clawt_task_manager_get_amend_minutes(ClawtTaskManager *self);

/**
 * clawt_task_manager_amend_result:
 * @self: a #ClawtTaskManager
 * @task_id: the task
 * @who: the agent reporting
 * @result: the report
 * @phase: the phase it ended in, or %CLAWT_TASK_PHASE_NONE
 * @error: return location for a #GError
 *
 * Replaces the result of a task that was closed by an *inference* --
 * its assignee's turn ended and the turn's last words became the result
 * -- with the report the assignee now makes through
 * clawtilla_task_complete (VENTURE #194).
 *
 * An inference can be wrong in the one way an assignee cannot undo: a
 * Grok CLI turn reached the daemon as several messages, the first
 * closed the task, and the assignee's real report, sent later, was
 * refused because the task "may have already finished".  The work was
 * done and the record said it was an opening sentence.
 *
 * Since 0.95.1 an inference usually puts the task in review instead
 * (VENTURE #491), and the assignee's report then goes through
 * clawt_task_manager_report_in_review().  This is for the inferences
 * that still complete: tasks nobody here is waiting to judge -- a
 * routine's or trigger's run, work done for another fleet (whose
 * amendment crosses back to it), a rehearsal's copy.
 *
 * Accepted only while all of these hold, and refused with a message
 * that names the one that does not:
 *
 *   - @who is the task's assignee;
 *   - the task is `completed`, and that completion was inferred
 *     (clawt_task_get_result_inferred()) -- an explicit
 *     clawtilla_task_complete is the assignee's own word and is never
 *     replaced;
 *   - it has no reviewer: a reviewed task that reached `completed` was
 *     accepted, and an accept is not revised behind the reviewer's
 *     back;
 *   - it is not part of a best-of fan-out, whose results are ranked;
 *   - it closed no longer ago than the amendment window
 *     (clawt_task_manager_set_amend_minutes()).
 *
 * The task stays `completed`.  Its result becomes @result, the flag
 * that said it was inferred is cleared -- so a second amendment is
 * refused, the report being explicit now -- the change is saved and
 * journalled, and ::task-amended is emitted.  ::task-changed is not:
 * every handler of that treats a finished task as a settle, and this
 * is not a second one.
 *
 * Returns: %TRUE if the result was replaced
 */
gboolean clawt_task_manager_amend_result(ClawtTaskManager  *self,
                                         const gchar       *task_id,
                                         const gchar       *who,
                                         const gchar       *result,
                                         ClawtTaskPhase     phase,
                                         GError           **error);

/**
 * clawt_task_manager_set_store:
 * @self: a #ClawtTaskManager
 * @store: (nullable): where to write every change, or %NULL for memory
 *   only
 *
 * From here on every transition is written to @store before
 * ::task-changed is emitted, with a journal row naming what happened.
 * A save that fails is logged and survived: the transition stands.
 */
void clawt_task_manager_set_store(ClawtTaskManager *self,
                                  ClawtTaskStore   *store);

/**
 * clawt_task_manager_get_store:
 * @self: a #ClawtTaskManager
 *
 * Returns: (transfer none) (nullable): the store, or %NULL
 */
ClawtTaskStore *clawt_task_manager_get_store(ClawtTaskManager *self);

/**
 * clawt_task_manager_load:
 * @self: a #ClawtTaskManager
 * @finished_since: also load tasks that finished at or after this Unix
 *   time
 * @error: (out) (optional): return location for a #GError
 *
 * Restores the live set from the store: every task that has not finished
 * and the ones that finished since @finished_since, in creation order.
 *
 * Silent: nothing is emitted, because nothing changed.  Called by a
 * starting daemon before anything listens, so a restored task does not
 * send its settle notice, raise its incident or wake its delegator a
 * second time.  Tasks already in memory are left as they are.
 *
 * Returns: how many tasks were restored
 */
guint clawt_task_manager_load(ClawtTaskManager  *self,
                              gint64             finished_since,
                              GError           **error);

/**
 * clawt_task_manager_save:
 * @self: a #ClawtTaskManager
 * @task: a task this manager holds
 * @what: (nullable): what happened, for the task's journal
 *
 * Writes @task to the store after a change made outside the manager --
 * a field set with clawt_task_set_*() straight after creation, or an
 * owner change from a handoff.  Every transition the manager makes
 * itself is already saved; this is for the rest, which would otherwise
 * be lost to a restart.  A parent set after creation is also refiled in
 * the children index here, which the cancel cascade and
 * clawt_task_manager_count_unfinished_children() read.
 */
void clawt_task_manager_save(ClawtTaskManager *self,
                             ClawtTask        *task,
                             const gchar      *what);

/**
 * clawt_task_manager_rename_agent:
 * @self: a #ClawtTaskManager
 * @from: an agent's id now
 * @to: the id it is to have
 *
 * clawt_task_rename_agent() on every task, finished ones included -- the
 * same agent did that work -- each one it changed saved.  The deliveries
 * held for blocked tasks, the notes and the tasks only the store still
 * has follow in clawt_task_store_rename_agent().
 *
 * Returns: how many tasks in memory changed
 *
 * Since: 0.92.0
 */
guint clawt_task_manager_rename_agent(ClawtTaskManager *self,
                                      const gchar      *from,
                                      const gchar      *to);

/**
 * clawt_task_manager_rename_agent_moved:
 * @self: a #ClawtTaskManager
 * @from: an agent's id now
 * @to: the id it is to have
 * @old_workspace: (nullable): where its workspace was, or %NULL when it
 *   did not move
 * @new_workspace: (nullable): where it is now
 *
 * clawt_task_manager_rename_agent() for an agent whose workspace moved
 * with it: the checkouts its tasks have there are where they are now
 * (clawt_task_move_workspace()), in the task and in the text it is still
 * to be handed over with.
 *
 * Returns: how many tasks in memory changed
 *
 * Since: 0.104.0
 */
guint clawt_task_manager_rename_agent_moved(ClawtTaskManager *self,
                                            const gchar      *from,
                                            const gchar      *to,
                                            const gchar      *old_workspace,
                                            const gchar      *new_workspace);

/**
 * clawt_task_manager_forget_finished:
 * @self: a #ClawtTaskManager
 * @finished_before: drop tasks that finished before this Unix time
 *
 * Takes finished tasks out of memory.  They stay in the store, so
 * clawt_task_manager_get() still answers for them and
 * clawt_task_manager_list_history() still lists them; they only leave
 * the live listings.  A finished task with a child still running stays,
 * and so does one an unfinished task waits for, and one that stalled until
 * somebody retries, closes or cancels it.
 * Does nothing without a store, where forgetting would lose the task.
 *
 * Returns: how many were dropped from memory
 */
guint clawt_task_manager_forget_finished(ClawtTaskManager *self,
                                         gint64            finished_before);

/**
 * clawt_task_manager_forget_finished_full:
 * @self: a #ClawtTaskManager
 * @finished_before: drop tasks that finished before this Unix time
 * @stalled_before: drop even a stalled task nobody has decided about when
 *   it stalled before this Unix time; 0 to keep each until it is decided
 *
 * clawt_task_manager_forget_finished() with an end to how long a stalled
 * task is kept, for a store that deletes old tasks: one still listed after
 * its row was gone would be a task nobody could open.
 *
 * Returns: how many were dropped from memory
 */
guint clawt_task_manager_forget_finished_full(ClawtTaskManager *self,
                                              gint64            finished_before,
                                              gint64            stalled_before);

/**
 * clawt_task_manager_list_history:
 * @self: a #ClawtTaskManager
 * @query: (nullable): what to narrow to
 * @error: (out) (optional): return location for a #GError
 *
 * Every task, finished or not, newest first and one page at a time
 * (clawt_task_store_list()).  From memory when there is no store.
 *
 * Returns: (transfer full) (element-type ClawtTask) (nullable): copies of
 *   the tasks, or %NULL on error
 */
GPtrArray *clawt_task_manager_list_history(ClawtTaskManager     *self,
                                           const ClawtTaskQuery *query,
                                           GError              **error);

/**
 * clawt_task_manager_list_history_page:
 * @self: a #ClawtTaskManager
 * @query: (nullable): what to narrow to
 * @error: (out) (optional): return location for a #GError
 *
 * The same page with the cursor of the next and the ids of the tasks that
 * could not be read (clawt_task_store_list_page()).  From memory when
 * there is no store.
 *
 * Returns: (transfer full) (nullable): the page, its tasks copies, or
 *   %NULL on error
 *
 * Since: 0.99.0
 */
ClawtTaskPage *clawt_task_manager_list_history_page(
    ClawtTaskManager     *self,
    const ClawtTaskQuery *query,
    GError              **error);

/**
 * clawt_task_manager_list_live_page:
 * @self: a #ClawtTaskManager
 * @query: (nullable): what to narrow to
 * @include_finished: whether to include tasks that have ended
 *
 * The live list -- what clawt_task_manager_list() reads -- narrowed by
 * the same query as the history, newest first.  A @limit of 0 is all of
 * them here, not one page.
 *
 * Returns: (transfer full): the tasks themselves, not copies, and the
 *   cursor of what a @limit left out
 *
 * Since: 0.99.0
 */
ClawtTaskPage *clawt_task_manager_list_live_page(
    ClawtTaskManager     *self,
    const ClawtTaskQuery *query,
    gboolean              include_finished);

/**
 * clawt_task_manager_record:
 * @self: a #ClawtTaskManager
 * @task_id: which task
 * @what: what happened, for its history
 *
 * Saves the task and adds @what to its journal, without a state change
 * and so without `task-changed` -- for something done to a task's
 * surroundings, such as its checkout being removed (since 0.39.0).
 *
 * Returns: %TRUE if there is such a task
 */
gboolean clawt_task_manager_record(ClawtTaskManager *self,
                                   const gchar      *task_id,
                                   const gchar      *what);

/**
 * clawt_task_manager_journal:
 * @self: a #ClawtTaskManager
 * @task_id: which task
 * @error: (out) (optional): return location for a #GError
 *
 * The task's history from the store (clawt_task_store_journal()).
 *
 * Returns: (transfer full) (nullable): an array node, or %NULL on error or
 *   without a store
 */
JsonNode *clawt_task_manager_journal(ClawtTaskManager  *self,
                                     const gchar       *task_id,
                                     GError           **error);

/**
 * clawt_task_manager_assign:
 * @self: a #ClawtTaskManager
 * @task_id: an unassigned task
 * @assignee: who gets it
 * @who: (nullable): who assigned it, for the journal
 * @error: (out) (optional): return location for a #GError
 *
 * Takes a task off the backlog: gives it @assignee and makes it
 * `pending`.  Delivering the work is the caller's -- the daemon sends it
 * as the operator's.  Only an `unassigned` task is assigned this way; one
 * somebody already has moves with a handoff.
 *
 * Returns: %TRUE when assigned
 */
gboolean clawt_task_manager_assign(ClawtTaskManager  *self,
                                   const gchar       *task_id,
                                   const gchar       *assignee,
                                   const gchar       *who,
                                   GError           **error);

/**
 * clawt_task_manager_add_note:
 * @self: a #ClawtTaskManager
 * @task_id: which task
 * @author: (nullable): who wrote it, `user` for the operator
 * @kind: a CLAWT_TASK_NOTE_* spelling
 * @body: the text, not empty
 * @error: (out) (optional): return location for a #GError
 *
 * Adds a note to the task's thread (clawt_task_store_add_note()).  The
 * manager adds the progress and result notes itself as they happen;
 * this is for everything else, a comment above all.  Emits nothing: a
 * note changes no state, and ::task-changed is what settle notices and
 * incidents hang off.
 *
 * Returns: the note's id, or 0 on error (no such task, empty text, or no
 *   store)
 */
gint64 clawt_task_manager_add_note(ClawtTaskManager  *self,
                                   const gchar       *task_id,
                                   const gchar       *author,
                                   const gchar       *kind,
                                   const gchar       *body,
                                   GError           **error);

/**
 * clawt_task_manager_notes:
 * @self: a #ClawtTaskManager
 * @task_id: which task
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (nullable): the notes, as
 *   clawt_task_store_notes() gives them, or %NULL without a store
 */
JsonNode *clawt_task_manager_notes(ClawtTaskManager  *self,
                                   const gchar       *task_id,
                                   GError           **error);

/**
 * ClawtTaskReviewOutcome:
 * @CLAWT_TASK_REVIEW_REFUSED: no verdict was recorded; see the error
 * @CLAWT_TASK_REVIEW_ACCEPTED: the task is completed
 * @CLAWT_TASK_REVIEW_CHANGES: the task is back with its assignee
 * @CLAWT_TASK_REVIEW_ESCALATED: changes were asked for once too often;
 *   the task stays in review, now with the operator
 *
 * What a review verdict did (since 0.38.0).
 */
typedef enum {
    CLAWT_TASK_REVIEW_REFUSED = 0,
    CLAWT_TASK_REVIEW_ACCEPTED,
    CLAWT_TASK_REVIEW_CHANGES,
    CLAWT_TASK_REVIEW_ESCALATED
} ClawtTaskReviewOutcome;

/**
 * clawt_task_manager_close_stalled:
 * @self: a #ClawtTaskManager
 * @task_id: a stalled task
 * @who: its delegator, its reviewer, or `user`; never its assignee
 * @result: (nullable): what the work came to.  Required unless the task
 *   already has a result
 * @error: (out) (optional): return location for a #GError
 *
 * Completes a task a limit had stopped, because the work was done all the
 * same: its assignee had finished it, or somebody else did.  Retrying it
 * would run finished work again, and cancelling it records that it was not
 * wanted.  @who is recorded as its reviewer.
 *
 * Returns: %TRUE when it was completed
 */
gboolean clawt_task_manager_close_stalled(ClawtTaskManager  *self,
                                          const gchar       *task_id,
                                          const gchar       *who,
                                          const gchar       *result,
                                          GError           **error);

/**
 * clawt_task_manager_review:
 * @self: a #ClawtTaskManager
 * @task_id: a task in review, or a stalled one to accept
 * @who: the reviewer, or `user`.  The operator may decide work that is
 *   not theirs.  The assignee never may, including when the assignee
 *   is the operator.
 * @accept: %TRUE to accept the result, %FALSE to ask for changes
 * @notes: (nullable): what to change (required when asking for changes)
 * @max_rounds: how many times changes may be asked for before the
 *   operator decides; 0 for no limit
 * @error: (out) (optional): return location for a #GError
 *
 * Records a verdict on a result in review.  Accepting completes the task.
 * Asking for changes sends it back to its assignee as `pending` with the
 * notes in its thread; the @max_rounds'th time hands the decision to the
 * operator instead.  Handing the notes to the assignee is the caller's.
 *
 * Accepting a stalled task is clawt_task_manager_close_stalled() with
 * @notes as its result; changes cannot be asked for on one.
 *
 * Returns: what happened
 */
ClawtTaskReviewOutcome clawt_task_manager_review(ClawtTaskManager  *self,
                                                 const gchar       *task_id,
                                                 const gchar       *who,
                                                 gboolean           accept,
                                                 const gchar       *notes,
                                                 guint              max_rounds,
                                                 GError           **error);

/**
 * clawt_task_manager_link:
 * @self: a #ClawtTaskManager
 * @task_id: the task that is to wait
 * @blocker_id: the task it waits for
 * @error: (out) (optional): return location for a #GError
 *
 * Makes @task_id wait for @blocker_id to complete.  Refused for a task
 * that has ended, for a task waiting for itself, and for a link that
 * would close a cycle -- each with the reason.  Linking does not change
 * the task's state: the caller decides whether it is held now
 * (clawt_task_manager_block()).  Emits ::blockers-changed.  Needs a
 * store.
 *
 * Returns: %TRUE when linked
 */
gboolean clawt_task_manager_link(ClawtTaskManager  *self,
                                 const gchar       *task_id,
                                 const gchar       *blocker_id,
                                 GError           **error);

/**
 * clawt_task_manager_unlink:
 * @self: a #ClawtTaskManager
 * @task_id: the task that waited
 * @blocker_id: the task it no longer waits for
 * @error: (out) (optional): return location for a #GError
 *
 * Emits ::blockers-changed, which is what lets a held task go once the
 * last thing it waited for is taken away.  Needs a store.
 *
 * Returns: %TRUE when there is no longer such a link
 */
gboolean clawt_task_manager_unlink(ClawtTaskManager  *self,
                                   const gchar       *task_id,
                                   const gchar       *blocker_id,
                                   GError           **error);

/**
 * clawt_task_manager_blockers:
 * @self: a #ClawtTaskManager
 * @task_id: a task
 *
 * Returns: (transfer full) (element-type utf8): every task @task_id
 *   waits for, finished or not; empty without a store
 */
GPtrArray *clawt_task_manager_blockers(ClawtTaskManager *self,
                                       const gchar      *task_id);

/**
 * clawt_task_manager_dependents:
 * @self: a #ClawtTaskManager
 * @task_id: a task
 *
 * Returns: (transfer full) (element-type utf8): every task waiting for
 *   @task_id; empty without a store
 */
GPtrArray *clawt_task_manager_dependents(ClawtTaskManager *self,
                                         const gchar      *task_id);

/**
 * clawt_task_manager_waiting_on:
 * @self: a #ClawtTaskManager
 * @task_id: a task
 *
 * The blockers that still hold @task_id: every one that has not
 * completed.  A blocker that failed or was cancelled still holds it --
 * its work was meant to come first -- and one pruned long ago holds
 * nothing.
 *
 * Returns: (transfer full) (element-type utf8): their ids, empty when
 *   the task may go
 */
GPtrArray *clawt_task_manager_waiting_on(ClawtTaskManager *self,
                                         const gchar      *task_id);

/**
 * clawt_task_manager_block:
 * @self: a #ClawtTaskManager
 * @task_id: a pending or unassigned task
 *
 * Holds the task as %CLAWT_TASK_BLOCKED until its blockers complete.
 *
 * Returns: %TRUE when it is now blocked
 */
gboolean clawt_task_manager_block(ClawtTaskManager *self,
                                  const gchar      *task_id);

/**
 * clawt_task_manager_wait_on:
 * @self: a #ClawtTaskManager
 * @task_id: a task its assignee has
 * @waiting_on: who or what it waits on: an agent id, `operator`, or
 *   `external:NAME`
 * @question: (nullable): one line for them
 * @note_text: (nullable): the progress note, as
 *   clawt_task_manager_note_progress() takes it
 * @depth: how far the question has already travelled.  One past the
 *   caller's turn -- the same figure clawtilla_message_agent stamps --
 *   or 0 when the wait asks nobody in this fleet.  Passed through to
 *   ::task-waiting so the message is sent at that depth.
 * @error: return location for a #GError, or %NULL
 *
 * Its assignee cannot go on until somebody else does something.  The
 * task goes to `blocked` with the reason, and stays its assignee's: no
 * turn end completes it and no turn timeout is about it, but the
 * assignee may still report on it or finish it, which ends the wait.  The
 * reason is noted on the task (so a mirrored ticket shows it), and
 * ::task-waiting is emitted when who or what is asked changes.
 *
 * When a ::task-waiting handler could not ask the party, the wait is
 * undone -- the task stays running, or keeps the wait it already had --
 * a note says why, and this fails with %CLAWT_ERROR_FAILED.  A task is
 * never blocked on a question that was not sent.
 *
 * Returns: %TRUE when the task is now blocked on @waiting_on
 */
gboolean clawt_task_manager_wait_on(ClawtTaskManager *self,
                                    const gchar      *task_id,
                                    const gchar      *waiting_on,
                                    const gchar      *question,
                                    const gchar      *note_text,
                                    gint              depth,
                                    GError          **error);

/**
 * clawt_task_manager_resume:
 * @self: a #ClawtTaskManager
 * @task_id: (nullable): one task, or %NULL for any
 * @waiting_on: (nullable): only tasks waiting on this party
 * @by: (nullable): who says the wait is over, for the record
 *
 * Gives waiting tasks back to their assignees, running, and emits
 * ::task-resumed for each.  With @task_id, that task; with @waiting_on,
 * every task waiting on it -- `external:venture` coming back releases
 * every part that waited on it.
 *
 * Returns: how many were resumed
 */
guint clawt_task_manager_resume(ClawtTaskManager *self,
                                const gchar      *task_id,
                                const gchar      *waiting_on,
                                const gchar      *by);

/**
 * clawt_task_manager_unblock:
 * @self: a #ClawtTaskManager
 * @task_id: a blocked task
 *
 * Lets a blocked task go: to `pending` when it has an assignee, back to
 * the backlog when it does not.  Handing the work over is the caller's
 * (the held delivery, clawt_task_manager_take_delivery()).
 *
 * Returns: %TRUE when it was blocked and is not now
 */
gboolean clawt_task_manager_unblock(ClawtTaskManager *self,
                                    const gchar      *task_id);

/**
 * clawt_task_manager_hold_delivery:
 * @self: a #ClawtTaskManager
 * @task_id: a blocked task
 * @delivery: what the daemon needs to hand it over later
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE when kept (clawt_task_store_hold_delivery())
 */
gboolean clawt_task_manager_hold_delivery(ClawtTaskManager  *self,
                                          const gchar       *task_id,
                                          JsonNode          *delivery,
                                          GError           **error);

/**
 * clawt_task_manager_take_delivery:
 * @self: a #ClawtTaskManager
 * @task_id: a blocked task
 *
 * Returns: (transfer full) (nullable): the held delivery, removed as it
 *   is taken (clawt_task_store_take_delivery())
 */
JsonNode *clawt_task_manager_take_delivery(ClawtTaskManager *self,
                                           const gchar      *task_id);

/**
 * clawt_task_manager_has_in_memory:
 * @self: a #ClawtTaskManager
 * @task_id: (nullable): a task id
 *
 * Whether clawt_task_manager_get() can answer for @task_id now: it is
 * live, or was read back.  clawt_task_manager_get() reads nothing from
 * the store (VENTURE #242): an older task is fetched first.
 *
 * Returns: %TRUE when in memory
 */
gboolean clawt_task_manager_has_in_memory(ClawtTaskManager *self,
                                          const gchar      *task_id);

/**
 * clawt_task_manager_needs_fetch:
 * @self: a #ClawtTaskManager
 * @task_ids: (array zero-terminated=1) (nullable): task ids
 * @with_notes: whether their notes are wanted too
 *
 * Returns: %TRUE when any of them (or their notes) is not in memory and
 *   there is a store to read it from
 */
gboolean clawt_task_manager_needs_fetch(ClawtTaskManager    *self,
                                        const gchar * const *task_ids,
                                        gboolean             with_notes);

/**
 * clawt_task_manager_fetch_async: (skip)
 * @self: a #ClawtTaskManager
 * @task_ids: (array zero-terminated=1) (nullable): task ids
 * @with_notes: read their notes too, for clawt_task_manager_notes()
 * @cancellable: (nullable): a #GCancellable
 * @callback: called once all are read
 * @user_data: data for @callback
 *
 * Reads back, on the store's thread, every one of @task_ids not in
 * memory, into the cold set that clawt_task_manager_get() answers from.
 * An id with no row is simply not there afterwards.
 */
void clawt_task_manager_fetch_async(ClawtTaskManager    *self,
                                    const gchar * const *task_ids,
                                    gboolean             with_notes,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data);

/**
 * clawt_task_manager_fetch_finish: (skip)
 * @self: a #ClawtTaskManager
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: %TRUE
 */
gboolean clawt_task_manager_fetch_finish(ClawtTaskManager  *self,
                                         GAsyncResult      *result,
                                         GError           **error);

/**
 * clawt_task_manager_fetch:
 * @self: a #ClawtTaskManager
 * @task_ids: (array zero-terminated=1) (nullable): task ids
 * @with_notes: read their notes too
 *
 * clawt_task_manager_fetch_async(), waiting: for in-process callers and
 * tests with no loop to come back on, never a running daemon's loop.
 */
void clawt_task_manager_fetch(ClawtTaskManager    *self,
                              const gchar * const *task_ids,
                              gboolean             with_notes);

/**
 * clawt_task_manager_list_history_async: (skip)
 * @self: a #ClawtTaskManager
 * @query: (nullable): the page wanted
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the page
 * @user_data: data for @callback
 */
void clawt_task_manager_list_history_async(ClawtTaskManager     *self,
                                           const ClawtTaskQuery *query,
                                           GCancellable         *cancellable,
                                           GAsyncReadyCallback   callback,
                                           gpointer              user_data);

/**
 * clawt_task_manager_list_history_finish: (skip)
 * @self: a #ClawtTaskManager
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full) (element-type ClawtTask): the page
 */
GPtrArray *clawt_task_manager_list_history_finish(ClawtTaskManager  *self,
                                                  GAsyncResult      *result,
                                                  GError           **error);

/**
 * clawt_task_manager_journal_async: (skip)
 * @self: a #ClawtTaskManager
 * @task_id: the task
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the journal
 * @user_data: data for @callback
 *
 */
void clawt_task_manager_journal_async(ClawtTaskManager    *self,
                                      const gchar         *task_id,
                                      GCancellable        *cancellable,
                                      GAsyncReadyCallback  callback,
                                      gpointer             user_data);

/**
 * clawt_task_manager_notes_async: (skip)
 * @self: a #ClawtTaskManager
 * @task_id: the task
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the notes
 * @user_data: data for @callback
 *
 */
void clawt_task_manager_notes_async(ClawtTaskManager    *self,
                                    const gchar         *task_id,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data);

/**
 * clawt_task_manager_journal_finish: (skip)
 * @self: a #ClawtTaskManager
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full): the journal, an array
 */
JsonNode *clawt_task_manager_journal_finish(ClawtTaskManager  *self,
                                            GAsyncResult      *result,
                                            GError           **error);

/**
 * clawt_task_manager_notes_finish: (skip)
 * @self: a #ClawtTaskManager
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * Returns: (transfer full): the notes, an array
 */
JsonNode *clawt_task_manager_notes_finish(ClawtTaskManager  *self,
                                          GAsyncResult      *result,
                                          GError           **error);

/**
 * clawt_task_query_key:
 * @query: (nullable): a page of task history
 *
 * Returns: (transfer full): a string naming @query, so a page read ahead
 *   can be found again by the handler asking the same question
 */
gchar *clawt_task_query_key(const ClawtTaskQuery *query);

/**
 * clawt_task_manager_set_read_ahead: (skip)
 * @self: a #ClawtTaskManager
 * @journals: (nullable) (transfer none): task id -> journal (#JsonNode)
 * @pages: (nullable) (transfer none): clawt_task_query_key() ->
 *   #ClawtTaskPage
 *
 * What the daemon read on the store's thread for the request it is about
 * to answer (VENTURE #242): clawt_task_manager_journal() and
 * clawt_task_manager_list_history() answer from these rather than read.
 * Borrowed, for one dispatch: the daemon clears them with %NULL after.
 */
void clawt_task_manager_set_read_ahead(ClawtTaskManager *self,
                                       GHashTable       *journals,
                                       GHashTable       *pages);

G_END_DECLS
