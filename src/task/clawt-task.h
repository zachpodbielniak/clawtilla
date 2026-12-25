/*
 * clawt-task.h - A unit of delegated work
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What makes chief-of-staff orchestration observable rather than an
 * unbounded chat cascade: delegation creates a task, which can be listed,
 * followed and cancelled.
 *
 * A task does *not* get a libreclaw session of its own, though this said
 * so for a long time and clawt_task_new() still builds a session key
 * nothing reads.  lc_router_resolve_session_key() keys on channel, room
 * and sender and excludes the thread on purpose -- there a thread anchors
 * a reply rather than dividing a conversation -- so a task lands in the
 * sender's session and inherits whatever context is already in it.
 *
 * Isolating a job therefore means routing it into a room of its own,
 * which is what `routines.isolate` does.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"
#include "clawt-types.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_TASK (clawt_task_get_type())

GType clawt_task_get_type(void) G_GNUC_CONST;

/**
 * clawt_task_new:
 * @origin_agent: who delegated it
 * @assignee: who is to do it
 * @prompt: what they are to do
 *
 * Creates a task in the ~pending~ state.  Ordinary code goes through
 * clawt_task_manager_create(), which also enforces the depth limit and
 * records the parent.
 *
 * Returns: (transfer full): a new #ClawtTask
 */
ClawtTask *clawt_task_new(const gchar *origin_agent,
                          const gchar *assignee,
                          const gchar *prompt);

/**
 * clawt_task_copy:
 * @self: a #ClawtTask
 *
 * Returns: (transfer full): a copy
 */
ClawtTask *clawt_task_copy(ClawtTask *self);
void       clawt_task_free(ClawtTask *self);

/**
 * clawt_task_get_id:
 * @self: a #ClawtTask
 *
 * The accessors below are plain reads of what clawt_task_new() and the
 * setters put there.  Documented as a group because a line each saying
 * "returns the assignee" would be noise; the fields themselves are
 * described on #ClawtTask.
 *
 * Every string getter is (transfer none) and may be %NULL for the
 * optional fields -- room, parent, reason, result and session key are
 * all absent until something sets them.
 *
 * Returns: (transfer none): the task's identifier
 */
const gchar   *clawt_task_get_id(ClawtTask *self);
const gchar   *clawt_task_get_origin(ClawtTask *self);
const gchar   *clawt_task_get_assignee(ClawtTask *self);
const gchar   *clawt_task_get_prompt(ClawtTask *self);
const gchar   *clawt_task_get_result(ClawtTask *self);
const gchar   *clawt_task_get_room(ClawtTask *self);
const gchar   *clawt_task_get_parent_id(ClawtTask *self);
const gchar   *clawt_task_get_reason(ClawtTask *self);

/**
 * clawt_task_get_model:
 * @self: a #ClawtTask
 *
 * The model the delegator asked the work to run on, for the assignee's
 * turn that receives it (`clawtilla_delegate`'s `model`, a routine's
 * `model`).  That turn only: the assignee's later turns -- its follow-ups
 * on the same task included -- are on its own model.
 *
 * Returns: (transfer none) (nullable): the model, or %NULL for the
 *   assignee's own
 */
const gchar   *clawt_task_get_model(ClawtTask *self);
const gchar   *clawt_task_get_session_key(ClawtTask *self);

/**
 * clawt_task_get_thread_room:
 * @self: a #ClawtTask
 *
 * The room the work runs in when it was delegated with `thread: new`:
 * `task:<id>`, a room and so a libreclaw session of its own, with the
 * delegator and the assignee as its members.  The delegator and every
 * client follow the work there.  Not where the settle notice goes --
 * that is clawt_task_get_room(), the conversation that delegated.
 *
 * Returns: (transfer none) (nullable): the room, or %NULL for work
 *   delivered into the room the two already share
 */
const gchar   *clawt_task_get_thread_room(ClawtTask *self);

/**
 * clawt_task_set_thread_room:
 * @self: a #ClawtTask
 * @room: (nullable): the task's own room, or %NULL
 *
 * Recorded by clawtilla_delegate when it made the room.
 */
void           clawt_task_set_thread_room(ClawtTask *self, const gchar *room);

/**
 * clawt_task_get_request_message:
 * @self: a #ClawtTask
 *
 * The id of the room message that asked for this work: the message that
 * started the delegator's turn when it called clawtilla_delegate, or the
 * operator's own message for a task made from a client.  Its room is
 * clawt_task_get_room().  `clawtilla why` reads it to say who asked and
 * in what words.
 *
 * Returns: (transfer none) (nullable): the message id, or %NULL when the
 *   turn was started by nothing the daemon delivered (a routine, a
 *   trigger, a channel of the agent's own)
 *
 * Since: 0.82.0
 */
const gchar   *clawt_task_get_request_message(ClawtTask *self);

/**
 * clawt_task_set_request_message:
 * @self: a #ClawtTask
 * @message_id: (nullable): the message's id, or %NULL
 *
 * Recorded where the task is made.  Stored through clawt_task_to_json()
 * like every other field.
 *
 * Since: 0.82.0
 */
void           clawt_task_set_request_message(ClawtTask   *self,
                                              const gchar *message_id);

/**
 * clawt_task_get_remote_peer:
 * @self: a #ClawtTask
 *
 * The linked fleet at the other end of a task that crosses fleets
 * (0.69.0).  On the delegating side the task is a *proxy*: its assignee
 * is `AGENT@ALIAS` and its state follows the real task there.  On the
 * doing side it is a real task whose origin is `fleet:ALIAS:AGENT`.
 *
 * Returns: (transfer none) (nullable): the alias, or %NULL
 */
const gchar   *clawt_task_get_remote_peer(ClawtTask *self);

/**
 * clawt_task_get_remote_task:
 * @self: a #ClawtTask
 *
 * The id the wire knows the work by: always the delegating side's proxy
 * id, on both sides, so a cancel or a state change needs no second
 * mapping.
 *
 * Returns: (transfer none) (nullable): the id, or %NULL
 */
const gchar   *clawt_task_get_remote_task(ClawtTask *self);

/**
 * clawt_task_set_remote:
 * @self: a #ClawtTask
 * @peer: (nullable): the linked fleet
 * @task_id: (nullable): the proxy id on the wire
 */
void           clawt_task_set_remote(ClawtTask *self, const gchar *peer, const gchar *task_id);

/**
 * clawt_task_get_consult:
 * @self: a #ClawtTask
 *
 * Whether the task was delegated with `mode: consult`: the assignee's
 * turn on it is offered no tool that acts, and its answer is the
 * result.
 *
 * Returns: %TRUE for a consultation
 */
gboolean       clawt_task_get_consult(ClawtTask *self);

/**
 * clawt_task_set_consult:
 * @self: a #ClawtTask
 * @consult: %TRUE for a consultation
 *
 * Recorded by clawtilla_delegate before the work is delivered, which
 * is when the daemon reads it to mark the assignment.
 */
void           clawt_task_set_consult(ClawtTask *self, gboolean consult);
const gchar   *clawt_task_get_progress_note(ClawtTask *self);

/**
 * clawt_task_get_waiting_on:
 * @self: a #ClawtTask
 *
 * Who or what a blocked task waits on, as its assignee said with
 * clawtilla_task_progress: an agent id, `operator`, or `external:NAME`
 * for a service.  %NULL for a task that waits on nothing, or only on the
 * tasks it was delegated `after`.
 *
 * Returns: (nullable): the party
 */
const gchar   *clawt_task_get_waiting_on(ClawtTask *self);

/**
 * clawt_task_get_question:
 * @self: a #ClawtTask
 *
 * Returns: (nullable): the one line its assignee asked whoever it waits on
 */
const gchar   *clawt_task_get_question(ClawtTask *self);

/**
 * clawt_task_get_asked_by:
 * @self: a #ClawtTask
 *
 * Who asked whoever a blocked task waits on.  Its assignee, unless the
 * task was handed on while it waited: the answer still comes to the agent
 * that asked.
 *
 * Returns: (transfer none) (nullable): the agent that asked
 *
 * Since: 0.104.0
 */
const gchar   *clawt_task_get_asked_by(ClawtTask *self);

/**
 * clawt_task_set_asked_by:
 * @self: a #ClawtTask
 * @value: (nullable): the agent that asked, or %NULL for the assignee
 *
 * clawt_task_transfer_owner() keeps this as the task moves;
 * #ClawtTaskManager clears it with each new wait.
 *
 * Since: 0.104.0
 */
void           clawt_task_set_asked_by(ClawtTask *self, const gchar *value);

/**
 * clawt_task_get_cancelled_by:
 * @self: a #ClawtTask
 *
 * Who cancelled it, or %NULL for a task that ended some other way.
 * Recorded so the settle notice knows when to stay quiet: telling a
 * delegator that the task it just cancelled is cancelled costs a model
 * turn to read a fact it already knows, while a cancellation by the
 * operator or a cascade from above is exactly what it is waiting to
 * hear.
 *
 * Returns: (transfer none) (nullable): the canceller
 */
const gchar   *clawt_task_get_cancelled_by(ClawtTask *self);

/**
 * clawt_task_set_cancelled_by:
 * @self: a #ClawtTask
 * @value: (nullable): who cancelled it
 *
 * Set by clawt_task_manager_cancel() before the state changes, so a
 * ::task-changed handler reading the task sees it on the one emission
 * that says the task ended.
 */
void           clawt_task_set_cancelled_by(ClawtTask *self,
                                           const gchar *value);
/**
 * clawt_task_get_retried_by:
 * @self: a #ClawtTask
 *
 * Who last sent it round again with clawtilla_task_retry or a client's
 * Retry -- an agent id, or "user" for the operator.  Kept on the task as
 * well as on the incident, because a listing of tasks is where somebody
 * asks why one is running again.
 *
 * Returns: (transfer none) (nullable): the retrier
 */
const gchar   *clawt_task_get_retried_by(ClawtTask *self);

/**
 * clawt_task_get_stopped_by:
 * @self: a #ClawtTask
 *
 * Who stalled it: "clawtilla" when one of its own limits did, or
 * "fleet:ALIAS" when the fleet doing the work reported it.  Recorded
 * when the task is stalled, so a reader never has to guess the author
 * from the reason's text -- a stop by the loop guard used to be shown as
 * the delegator's reason (VENTURE #918).  Cleared when it is reopened.
 *
 * Returns: (transfer none) (nullable): who, or %NULL for a task nobody
 *   stopped, or one stalled before this was recorded
 */
const gchar   *clawt_task_get_stopped_by(ClawtTask *self);

/**
 * clawt_task_set_stopped_by:
 * @self: a #ClawtTask
 * @value: (nullable): who stalled it
 *
 * Set by clawt_task_manager_stall_by() before the state changes.
 */
void           clawt_task_set_stopped_by(ClawtTask *self,
                                         const gchar *value);

/**
 * clawt_task_get_stalled_room:
 * @self: a #ClawtTask
 *
 * The exchange whose ending stalled this task.  Set only when the loop
 * guard ended the room the task runs in, and what lets a person who
 * reopens that room get its tasks back without a retry each.  Cleared
 * when the task is reopened, so one reopening resumes it once.
 *
 * Returns: (transfer none) (nullable): a room id, or %NULL
 */
const gchar   *clawt_task_get_stalled_room(ClawtTask *self);

/**
 * clawt_task_set_stalled_room:
 * @self: a #ClawtTask
 * @value: (nullable): the room id
 *
 * Set by clawt_task_manager_stall_by() before the state changes.
 */
void           clawt_task_set_stalled_room(ClawtTask *self,
                                           const gchar *value);

/**
 * clawt_task_get_unasked:
 * @self: a #ClawtTask
 *
 * The last question its assignee tried to ask with `waiting_on` that was
 * refused, as "PARTY: question".  Kept until a question does go out or
 * the delegator has been told about it: an assignee that then blocks on
 * something outside the fleet is waiting on a question nobody heard.
 *
 * Returns: (transfer none) (nullable): the question, or %NULL
 */
const gchar   *clawt_task_get_unasked(ClawtTask *self);

/**
 * clawt_task_set_unasked:
 * @self: a #ClawtTask
 * @value: (nullable): "PARTY: question"
 */
void           clawt_task_set_unasked(ClawtTask *self, const gchar *value);

/**
 * clawt_task_get_retries:
 * @self: a #ClawtTask
 *
 * Returns: how many times it has been retried
 */
guint          clawt_task_get_retries(ClawtTask *self);

/**
 * clawt_task_get_retried_after_restart:
 * @self: a #ClawtTask
 *
 * Whether the daemon has already re-queued this task once because a
 * restart left it with nothing carrying it on (VENTURE #230).  A task
 * with this set that a restart cuts again is failed rather than retried
 * a second time.  Written to the store and to task.status and
 * task.result as `retried_after_restart`.
 *
 * Returns: %TRUE once it has been
 */
gboolean       clawt_task_get_retried_after_restart(ClawtTask *self);

/**
 * clawt_task_set_retried_after_restart:
 * @self: a #ClawtTask
 * @retried: whether it has been
 *
 * See clawt_task_get_retried_after_restart().
 */
void           clawt_task_set_retried_after_restart(ClawtTask *self,
                                                    gboolean   retried);

/**
 * clawt_task_reopen:
 * @self: a #ClawtTask
 * @who: who is retrying it
 *
 * Puts a failed or stalled task back to `pending` for another attempt:
 * clears the result, the reason, the finish time and both completion
 * flags, and records @who.  The state check is
 * clawt_task_manager_retry()'s, which is what callers use.
 */
void           clawt_task_reopen(ClawtTask *self, const gchar *who);
ClawtTaskState clawt_task_get_state(ClawtTask *self);
gint           clawt_task_get_depth(ClawtTask *self);
gint64         clawt_task_get_created_at(ClawtTask *self);
gint64         clawt_task_get_finished_at(ClawtTask *self);

/**
 * clawt_task_set_finished_at:
 * @self: a #ClawtTask
 * @at: when it finished, in seconds since the epoch
 *
 * Moves the finish time of a task that has finished; a no-op on one that
 * has not, whose finish time clawt_task_set_state() owns.  For a task
 * read back from somewhere else, and for the tests of rules that count
 * from it -- the amendment window (VENTURE #194) -- which cannot wait an
 * hour.  Since 0.83.0.
 */
void           clawt_task_set_finished_at(ClawtTask *self, gint64 at);

/**
 * clawt_task_get_started_at:
 * @self: a #ClawtTask
 *
 * When the task first went to `running`, as a Unix time.  Stamped once:
 * a retry is a second attempt at the same task, not a new start.
 *
 * Returns: the time, or 0 when it has never run
 */
gint64         clawt_task_get_started_at(ClawtTask *self);

/**
 * clawt_task_get_title:
 * @self: a #ClawtTask
 *
 * What the task is called in a list: the title it was given, or the
 * first line of its prompt that says anything, cut on a character
 * boundary (clawt_task_title_from_prompt()).
 *
 * Returns: (transfer none): the title, never %NULL
 */
const gchar   *clawt_task_get_title(ClawtTask *self);

/**
 * clawt_task_set_title:
 * @self: a #ClawtTask
 * @title: (nullable): the title, or %NULL / empty to derive one again
 *
 * Gives the task a title of its own.  Cut to the same length as a
 * derived one.
 */
void           clawt_task_set_title(ClawtTask *self, const gchar *title);

/**
 * clawt_task_title_from_prompt:
 * @prompt: (nullable): what the task asks for
 *
 * The title a task without one is shown with: the first line of @prompt
 * that is not blank, with leading markdown markers (`#`, `*`, `-`, `>`)
 * and surrounding space removed, cut to 120 bytes on a character
 * boundary.
 *
 * Returns: (transfer full): the title, empty when @prompt says nothing
 */
gchar         *clawt_task_title_from_prompt(const gchar *prompt);

/**
 * clawt_task_assignment_guidance:
 * @task_id: the task being delivered
 *
 * The paragraph appended to a delivered assignment -- delegation and
 * handoff alike -- telling the assignee how this ends: finishing the
 * turn is finishing the work, the delegator is notified by clawtilla
 * itself, progress goes through clawtilla_task_progress, and status
 * messages are not to be sent.  One spelling, because the contract in
 * two texts drifts into two contracts; and it names the tools, because
 * "report when done" has already been satisfied by an assignee ending
 * its turn into a void.
 *
 * Returns: (transfer full): the guidance, starting with a blank line
 */
gchar *clawt_task_assignment_guidance(const gchar *task_id);

/**
 * clawt_task_get_owner_history:
 * @self: a #ClawtTask
 *
 * Everyone who has owned this task, oldest first.
 *
 * The first entry is whoever it was created for and the last is
 * clawt_task_get_assignee(), so the two can never disagree -- there is
 * one place an owner changes and it appends here as it goes.
 *
 * A task nobody has handed on has one entry rather than none, because
 * "never moved" and "no history recorded" are different facts and a
 * reader who cannot tell them apart goes looking for a lost record.
 *
 * Returns: (transfer none) (element-type utf8): the owners, in order
 */
GPtrArray *clawt_task_get_owner_history(ClawtTask *self);

/**
 * clawt_task_has_left:
 * @self: a #ClawtTask
 * @agent_id: (nullable): an agent
 *
 * Whether the task was @agent_id's once and is somebody else's now, so
 * what is still on its way to @agent_id as work on it is not @agent_id's
 * to do.
 *
 * Returns: %TRUE when it was handed on from @agent_id
 *
 * Since: 0.106.0
 */
gboolean clawt_task_has_left(ClawtTask *self, const gchar *agent_id);

/**
 * clawt_task_get_owner_round:
 * @self: a #ClawtTask
 *
 * How many times the task has been given to somebody: 1 for whoever it
 * was created for, one more at every handoff.  A brief is marked with it
 * (clawt_message_set_brief()), so one from before a handoff is known for
 * what it is even when the task has come back to the same agent.
 *
 * Returns: the round, at least 1
 *
 * Since: 0.106.0
 */
guint clawt_task_get_owner_round(ClawtTask *self);

/**
 * clawt_task_transfer_owner:
 * @self: a #ClawtTask
 * @new_owner: who owns it now
 *
 * Moves ownership and records the move.
 *
 * There is deliberately no plain set_assignee(): an assignee changed
 * without an entry in the history is a task whose past cannot be
 * reconstructed, and the one caller that forgot would be the one whose
 * work went missing.  Handing it the current owner is a no-op rather
 * than a repeated entry.
 *
 * Returns: %TRUE if the owner changed
 */
gboolean clawt_task_transfer_owner(ClawtTask *self, const gchar *new_owner);

/**
 * clawt_task_rename_agent:
 * @self: a #ClawtTask
 * @from: an agent's id now
 * @to: the id it is to have
 *
 * Renames agent @from to @to wherever @self names it: who asked for it,
 * who has it, who reviews it, who it waits on, who cancelled or retried
 * it, every entry of its owner history, and the rooms it lives in
 * (clawt_room_id_rename_agent()).  The same agent under a new id, so the
 * history says the new id throughout rather than recording a move that
 * never happened.  Not saved: the caller saves.
 *
 * Returns: %TRUE if anything changed
 *
 * Since: 0.92.0
 */
gboolean clawt_task_rename_agent(ClawtTask   *self,
                                 const gchar *from,
                                 const gchar *to);

/**
 * clawt_task_move_workspace:
 * @self: a #ClawtTask
 * @from: a workspace's directory before it moved
 * @to: its directory now
 *
 * When @self has its checkout below @from, records it below @to.  Not
 * saved: the caller saves.
 *
 * Returns: %TRUE if anything changed
 *
 * Since: 0.104.0
 */
gboolean clawt_task_move_workspace(ClawtTask   *self,
                                   const gchar *from,
                                   const gchar *to);

/**
 * clawt_task_set_room:
 * @self: a #ClawtTask
 * @room: (nullable): the room the delegating turn was running in
 *
 * Which conversation this task came out of.  clawtilla_delegate sets
 * it from the calling turn's room, and the settle notice returns
 * there: "You will be notified here" is a promise about a
 * conversation, and for an agent whose sessions are partitioned per
 * room, delivering the notice anywhere else wakes a context that
 * never heard the delegation.  The field sat here unset and unread
 * for its whole life while the notice went to the room the *assignee*
 * shares -- a decision whose recorded reason ("so the delegator's
 * session has the conversation behind it") described room-keyed
 * sessions the router does not run.
 *
 * %NULL when the delegating turn had no room on it (a tool call with
 * no turn_room); the notice then falls back to the delegator-assignee
 * room.
 *
 * The setters below all take %NULL to clear the field.  They exist for
 * the manager and for reading a task back off the wire; ordinary code
 * goes through #ClawtTaskManager, which enforces the state machine.
 */
void clawt_task_set_room(ClawtTask *self, const gchar *room);
void clawt_task_set_parent_id(ClawtTask *self, const gchar *parent_id);
void clawt_task_set_reason(ClawtTask *self, const gchar *reason);
void clawt_task_set_model(ClawtTask *self, const gchar *model);
void clawt_task_set_result(ClawtTask *self, const gchar *result);
void clawt_task_set_progress_note(ClawtTask *self, const gchar *note);
void clawt_task_set_waiting_on(ClawtTask *self, const gchar *waiting_on);
void clawt_task_set_question(ClawtTask *self, const gchar *question);
void clawt_task_set_state(ClawtTask *self, ClawtTaskState state);
void clawt_task_set_depth(ClawtTask *self, gint depth);

/**
 * clawt_task_hold_completion:
 * @self: a #ClawtTask
 *
 * Records that the assignee ended a turn with the work unfinished.
 *
 * The daemon completes a task from the message that ends its assignee's
 * turn, because an AI CLI has no other way of saying "done".  That is an
 * inference, and it is wrong for the assignee that does the sensible
 * thing: finish part of the job, hand the rest on, and report once at
 * the end rather than narrating.  Such a turn ends with a status note
 * and the task closed under it -- so the delegator stopped polling and
 * the real answer arrived against a task nothing was waiting on.  The
 * lifecycle rewarded chatter, which is the opposite of what the rest of
 * the guidance asks for.
 *
 * This is how an assignee declines that inference for one turn.
 * Ordinary code goes through clawt_task_manager_note_progress().
 */
void clawt_task_hold_completion(ClawtTask *self);

/**
 * clawt_task_take_completion_hold:
 * @self: a #ClawtTask
 *
 * Reads the hold and clears it, in one step.
 *
 * One-shot on purpose: a hold that outlived the turn it was set in would
 * mean the task could never finish by inference again, and the assignee
 * is the one that knows -- so it says so on each turn the work is still
 * running.  Taking and clearing together is what stops two readers from
 * both deciding they are the one that consumed it.
 *
 * Returns: %TRUE if a hold was set, in which case it is now cleared
 */
gboolean clawt_task_take_completion_hold(ClawtTask *self);

/**
 * clawt_task_release_completion_hold:
 * @self: a #ClawtTask
 * @when: when the work was done, in g_get_real_time() microseconds
 *
 * Drops the hold because the turn that armed it kept working afterwards.
 *
 * A hold says "my turn is over and the work is not".  An assignee that
 * notes progress partway through a turn and then carries on has said
 * nothing of the kind: the turn was not over, and what ends it is as
 * likely the result as anything.  Holding that ending left the report in
 * the room under a task that read running.  Work stamped before the hold
 * was armed does not release it -- the streamed steps and the progress
 * call reach the daemon by different paths, so a step from before the
 * note can arrive after it.
 *
 * Returns: %TRUE if a hold was armed and is now released
 */
gboolean clawt_task_release_completion_hold(ClawtTask *self, gint64 when);

/**
 * clawt_task_keep_open:
 * @self: a #ClawtTask
 *
 * Records that a turn of @self ended by spending its completion hold:
 * the assignee stopped with the work open, as clawtilla_task_progress
 * promises it may, and nothing of it is running.  Stored, so a restart
 * can tell this task from one nothing is carrying.
 */
void clawt_task_keep_open(ClawtTask *self);

/**
 * clawt_task_resume_kept_open:
 * @self: a #ClawtTask
 * @when: when the work was done, in g_get_real_time() microseconds
 *
 * Clears what clawt_task_keep_open() recorded, because a turn of @self
 * is doing work again.  Work stamped before the turn that kept it open
 * ended does not count: a step can reach the daemon after its turn's end.
 *
 * Returns: %TRUE if @self was kept open and no longer is
 */
gboolean clawt_task_resume_kept_open(ClawtTask *self, gint64 when);

/**
 * clawt_task_get_kept_open_at:
 * @self: a #ClawtTask
 *
 * Returns: when a turn last ended keeping @self open, in
 *   g_get_real_time() microseconds, or 0 if it was never kept open or a
 *   turn has worked on it since
 */
gint64 clawt_task_get_kept_open_at(ClawtTask *self);

/**
 * clawt_task_get_holds_completion:
 * @self: a #ClawtTask
 *
 * Whether the assignee said its turn is over and the work is not, and
 * that has not yet been spent by a turn ending.  Read, not taken: this
 * is clawt_task_take_completion_hold()'s question without its effect.
 *
 * Returns: %TRUE when a hold is armed
 */
gboolean clawt_task_get_holds_completion(ClawtTask *self);

/**
 * clawt_task_get_result_inferred:
 * @self: a #ClawtTask
 *
 * Whether the result was taken from the end of a turn rather than
 * reported through clawtilla_task_complete.
 *
 * "They said it was done" and "they stopped talking" are different
 * facts, and a delegator that cannot tell them apart either re-delegates
 * work that is finished or waits on work that is not.
 *
 * Returns: %TRUE if nothing reported this task complete
 */
gboolean clawt_task_get_result_inferred(ClawtTask *self);

/**
 * clawt_task_set_result_inferred:
 * @self: a #ClawtTask
 * @inferred: %TRUE if the result came from the end of a turn
 */
void clawt_task_set_result_inferred(ClawtTask *self, gboolean inferred);

/**
 * clawt_task_get_review_inferred:
 * @self: a #ClawtTask
 *
 * Whether the task's reviewer was brought in by an inferred result
 * (VENTURE #491) rather than configured: the delegator, asked whether
 * the assignee's last words are the result.  Such a reviewer judges
 * inferences only, so the assignee's own clawtilla_task_complete takes
 * it away and settles the task as an ordinary completion.
 *
 * Since: 0.95.1
 *
 * Returns: %TRUE if the reviewer came from an inference
 */
gboolean clawt_task_get_review_inferred(ClawtTask *self);

/**
 * clawt_task_set_review_inferred:
 * @self: a #ClawtTask
 * @inferred: %TRUE if the reviewer was set because of an inference
 *
 * Since: 0.95.1
 */
void clawt_task_set_review_inferred(ClawtTask *self, gboolean inferred);

/**
 * clawt_task_is_finished:
 * @self: a #ClawtTask
 *
 * Returns: %TRUE if the task will not change state again
 */
gboolean clawt_task_is_finished(ClawtTask *self);

/**
 * clawt_task_state_tone:
 * @state: a #ClawtTaskState
 *
 * How a badge for @state should read: one of "neutral", "good", "warn",
 * "bad" or "info".
 *
 * Here rather than in a client because both of them draw this badge, and
 * a rule two clients apply separately is a rule they will eventually
 * disagree about. They already did, in the worst way available: the web
 * client compared the state against "done" and "complete", neither of
 * which is a #ClawtTaskState nickname, so a finished task fell through to
 * "neutral" and had never once been drawn green -- and a colour that is
 * merely wrong looks like somebody's design choice, so nothing reported
 * it. The GTK client did not colour the badge at all.
 *
 * The switch names every value and has no `default:`, so a state added to
 * the enum draws a -Wswitch warning here rather than being one more thing
 * quietly drawn grey -- and tests/test-task.c walks the enum, so it fails
 * outright. `stalled` was added under the old code and got neither, which
 * is why a stalled task looked exactly like a pending one.
 *
 * "bad" covers cancelled as well as failed. A cancellation is deliberate
 * and not an error, which is an argument for warn -- but the reader of a
 * task list is asking which tasks produced their result, and neither of
 * these did. Kept together for that reason rather than by accident.
 *
 * Returns: (transfer none): the tone
 */
const gchar *clawt_task_state_tone(ClawtTaskState state);

/**
 * clawt_task_thread_summary:
 * @thread_room: (nullable): a task's `thread_room`, as the wire carries it
 *
 * The line every client draws on a task that runs in a room of its own,
 * beside the control that opens that room -- one wording, so three
 * clients cannot describe the same room three ways.
 *
 * Returns: (transfer full) (nullable): the line, or %NULL for a task
 *   with no room of its own
 */
gchar *clawt_task_thread_summary(const gchar *thread_room);

/**
 * clawt_task_consult_label:
 *
 * The badge every client draws on a task delegated with `mode: consult`.
 *
 * Returns: (transfer none): the label
 */
const gchar *clawt_task_consult_label(void);

/**
 * clawt_task_state_is_retryable:
 * @state: a task state
 *
 * Whether a task in @state can be sent round again with
 * clawtilla_task_retry or a client's Retry: failed and stalled, and
 * nothing else.  One answer for the daemon's refusal and every client's
 * button, so no client offers a Retry the daemon will refuse.
 *
 * Returns: %TRUE for a failed or stalled task
 */
gboolean clawt_task_state_is_retryable(ClawtTaskState state);

/**
 * clawt_task_json_retryable:
 * @task: a task object as the daemon sends one
 *
 * Whether to offer Retry on @task: the daemon's own answer, its
 * `retryable`, or the rule by state from a daemon older than 0.106.0,
 * which does not say.
 *
 * Returns: %TRUE when task.retry would take it
 *
 * Since: 0.106.0
 */
gboolean clawt_task_json_retryable(JsonObject *task);

/**
 * clawt_task_state_is_finished:
 * @state: a #ClawtTaskState
 *
 * Whether @state is one a task does not leave on its own: completed,
 * failed, cancelled or stalled.  clawt_task_is_finished() asks this.
 *
 * Returns: %TRUE for a terminal state
 */
gboolean clawt_task_state_is_finished(ClawtTaskState state);

/**
 * clawt_task_state_is_success:
 * @state: a #ClawtTaskState
 *
 * Whether the work this task was for has succeeded.  `completed` is the
 * ordinary end.  `chosen` is the same for a best-of attempt: the pick
 * stood, and anything waiting `after` that attempt is released.  Every
 * other state, including `not-chosen`, is not a success.
 *
 * Returns: %TRUE for completed and chosen
 * Since: 0.82.0
 */
gboolean clawt_task_state_is_success(ClawtTaskState state);

/**
 * clawt_task_state_is_active:
 * @state: a #ClawtTaskState
 *
 * Whether the task is with its assignee: `pending` or `running`.  What a
 * turn timeout, an agent crash, orphaning or the idle-continuation guard
 * is about.  An unassigned, blocked or in-review task is waiting on
 * somebody other than its assignee and is none of those things' concern.
 *
 * Returns: %TRUE for pending and running
 */
gboolean clawt_task_state_is_active(ClawtTaskState state);

/**
 * clawt_task_state_is_cancellable:
 * @state: a #ClawtTaskState
 *
 * Whether a Cancel can do anything: every state that has not finished,
 * and `stalled`.  A stalled task counts as finished -- nothing works on
 * it -- but clawtilla stopped it, so its delegator can still call it off.
 * The one answer for the daemon and every client's button, so a blocked
 * or in-review task is not left without one.
 *
 * Returns: %TRUE when there is something to stop
 */
gboolean clawt_task_state_is_cancellable(ClawtTaskState state);

/**
 * clawt_task_state_nick_is_cancellable:
 * @nick: (nullable): a state as the wire spells it, e.g. `blocked`
 *
 * clawt_task_state_is_cancellable() for a client holding the wire's
 * nickname.  An unknown nickname is not cancellable.
 *
 * Returns: %TRUE when a Cancel button belongs on the row
 */
gboolean clawt_task_state_nick_is_cancellable(const gchar *nick);

/**
 * clawt_task_to_json:
 * @self: a #ClawtTask
 *
 * Every field of the task, as the task store keeps it.  The member names
 * are a file format: they are never renamed, and a member added later
 * reads as its zero value from a task saved before it existed.  The
 * state is written by nickname, so the file survives the enum being
 * reordered.
 *
 * This is not the IPC task object, which is shaped for a client and
 * leaves fields out; clawt_daemon_add_task_object() builds that.
 *
 * Returns: (transfer full): an object node
 */
JsonNode  *clawt_task_to_json(ClawtTask *self);

/**
 * clawt_task_new_from_json:
 * @node: what clawt_task_to_json() wrote
 * @error: (out) (optional): return location for a #GError
 *
 * The task @node describes, with every field restored, including the
 * owner history, the completion hold and the retry count.
 *
 * A node with no id or no prompt is refused.  A state this build does
 * not know is read as `failed`, with a warning: restoring it as
 * `pending` would be work that runs again.
 *
 * Returns: (transfer full) (nullable): the task, or %NULL on error
 */
ClawtTask *clawt_task_new_from_json(JsonNode *node, GError **error);

/**
 * clawt_task_build_held_delivery:
 * @via: `tool` (handed over through the delegation path) or `router`
 *   (sent as a message, as the operator's are)
 * @from: who it is from
 * @target: the assignee or the task's own room
 * @body: the work with its contract
 * @depth: the hop depth it carries
 * @priority: a #ClawtPriority
 * @turn_room: (nullable): the conversation it was delegated from
 *
 * The record a blocked task's delivery is kept as until its blockers
 * complete (clawt_task_manager_hold_delivery()): everything the daemon
 * needs to hand it over later exactly as it would have been then.
 *
 * Returns: (transfer full): an object node
 */
JsonNode *clawt_task_build_held_delivery(const gchar *via,
                                       const gchar *from,
                                       const gchar *target,
                                       const gchar *body,
                                       gint         depth,
                                       gint         priority,
                                       const gchar *turn_room);

/**
 * clawt_task_waiting_caption:
 * @waiting_on: (nullable): a task object's `waiting_on` array
 *
 * The line a held task's row shows, in every client's words: "waiting
 * for task-a, task-b to complete", three named and the rest counted.
 *
 * Returns: (transfer full): the caption, empty when nothing holds it
 */
gchar *clawt_task_waiting_caption(JsonArray *waiting_on);

/**
 * clawt_task_waits_caption:
 * @task: (nullable): a task object as the daemon sends it
 *
 * The line saying what @task waits for, whichever of the two `waiting_on`
 * holds: an array of the tasks it is held for
 * (clawt_task_waiting_caption()), or the one name its assignee said it
 * waits on, drawn with the question asked: "waiting on operator: which
 * colour?".  A reader of one form got nothing from the other.
 *
 * Returns: (transfer full): the caption, empty when it waits for nothing
 */
gchar *clawt_task_waits_caption(JsonObject *task);

/**
 * clawt_task_get_reviewer:
 * @self: a #ClawtTask
 *
 * Who checks the result before the task counts as done: an agent id, or
 * `user` for the operator (since 0.38.0).
 *
 * Returns: (transfer none) (nullable): the reviewer, or %NULL for none
 */
const gchar *clawt_task_get_reviewer(ClawtTask *self);

/**
 * clawt_task_set_reviewer:
 * @self: a #ClawtTask
 * @reviewer: (nullable): an agent id, `user`, or %NULL / empty for none
 */
void clawt_task_set_reviewer(ClawtTask *self, const gchar *reviewer);

/**
 * clawt_task_get_group_id:
 * @self: a #ClawtTask
 *
 * The best-of group this candidate belongs to.
 *
 * Returns: (transfer none) (nullable): the group id, or %NULL
 */
const gchar *clawt_task_get_group_id(ClawtTask *self);

/**
 * clawt_task_set_group_id:
 * @self: a #ClawtTask
 * @group_id: (nullable): the group, or %NULL to clear it
 */
void clawt_task_set_group_id(ClawtTask *self, const gchar *group_id);

/**
 * clawt_task_get_candidate_index:
 * @self: a #ClawtTask
 *
 * Which attempt this is inside its group, from 0.  -1 when it is not
 * a candidate: 0 is a real index.
 *
 * Returns: the index, or -1
 */
gint clawt_task_get_candidate_index(ClawtTask *self);

/**
 * clawt_task_set_candidate_index:
 * @self: a #ClawtTask
 * @index: the index, or -1 for none
 */
void clawt_task_set_candidate_index(ClawtTask *self, gint index);

/**
 * clawt_task_get_best_of:
 * @self: a #ClawtTask
 *
 * Whether this task is a best-of group.
 *
 * Returns: %TRUE for a group
 */
gboolean clawt_task_get_best_of(ClawtTask *self);

/**
 * clawt_task_set_best_of:
 * @self: a #ClawtTask
 * @best_of: whether it is a group
 */
void clawt_task_set_best_of(ClawtTask *self, gboolean best_of);

/**
 * clawt_task_get_best_of_count:
 * @self: a #ClawtTask
 *
 * Returns: how many candidates the group was opened with, or 0
 */
gint clawt_task_get_best_of_count(ClawtTask *self);

/**
 * clawt_task_set_best_of_count:
 * @self: a #ClawtTask
 * @count: how many candidates the group was opened with
 *
 * Since: 0.82.0
 */
void clawt_task_set_best_of_count(ClawtTask *self, gint count);

/**
 * clawt_task_get_auto_pick:
 * @self: a #ClawtTask
 *
 * Returns: whether the reviewer's pick stands without an operator
 */
gboolean clawt_task_get_auto_pick(ClawtTask *self);

/**
 * clawt_task_set_auto_pick:
 * @self: a #ClawtTask
 * @auto_pick: whether the reviewer's pick stands on its own
 *
 * Since: 0.82.0
 */
void clawt_task_set_auto_pick(ClawtTask *self, gboolean auto_pick);

/**
 * clawt_task_get_deadline_at:
 * @self: a #ClawtTask
 *
 * When the candidate deadline fires, in seconds since the epoch.  0
 * when none has been armed.
 *
 * Returns: the deadline, or 0
 * Since: 0.82.0
 */
gint64 clawt_task_get_deadline_at(ClawtTask *self);

/**
 * clawt_task_set_deadline_at:
 * @self: a #ClawtTask
 * @deadline_at: seconds since the epoch, or 0 for none
 *
 * Since: 0.82.0
 */
void clawt_task_set_deadline_at(ClawtTask *self, gint64 deadline_at);

/**
 * clawt_task_get_deadline_seconds:
 * @self: a #ClawtTask
 *
 * How long the group waits for candidates, in seconds.  0 waits with
 * no deadline.
 *
 * Returns: the span, or 0
 * Since: 0.82.0
 */
gint clawt_task_get_deadline_seconds(ClawtTask *self);

/**
 * clawt_task_set_deadline_seconds:
 * @self: a #ClawtTask
 * @seconds: the span, or 0 for none
 *
 * Since: 0.82.0
 */
void clawt_task_set_deadline_seconds(ClawtTask *self, gint seconds);

/**
 * clawt_task_get_rank_order:
 * @self: a #ClawtTask
 *
 * The reviewer's order of candidate ids, comma-separated.
 *
 * Returns: (nullable): the order, or %NULL
 * Since: 0.82.0
 */
const gchar *clawt_task_get_rank_order(ClawtTask *self);

/**
 * clawt_task_set_rank_order:
 * @self: a #ClawtTask
 * @order: (nullable): the comma-separated order
 *
 * Since: 0.82.0
 */
void clawt_task_set_rank_order(ClawtTask *self, const gchar *order);

/**
 * clawt_task_get_rank_pick:
 * @self: a #ClawtTask
 *
 * The candidate the reviewer recommended, or the one that was chosen.
 *
 * Returns: (nullable): a task id, or %NULL
 * Since: 0.82.0
 */
const gchar *clawt_task_get_rank_pick(ClawtTask *self);

/**
 * clawt_task_set_rank_pick:
 * @self: a #ClawtTask
 * @pick: (nullable): a candidate id
 *
 * Since: 0.82.0
 */
void clawt_task_set_rank_pick(ClawtTask *self, const gchar *pick);

/**
 * clawt_task_get_rank_reasons:
 * @self: a #ClawtTask
 *
 * The reviewer's reasons, as JSON.
 *
 * Returns: (nullable): the JSON text, or %NULL
 * Since: 0.82.0
 */
const gchar *clawt_task_get_rank_reasons(ClawtTask *self);

/**
 * clawt_task_set_rank_reasons:
 * @self: a #ClawtTask
 * @reasons: (nullable): the JSON text
 *
 * Since: 0.82.0
 */
void clawt_task_set_rank_reasons(ClawtTask *self, const gchar *reasons);

/**
 * clawt_task_get_rank_merge:
 * @self: a #ClawtTask
 *
 * The reviewer's suggestion for combining the attempts.
 *
 * Returns: (nullable): the suggestion, or %NULL
 * Since: 0.82.0
 */
const gchar *clawt_task_get_rank_merge(ClawtTask *self);

/**
 * clawt_task_set_rank_merge:
 * @self: a #ClawtTask
 * @merge: (nullable): the suggestion
 *
 * Since: 0.82.0
 */
void clawt_task_set_rank_merge(ClawtTask *self, const gchar *merge);

/**
 * clawt_task_get_pinned_base:
 * @self: a #ClawtTask
 *
 * The commit every candidate of this group was branched from.
 *
 * Returns: (nullable): the commit, or %NULL
 * Since: 0.82.0
 */
const gchar *clawt_task_get_pinned_base(ClawtTask *self);

/**
 * clawt_task_set_pinned_base:
 * @self: a #ClawtTask
 * @base: (nullable): the commit
 *
 * Since: 0.82.0
 */
void clawt_task_set_pinned_base(ClawtTask *self, const gchar *base);

/**
 * clawt_task_get_tags:
 * @self: a #ClawtTask
 *
 * What kind of work the task is, from `cost.tags`: `clawtilla cost
 * --by tag` charges each of its turns to every one of them.  A task
 * made with none takes its parent's (clawt_task_manager_create()).
 *
 * Returns: (transfer none) (nullable) (array zero-terminated=1): the
 *   tags, sorted, or %NULL for none
 * Since: 0.84.0
 */
const gchar *const *clawt_task_get_tags(ClawtTask *self);

/**
 * clawt_task_set_tags:
 * @self: a #ClawtTask
 * @tags: (nullable) (array zero-terminated=1): the tags; copied,
 *   sorted, with repeats and empty names dropped
 *
 * Not checked against `cost.tags`: clawt_config_check_cost_tags() is,
 * where a person or an agent names them.
 *
 * Since: 0.84.0
 */
void clawt_task_set_tags(ClawtTask *self, const gchar *const *tags);

/**
 * clawt_task_get_rank_sent:
 * @self: a #ClawtTask
 *
 * Whether the ranking consult, or the operator's card, has been sent
 * for this group.
 *
 * Returns: %TRUE once it has
 * Since: 0.82.0
 */
gboolean clawt_task_get_rank_sent(ClawtTask *self);

/**
 * clawt_task_set_rank_sent:
 * @self: a #ClawtTask
 * @sent: whether it has been sent
 *
 * Since: 0.82.0
 */
void clawt_task_set_rank_sent(ClawtTask *self, gboolean sent);

/**
 * clawt_task_get_from_cli:
 * @self: a #ClawtTask
 *
 * Whether the agent the task came from made it with the `clawtilla`
 * command line in its own shell, rather than with a tool.  It decides
 * who reviews the task when nobody was named: see
 * clawt_task_resolve_default_reviewer().
 *
 * Returns: %TRUE for one made that way
 * Since: 0.101.0
 */
gboolean clawt_task_get_from_cli(ClawtTask *self);

/**
 * clawt_task_set_from_cli:
 * @self: a #ClawtTask
 * @from_cli: whether its origin made it with the command line
 *
 * Since: 0.101.0
 */
void clawt_task_set_from_cli(ClawtTask *self, gboolean from_cli);

/**
 * clawt_task_is_best_of_group:
 * @self: (nullable): a #ClawtTask
 *
 * Returns: %TRUE when it is the group, not one of its candidates
 */
gboolean clawt_task_is_best_of_group(ClawtTask *self);

/**
 * clawt_task_is_best_of_candidate:
 * @self: (nullable): a #ClawtTask
 *
 * Returns: %TRUE when it is one attempt inside a group
 */
gboolean clawt_task_is_best_of_candidate(ClawtTask *self);

/**
 * clawt_task_get_review_round:
 * @self: a #ClawtTask
 *
 * Returns: how many times changes have been asked for
 */
guint clawt_task_get_review_round(ClawtTask *self);

/**
 * clawt_task_set_review_round:
 * @self: a #ClawtTask
 * @round: the count
 */
void clawt_task_set_review_round(ClawtTask *self, guint round);

/**
 * clawt_task_resolve_reviewer:
 * @config: (nullable): the fleet, for `lead` and to check an agent id
 * @spec: (nullable): `lead`, `delegator`, `operator`, an agent id, or
 *   empty / `none` for no review
 * @origin: (nullable): who delegated the task
 * @assignee: (nullable): who does it
 * @error: (out) (optional): return location for a #GError
 *
 * Who reviews a task, resolved once when it is made: an agent id, `user`
 * for the operator, or %NULL for no review.  Nobody reviews their own
 * work: `lead` or `delegator` landing on the assignee means no review,
 * and naming the assignee outright is an error, as is an unknown id.
 *
 * A rehearsal's copy (VENTURE #148) and the live fleet never review
 * each other's work: a copy named for work outside its rehearsal is
 * refused, and a copy's work is reviewed by nobody when the reviewer
 * would be the operator or anybody outside its rehearsal.
 *
 * Returns: (transfer full) (nullable): the reviewer, or %NULL (with
 *   @error set only when @spec was refused)
 */
gchar *clawt_task_resolve_reviewer(ClawtConfig  *config,
                                   const gchar  *spec,
                                   const gchar  *origin,
                                   const gchar  *assignee,
                                   GError      **error);

/**
 * clawt_task_resolve_default_reviewer:
 * @config: (nullable): the fleet
 * @task: the task, with its origin and assignee
 * @spec: (nullable): the configured `review_by`, as for
 *   clawt_task_resolve_reviewer()
 * @origin: (nullable): who `delegator` names
 * @error: (out) (optional): return location for a #GError
 *
 * Who reviews a task whose creator named nobody: @spec is the fleet's
 * setting, never a choice made with the task.  The same answer as
 * clawt_task_resolve_reviewer(), but for a task an agent made with the
 * command line (clawt_task_get_from_cli()): there `lead` and `delegator`
 * are the *creating agent's* lead, or the operator when it has none or
 * that lead is the assignee.  A @spec naming the operator or an agent
 * is kept: which review a fleet insists on is not changed by which door
 * the work came through.
 *
 * Returns: (transfer full) (nullable): the reviewer, or %NULL (with
 *   @error set only when @spec was refused)
 * Since: 0.101.0
 */
gchar *clawt_task_resolve_default_reviewer(ClawtConfig  *config,
                                           ClawtTask    *task,
                                           const gchar  *spec,
                                           const gchar  *origin,
                                           GError      **error);

/**
 * clawt_task_assignment_guidance_for:
 * @task: the task being assigned
 *
 * clawt_task_assignment_guidance() with what else the assignee must know
 * from the start: today, its checkout (clawt_task_checkout_guidance()).
 * Since 0.39.0.
 *
 * Returns: (transfer full): the closing text of the assignment
 */
gchar *clawt_task_assignment_guidance_for(ClawtTask *task);

/**
 * clawt_task_get_project:
 * @self: a #ClawtTask
 *
 * Returns: (transfer none) (nullable): the project it belongs to
 *   (`projects.id`), since 0.40.0
 */
const gchar *clawt_task_get_project(ClawtTask *self);

/**
 * clawt_task_get_project_brief:
 * @self: a #ClawtTask
 *
 * Returns: (transfer none) (nullable): what its assignee is told about
 *   the project, as it was when the task was made
 */
const gchar *clawt_task_get_project_brief(ClawtTask *self);

/**
 * clawt_task_set_project:
 * @self: a #ClawtTask
 * @project: (nullable): a project id, or %NULL / empty for none
 * @brief: (nullable): the sentence its assignee is told (the project's
 *   name and goal); kept only with a project
 */
void clawt_task_set_project(ClawtTask   *self,
                            const gchar *project,
                            const gchar *brief);

/**
 * clawt_task_set_checkout:
 * @self: a #ClawtTask
 * @repository: (nullable): the host path of the repository checked out
 * @path: (nullable): the host path of the checkout; %NULL clears it
 * @branch: (nullable): the checkout's branch
 * @base: (nullable): the commit it started from
 * @mode: how it was made
 *
 * Records the task's own checkout (since 0.39.0).  A task with none has
 * %CLAWT_CHECKOUT_NONE.
 */
void clawt_task_set_checkout(ClawtTask         *self,
                             const gchar       *repository,
                             const gchar       *path,
                             const gchar       *branch,
                             const gchar       *base,
                             ClawtCheckoutMode  mode);

/**
 * clawt_task_get_checkout_mode:
 * @self: a #ClawtTask
 *
 * Returns: how its checkout was made, or %CLAWT_CHECKOUT_NONE
 */
ClawtCheckoutMode clawt_task_get_checkout_mode(ClawtTask *self);

/**
 * clawt_task_get_checkout_repo:
 * @self: a #ClawtTask
 *
 * Returns: (transfer none) (nullable): the repository checked out
 */
const gchar *clawt_task_get_checkout_repo(ClawtTask *self);

/**
 * clawt_task_get_checkout_path:
 * @self: a #ClawtTask
 *
 * Returns: (transfer none) (nullable): the checkout, a host path
 */
const gchar *clawt_task_get_checkout_path(ClawtTask *self);

/**
 * clawt_task_get_checkout_branch:
 * @self: a #ClawtTask
 *
 * Returns: (transfer none) (nullable): the checkout's branch
 */
const gchar *clawt_task_get_checkout_branch(ClawtTask *self);

/**
 * clawt_task_get_checkout_base:
 * @self: a #ClawtTask
 *
 * Returns: (transfer none) (nullable): the commit the work started from
 */
const gchar *clawt_task_get_checkout_base(ClawtTask *self);

/**
 * clawt_task_get_checkout_guest:
 * @self: a #ClawtTask
 *
 * The checkout as the agent's computer sees it, when that differs from
 * the host path (a container's or VM's workspace mount).
 *
 * Returns: (transfer none) (nullable): the path inside, or %NULL
 */
const gchar *clawt_task_get_checkout_guest(ClawtTask *self);

/**
 * clawt_task_set_checkout_guest:
 * @self: a #ClawtTask
 * @guest: (nullable): the checkout's path inside the agent's computer
 */
void clawt_task_set_checkout_guest(ClawtTask *self, const gchar *guest);

/**
 * clawt_task_get_phase:
 * @self: a #ClawtTask
 *
 * Where its assignee last said the work has got to (since 0.78.0), with
 * `phase` on clawtilla_task_progress or clawtilla_task_complete.  The
 * agent board draws the card where this says, over what it would infer;
 * see clawt_board_classify().  Cleared when the task goes back to
 * `pending`.
 *
 * Returns: the phase, or %CLAWT_TASK_PHASE_NONE when none is reported
 */
ClawtTaskPhase clawt_task_get_phase(ClawtTask *self);

/**
 * clawt_task_get_phase_at:
 * @self: a #ClawtTask
 *
 * Returns: when the phase was last reported or cleared, a Unix time, or 0
 */
gint64 clawt_task_get_phase_at(ClawtTask *self);

/**
 * clawt_task_set_phase:
 * @self: a #ClawtTask
 * @phase: the phase reported
 * @at: when, a Unix time, or 0 for now
 *
 * Records a phase report and adds it to the task's phase history.  The
 * phase it already has is not a new report and changes nothing, so the
 * time a phase began is not moved by repeating it.  Validating a
 * spelling is clawt_task_phase_parse()'s; ordinary code goes through
 * clawt_task_manager_set_phase(), which saves it.
 *
 * Returns: %TRUE when the phase changed
 */
gboolean clawt_task_set_phase(ClawtTask      *self,
                              ClawtTaskPhase  phase,
                              gint64          at);

/**
 * clawt_task_get_phase_count:
 * @self: a #ClawtTask
 *
 * How many phase reports are kept: the last 32, oldest first, with a
 * %CLAWT_TASK_PHASE_NONE mark where the task went back to pending.
 *
 * Returns: the number of reports
 */
guint clawt_task_get_phase_count(ClawtTask *self);

/**
 * clawt_task_get_phase_nth:
 * @self: a #ClawtTask
 * @index: which report, from 0 (the oldest kept)
 * @at: (out) (optional): when it was made, a Unix time
 *
 * Returns: the phase of report @index, or %CLAWT_TASK_PHASE_NONE past the
 *   end
 */
ClawtTaskPhase clawt_task_get_phase_nth(ClawtTask *self,
                                        guint      index,
                                        gint64    *at);

/**
 * clawt_task_get_state_at:
 * @self: a #ClawtTask
 *
 * When the task's state last changed, a Unix time (since 0.78.0).  For a
 * task saved before then, the latest of its created, started and
 * finished times.
 *
 * Returns: the time
 */
gint64 clawt_task_get_state_at(ClawtTask *self);

/**
 * clawt_task_set_state_at:
 * @self: a #ClawtTask
 * @at: a Unix time
 *
 * Overrides when the state last changed.  For reading a task back and for
 * tests with a clock of their own; clawt_task_set_state() keeps it.
 */
void clawt_task_set_state_at(ClawtTask *self, gint64 at);

/**
 * clawt_task_get_progress_at:
 * @self: a #ClawtTask
 *
 * Returns: when its assignee last reported progress, a Unix time, or 0
 */
gint64 clawt_task_get_progress_at(ClawtTask *self);

/**
 * clawt_task_get_reported_at:
 * @self: a #ClawtTask
 *
 * When its assignee last wrote a progress note, reported a new phase or
 * started a wait on it.  Unlike clawt_task_get_progress_at(), a phase or
 * a wait moves it too.  A turn that ended with the work still open does
 * not, and neither does a phase the task manager set on its own.
 *
 * Returns: a Unix time, or 0
 */
gint64 clawt_task_get_reported_at(ClawtTask *self);

/**
 * clawt_task_set_reported_at:
 * @self: a #ClawtTask
 * @at: a Unix time
 *
 * Sets when its assignee last wrote a progress note, reported a new phase
 * or started a wait on it.
 */
void clawt_task_set_reported_at(ClawtTask *self, gint64 at);

/**
 * clawt_task_set_progress_at:
 * @self: a #ClawtTask
 * @at: a Unix time
 *
 * Stamped by clawt_task_manager_note_progress().
 */
void clawt_task_set_progress_at(ClawtTask *self, gint64 at);

/**
 * clawt_task_get_stuck_since:
 * @self: a #ClawtTask
 *
 * When the stall the daemon reported (`task.stuck`) began, a Unix time.
 * Cleared when the task moves: a progress note, a change of state or
 * owner, a step of its assignee's on it, or the assignee starting a turn
 * or setting a wait.  In memory only: 0 after a restart.
 *
 * Returns: the time, or 0 when it is not stuck
 */
gint64 clawt_task_get_stuck_since(ClawtTask *self);

/**
 * clawt_task_set_stuck_since:
 * @self: a #ClawtTask
 * @since: when the stall began, a Unix time, or 0 to clear it
 */
void clawt_task_set_stuck_since(ClawtTask *self, gint64 since);

/**
 * clawt_task_get_missing_agent:
 * @self: a #ClawtTask
 *
 * The agent the task cannot go on without -- its assignee, whom it waits
 * on or its reviewer -- when that agent is not in the fleet, though nobody
 * removed it: it is no longer in clawtilla.yaml, perhaps for a moment.
 * Stored, with when that was first seen, so the time it is given to come
 * back runs on over a restart.
 *
 * Returns: (transfer none) (nullable): the agent, or %NULL
 *
 * Since: 0.106.0
 */
const gchar *clawt_task_get_missing_agent(ClawtTask *self);

/**
 * clawt_task_get_missing_since:
 * @self: a #ClawtTask
 *
 * Returns: when clawt_task_get_missing_agent() was first seen to be
 *   missing, a Unix time, or 0
 *
 * Since: 0.106.0
 */
gint64 clawt_task_get_missing_since(ClawtTask *self);

/**
 * clawt_task_set_missing:
 * @self: a #ClawtTask
 * @agent_id: (nullable): the agent that is missing, or %NULL for none
 * @since: since when, a Unix time
 *
 * Since: 0.106.0
 */
void clawt_task_set_missing(ClawtTask *self, const gchar *agent_id,
                            gint64 since);

/**
 * clawt_task_dup_missing_note:
 * @self: a #ClawtTask
 *
 * What a missing agent means for the task, in a sentence, the same in
 * every client: "worker is not in the fleet, so nobody is working on this".
 *
 * Returns: (transfer full) (nullable): the sentence, or %NULL when nobody
 *   it needs is missing or it has finished
 *
 * Since: 0.106.0
 */
gchar *clawt_task_dup_missing_note(ClawtTask *self);

/**
 * clawt_task_get_stuck_nudges:
 * @self: a #ClawtTask
 *
 * How many times the daemon has nudged this task's assignee about a
 * stall (`orchestration.stuck.nudge_assignee`).  Stored with the task,
 * so `orchestration.stuck.max_nudges` holds across a daemon restart.
 *
 * Returns: the number of nudges sent, 0 for none
 *
 * Since: 0.87.0
 */
guint clawt_task_get_stuck_nudges(ClawtTask *self);

/**
 * clawt_task_set_stuck_nudges:
 * @self: a #ClawtTask
 * @nudges: the number of nudges sent so far
 *
 * Records how many times the assignee has been nudged.  The caller
 * saves the task.
 *
 * Since: 0.87.0
 */
void clawt_task_set_stuck_nudges(ClawtTask *self, guint nudges);

/**
 * clawt_task_stuck_label:
 * @stuck_since: a task's `stuck_since`, a Unix time, or 0
 * @now: the clock, a Unix time
 *
 * The marker as the CLI and the agent tools print it: "stuck 7m".
 *
 * Returns: (transfer full) (nullable): the label, or %NULL when not stuck
 */
gchar *clawt_task_stuck_label(gint64 stuck_since, gint64 now);

/**
 * clawt_task_get_activity_at:
 * @self: a #ClawtTask
 *
 * When its assignee's turn last streamed a step on it, a Unix time.  In
 * memory only: 0 after a restart until the next step.
 *
 * Returns: the time, or 0
 */
gint64 clawt_task_get_activity_at(ClawtTask *self);

/**
 * clawt_task_note_activity:
 * @self: a #ClawtTask
 * @at: when the step was taken, a Unix time
 *
 * Records a streamed step of its assignee's on the task.  An earlier time
 * than the one held is ignored, since steps can arrive out of order.
 */
void clawt_task_note_activity(ClawtTask *self, gint64 at);

/**
 * clawt_task_get_last_sign_of_life:
 * @self: a #ClawtTask
 *
 * The latest of everything that shows the task moving: made, started, a
 * state change, a progress or phase report, a streamed step.  What the
 * agent board's quiet rule measures from.
 *
 * Returns: a Unix time
 */
gint64 clawt_task_get_last_sign_of_life(ClawtTask *self);

/**
 * clawt_task_phase_to_nick:
 * @phase: a #ClawtTaskPhase
 *
 * Returns: (transfer none): its nickname, e.g. `gating`
 */
const gchar *clawt_task_phase_to_nick(ClawtTaskPhase phase);

/**
 * clawt_task_phase_parse:
 * @nick: (nullable): a phase as an agent spells it
 * @phase: (out) (optional): the phase
 * @error: (out) (optional): return location for a #GError
 *
 * Reads a reported phase: `planning`, `delegated`, `reviewing`, `gating`,
 * `landing` or `blocked`.  Anything else -- `none` included, since a
 * phase is cleared by the task going back to pending and not by a
 * report -- is %CLAWT_ERROR_INVALID_ARGUMENT, with a message listing the
 * six.
 *
 * Returns: %TRUE when @nick is a phase
 */
gboolean clawt_task_phase_parse(const gchar     *nick,
                                ClawtTaskPhase  *phase,
                                GError         **error);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtTask, clawt_task_free)

G_END_DECLS
