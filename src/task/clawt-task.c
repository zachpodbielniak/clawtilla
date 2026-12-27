/*
 * clawt-task.c - A unit of delegated work
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "task/clawt-task.h"

/*
 * How many phase reports a task keeps.  The board's timeline draws them;
 * an agent that reports a phase on every progress note would otherwise
 * grow a stored task without bound.  The oldest go first.
 */
#define CLAWT_TASK_PHASES_KEPT (32)

/* One phase report: which phase, and when (Unix time). */
typedef struct {
    ClawtTaskPhase phase;
    gint64         at;
} PhaseMark;

struct _ClawtTask {
    gint ref_count;

    gchar *id;
    gchar *origin;
    gchar *assignee;
    gchar *prompt;
    gchar *result;
    gchar *room;
    gchar *parent_id;
    gchar *reason;
    gchar *model;
    gchar *session_key;

    /*
     * What the task is called in a list.  Given by whoever created it,
     * or derived from the prompt's first line when they did not: a list
     * of prompts is unreadable, and a prompt is often a page long.
     */
    gchar *title;

    /*
     * Who checks the result before it counts as done: an agent id, or
     * `user` for the operator.  NULL for no review.  Resolved when the
     * task is made, so "the delegator" or "the lead" means the one there
     * was then.  review_round counts the times changes were asked for.
     */
    gchar *reviewer;
    guint  review_round;

    gchar **tags;

    /*
     * The task's own checkout, when it named a repository: the host path
     * of the repository, of the checkout, its branch, the commit it
     * started from (diffs are taken against it) and how it was made.
     */
    gchar             *checkout_repo;
    gchar             *checkout_path;
    gchar             *checkout_branch;
    gchar             *checkout_base;
    ClawtCheckoutMode  checkout_mode;
    gchar             *checkout_guest;

    /*
     * The project it belongs to (`projects.id`), and what the assignee
     * was told about it -- name and goal, kept as they were when the task
     * was made, so the assignment text it is recognised by never changes.
     */
    gchar             *project;
    gchar             *project_brief;

    /*
     * The room the work itself happens in, when the delegator asked for
     * `thread: new` -- a session of its own.  Distinct from `room`,
     * which is where the delegation was *made* and where the settle
     * notice goes back to.
     */
    gchar *thread_room;

    /*
     * The message that started the turn this task was made in (0.82.0,
     * VENTURE #149): the room message id of what the delegator was
     * answering, or the operator's own message for a task made from a
     * client.  What `clawtilla why` walks back to.  NULL when nothing
     * delivered that turn -- a routine, a trigger, a turn on one of the
     * agent's own channels.
     */
    gchar *request_message;
    gchar *remote_peer;   /* the linked fleet on the other end, 0.69.0 */
    gchar *remote_task;   /* the delegating side's proxy id, on both sides */

    /* `mode: consult`: the assignee's turn is offered no tool that acts. */
    gboolean consult;
    gchar *progress_note;
    gchar *waiting_on;    /* who or what a blocked task waits on, 0.78 */
    gchar *question;      /* what it asked them */
    gchar *asked_by;      /* who asked, once it was handed on; else NULL */
    gchar *cancelled_by;
    gchar *retried_by;
    gchar *missing_agent; /* whom it needs and the fleet does not have */
    gchar *stopped_by;    /* whose limit stalled it, never its delegator */
    gchar *stalled_room;  /* the exchange whose ending stalled it */
    gchar *unasked;       /* "PARTY: question" that could not be sent */
    guint  retries;

    /*
     * Re-queued once by the daemon after a restart left it with nothing
     * carrying it on (VENTURE #230).  Never cleared: a second restart
     * that cuts it fails it, and the flag is what says so.
     */
    gboolean retried_after_restart;

    /*
     * Where the assignee says the work has got to (0.78.0), when it said
     * so, and every phase it has reported, oldest first -- the board's
     * timeline draws phase spans from the last.  Cleared (with a NONE
     * mark) when the task goes back to pending: a phase describes one
     * attempt, and a retry or a review sending the work back starts
     * another.
     */
    ClawtTaskPhase phase;
    gint64         phase_at;
    GArray        *phases;        /* PhaseMark */

    /*
     * When the state last changed and when the assignee last reported
     * progress, as Unix times: what the board reads a review's wait and
     * a running task's last sign of life from.  Both are stored.
     * activity_at is not: it is the last streamed step the assignee took
     * on the task, as frequent as a tool call, and a step after a restart
     * is what the next one is.
     */
    gint64 state_at;
    gint64 progress_at;
    gint64 reported_at;
    gint64 activity_at;

    /* When the reported stall began, 0 for not stuck.  Memory only. */
    gint64 stuck_since;
    gint64 missing_since;

    /*
     * How many times the daemon has nudged the assignee about a stall
     * (VENTURE #377).  Stored, unlike the mark: orchestration.stuck.
     * max_nudges caps it over the task's life, and a restart must not
     * hand the task its whole allowance back.
     */
    guint stuck_nudges;

    /*
     * Everyone who has owned it, oldest first, with the current
     * assignee always last.  One array rather than a "previous owner"
     * field: a task can be handed on twice, and the second handoff would
     * have overwritten the record of the first.
     */
    GPtrArray *owners;

    /*
     * Two facts about how a task ends, kept apart because they answer
     * different questions.
     *
     * holds_completion is the assignee saying "my turn is over and the
     * work is not", set by clawt_task_manager_note_progress() and spent
     * by the next clawt_task_manager_complete_on_turn_end().  One-shot,
     * because a hold that persisted would mean the task could never
     * finish by inference again -- and the assignee is the one who knows,
     * so it says so each turn it is still going.
     *
     * result_inferred records that nothing ever called
     * clawtilla_task_complete: the result is whatever the assignee
     * happened to write as its turn ended.  A delegator cannot otherwise
     * tell "they said it was done" from "they stopped talking", and the
     * two need different follow-ups.
     */
    gboolean holds_completion;

    /*
     * Best-of delegation.  A group has best_of set and candidate_index
     * -1.  A candidate has candidate_index >= 0 and group_id naming the
     * group.  -1, not 0: g_new0 would make 0, and 0 is a real index.
     * The rank fields live on the group.  Omitted from the store when
     * unset, so a task saved before best-of existed reads as neither.
     */
    gchar   *group_id;
    gint     candidate_index;
    gboolean best_of;
    gint     best_of_count;
    gboolean auto_pick;
    gint64   deadline_at;
    gint     deadline_seconds;
    gchar   *rank_order;
    gchar   *rank_pick;
    gchar   *rank_reasons;
    gchar   *rank_merge;
    gchar   *pinned_base;
    gboolean rank_sent;

    /* Handed out with the CLI, from its delegator's own shell (#974). */
    gboolean from_cli;

    /*
     * When the hold was armed, in g_get_real_time() microseconds, so that
     * work the turn did *after* the note can be told from work before it:
     * see clawt_task_release_completion_hold().  Memory only, like the
     * turn it describes -- a hold read back from the store has 0 here,
     * and any later work releases it, which is right: the turn that set
     * it did not survive the restart.
     */
    gint64 hold_armed_at;
    gint64 kept_open_at;
    gboolean result_inferred;

    /*
     * The reviewer was set because a result was inferred (VENTURE #491):
     * the delegator, asked to judge the assignee's last words.  It
     * judges inferences only, so the assignee's own report takes it
     * away again -- see clawt_task_manager_complete_on_turn_end().
     */
    gboolean review_inferred;

    ClawtTaskState state;
    gint           depth;
    gint64         created_at;
    gint64         started_at;
    gint64         finished_at;
};

static ClawtTask *
clawt_task_ref(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);
    return self;
}

G_DEFINE_BOXED_TYPE(ClawtTask, clawt_task, clawt_task_ref, clawt_task_free)

ClawtTask *
clawt_task_new(const gchar *origin_agent,
               const gchar *assignee,
               const gchar *prompt)
{
    ClawtTask *self;

    g_return_val_if_fail(prompt != NULL, NULL);

    self = g_new0(ClawtTask, 1);
    self->ref_count = 1;
    self->id = clawt_generate_id("task");
    self->origin = g_strdup(origin_agent);
    self->assignee = g_strdup(assignee);
    self->prompt = g_strdup(prompt);
    self->state = CLAWT_TASK_PENDING;
    self->candidate_index = -1;
    self->created_at = g_get_real_time() / G_USEC_PER_SEC;
    self->state_at = self->created_at;
    self->phases = g_array_new(FALSE, TRUE, sizeof(PhaseMark));

    /*
     * Seeded with the first assignee rather than left empty, so the
     * history and clawt_task_get_assignee() can never disagree about
     * who owns it now: the answer is always the last entry.
     */
    self->owners = g_ptr_array_new_with_free_func(g_free);

    if (assignee != NULL)
        g_ptr_array_add(self->owners, g_strdup(assignee));

    /*
     * What a session key *would* be if a task had a session of its own.
     *
     * It does not.  Nothing outside a test has ever read this: libreclaw
     * keys a session on channel, room and sender, and clawtilla delivers
     * a task in the room the delegator and the assignee already share --
     * so every task on an agent runs in that one session, and this
     * string reaches nobody.  Kept because it is what the field would
     * have to be, and removing a public getter is a break; the comment
     * that used to sit here asserted the isolation as fact and was the
     * only reason anybody believed it.
     *
     * A task does get one when it asks: `thread: new` on
     * clawtilla_delegate routes the work into a room named for it, and
     * that is clawt_task_get_thread_room(), not this.  It is opt-in for
     * the reason this comment used to give for not doing it: it moves
     * the work out of the transcript somebody is reading.
     */
    self->session_key = g_strdup_printf("clawtilla-task-%s", self->id);

    return self;
}

ClawtTask *
clawt_task_copy(ClawtTask *self)
{
    ClawtTask *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = g_new0(ClawtTask, 1);
    copy->ref_count = 1;
    copy->id = g_strdup(self->id);
    copy->origin = g_strdup(self->origin);
    copy->assignee = g_strdup(self->assignee);
    copy->prompt = g_strdup(self->prompt);
    copy->result = g_strdup(self->result);
    copy->room = g_strdup(self->room);
    copy->parent_id = g_strdup(self->parent_id);
    copy->reason = g_strdup(self->reason);
    copy->model = g_strdup(self->model);
    copy->thread_room = g_strdup(self->thread_room);
    copy->request_message = g_strdup(self->request_message);
    copy->remote_peer = g_strdup(self->remote_peer);
    copy->remote_task = g_strdup(self->remote_task);
    copy->consult = self->consult;
    copy->session_key = g_strdup(self->session_key);
    copy->title = g_strdup(self->title);
    copy->reviewer = g_strdup(self->reviewer);
    copy->checkout_repo = g_strdup(self->checkout_repo);
    copy->checkout_path = g_strdup(self->checkout_path);
    copy->checkout_branch = g_strdup(self->checkout_branch);
    copy->checkout_base = g_strdup(self->checkout_base);
    copy->checkout_mode = self->checkout_mode;
    copy->checkout_guest = g_strdup(self->checkout_guest);
    copy->project = g_strdup(self->project);
    copy->project_brief = g_strdup(self->project_brief);
    copy->review_round = self->review_round;
    copy->progress_note = g_strdup(self->progress_note);
    copy->waiting_on = g_strdup(self->waiting_on);
    copy->question = g_strdup(self->question);
    copy->asked_by = g_strdup(self->asked_by);
    copy->cancelled_by = g_strdup(self->cancelled_by);
    copy->retried_by = g_strdup(self->retried_by);
    copy->stopped_by = g_strdup(self->stopped_by);
    copy->missing_agent = g_strdup(self->missing_agent);
    copy->missing_since = self->missing_since;
    copy->stalled_room = g_strdup(self->stalled_room);
    copy->unasked = g_strdup(self->unasked);
    copy->retries = self->retries;
    copy->retried_after_restart = self->retried_after_restart;
    copy->phase = self->phase;
    copy->phase_at = self->phase_at;
    copy->phases = g_array_new(FALSE, TRUE, sizeof(PhaseMark));
    if (self->phases != NULL && self->phases->len > 0)
        g_array_append_vals(copy->phases, self->phases->data,
                            self->phases->len);
    copy->state_at = self->state_at;
    copy->progress_at = self->progress_at;
    copy->reported_at = self->reported_at;
    copy->activity_at = self->activity_at;
    copy->stuck_nudges = self->stuck_nudges;

    /*
     * Deep, because g_ptr_array_copy() carries the source's element-free
     * func and the copy would then own every string twice.
     */
    copy->owners = g_ptr_array_new_with_free_func(g_free);

    {
        guint i;

        for (i = 0; self->owners != NULL && i < self->owners->len; i++)
            g_ptr_array_add(copy->owners,
                            g_strdup(g_ptr_array_index(self->owners, i)));
    }

    copy->holds_completion = self->holds_completion;
    copy->hold_armed_at = self->hold_armed_at;
    copy->kept_open_at = self->kept_open_at;
    copy->result_inferred = self->result_inferred;
    copy->review_inferred = self->review_inferred;
    copy->group_id = g_strdup(self->group_id);
    copy->candidate_index = self->candidate_index;
    copy->best_of = self->best_of;
    copy->best_of_count = self->best_of_count;
    copy->auto_pick = self->auto_pick;
    copy->deadline_at = self->deadline_at;
    copy->deadline_seconds = self->deadline_seconds;
    copy->rank_order = g_strdup(self->rank_order);
    copy->rank_pick = g_strdup(self->rank_pick);
    copy->rank_reasons = g_strdup(self->rank_reasons);
    copy->rank_merge = g_strdup(self->rank_merge);
    copy->pinned_base = g_strdup(self->pinned_base);
    copy->tags = g_strdupv(self->tags);
    copy->rank_sent = self->rank_sent;
    copy->from_cli = self->from_cli;
    copy->state = self->state;
    copy->depth = self->depth;
    copy->created_at = self->created_at;
    copy->started_at = self->started_at;
    copy->finished_at = self->finished_at;

    return copy;
}

void
clawt_task_free(ClawtTask *self)
{
    if (self == NULL)
        return;

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;

    g_free(self->id);
    g_free(self->origin);
    g_free(self->assignee);
    g_free(self->prompt);
    g_free(self->result);
    g_free(self->room);
    g_free(self->parent_id);
    g_free(self->reason);
    g_free(self->model);
    g_free(self->session_key);
    g_free(self->title);
    g_free(self->reviewer);
    g_free(self->checkout_repo);
    g_free(self->checkout_path);
    g_free(self->checkout_branch);
    g_free(self->checkout_base);
    g_free(self->checkout_guest);
    g_free(self->project);
    g_free(self->project_brief);
    g_free(self->thread_room);
    g_free(self->request_message);
    g_free(self->remote_peer);
    g_free(self->remote_task);
    g_free(self->progress_note);
    g_free(self->waiting_on);
    g_free(self->question);
    g_free(self->asked_by);
    g_free(self->cancelled_by);
    g_free(self->retried_by);
    g_free(self->stopped_by);
    g_free(self->missing_agent);
    g_free(self->stalled_room);
    g_free(self->unasked);
    g_free(self->group_id);
    g_free(self->rank_order);
    g_free(self->rank_pick);
    g_free(self->rank_reasons);
    g_free(self->rank_merge);
    g_free(self->pinned_base);
    g_strfreev(self->tags);
    g_clear_pointer(&self->phases, g_array_unref);
    g_clear_pointer(&self->owners, g_ptr_array_unref);
    g_free(self);
}

#define GETTER(name, field)                              \
    const gchar *                                        \
    clawt_task_get_##name(ClawtTask *self)               \
    {                                                    \
        g_return_val_if_fail(self != NULL, NULL);        \
        return self->field;                              \
    }

GETTER(id, id)
GETTER(origin, origin)
GETTER(assignee, assignee)
GETTER(prompt, prompt)
GETTER(result, result)
GETTER(room, room)
GETTER(parent_id, parent_id)
GETTER(reason, reason)
GETTER(model, model)
GETTER(session_key, session_key)
GETTER(thread_room, thread_room)
GETTER(request_message, request_message)
GETTER(remote_peer, remote_peer)
GETTER(remote_task, remote_task)
GETTER(progress_note, progress_note)
GETTER(waiting_on, waiting_on)
GETTER(question, question)
GETTER(cancelled_by, cancelled_by)
GETTER(retried_by, retried_by)
GETTER(stopped_by, stopped_by)
GETTER(stalled_room, stalled_room)
GETTER(unasked, unasked)
GETTER(group_id, group_id)
GETTER(rank_order, rank_order)
GETTER(rank_pick, rank_pick)
GETTER(rank_reasons, rank_reasons)
GETTER(rank_merge, rank_merge)
GETTER(pinned_base, pinned_base)

#undef GETTER

guint
clawt_task_get_retries(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->retries;
}

gboolean
clawt_task_get_retried_after_restart(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);
    return self->retried_after_restart;
}

void
clawt_task_set_retried_after_restart(ClawtTask *self, gboolean retried)
{
    g_return_if_fail(self != NULL);
    self->retried_after_restart = retried;
}

void
clawt_task_reopen(ClawtTask *self, const gchar *who)
{
    g_return_if_fail(self != NULL);

    /*
     * Everything that described the attempt that ended goes, because
     * each of it would otherwise describe the next one: a stale result
     * read as the new answer, a stale finish time making "how long did
     * this take" negative, and a stale completion hold swallowing the
     * new attempt's first real ending.  The reason goes too -- the
     * incident keeps what the last attempt said.
     */
    g_clear_pointer(&self->result, g_free);
    g_clear_pointer(&self->reason, g_free);
    g_clear_pointer(&self->progress_note, g_free);
    self->reported_at = 0;
    g_clear_pointer(&self->cancelled_by, g_free);
    g_clear_pointer(&self->stopped_by, g_free);
    g_clear_pointer(&self->stalled_room, g_free);
    g_clear_pointer(&self->unasked, g_free);
    self->holds_completion = FALSE;
    self->hold_armed_at = 0;
    self->kept_open_at = 0;
    self->result_inferred = FALSE;
    self->finished_at = 0;
    clawt_task_set_missing(self, NULL, 0);

    /*
     * A reviewer the last attempt's inference brought in goes with the
     * inference; one somebody configured stays.
     */
    if (self->review_inferred) {
        g_clear_pointer(&self->reviewer, g_free);
        self->review_inferred = FALSE;
    }

    /* Through the setter, so the state's time and the phase move too. */
    clawt_task_set_state(self, CLAWT_TASK_PENDING);

    g_free(self->retried_by);
    self->retried_by = g_strdup(who);
    self->retries++;
}

#define SETTER(name, field)                              \
    void                                                 \
    clawt_task_set_##name(ClawtTask *self,               \
                          const gchar *value)            \
    {                                                    \
        g_return_if_fail(self != NULL);                  \
        g_free(self->field);                             \
        self->field = g_strdup(value);                   \
    }

SETTER(room, room)
SETTER(parent_id, parent_id)
SETTER(reason, reason)
SETTER(model, model)
SETTER(result, result)
SETTER(progress_note, progress_note)
SETTER(waiting_on, waiting_on)
SETTER(question, question)
SETTER(asked_by, asked_by)
SETTER(cancelled_by, cancelled_by)
SETTER(stopped_by, stopped_by)
SETTER(stalled_room, stalled_room)
SETTER(unasked, unasked)

#undef SETTER

const gchar *
clawt_task_get_asked_by(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->asked_by != NULL ? self->asked_by : self->assignee;
}

gchar *
clawt_task_assignment_guidance(const gchar *task_id)
{
    g_return_val_if_fail(task_id != NULL, NULL);

    /*
     * One spelling, because delegation and handoff both deliver work
     * and the two texts had every chance to drift into two contracts.
     * It names the tools rather than describing behaviours -- the
     * chief-of-staff that inspired it told its assignee "send me ONE
     * message at the end", and the assignee satisfied that by ending
     * its turn, which under the old lifecycle reached nobody.
     */
    return g_strdup_printf(
        "\n\n[clawtilla] This is task %s. When the work is done, call "
        "clawtilla_task_complete with the result. If you just finish your "
        "turn instead, your final message becomes the result, unconfirmed: "
        "the delegator is asked to review it, since you did not say the "
        "work was done. If you are stopping with work still open, call "
        "clawtilla_task_progress. "
        "Do not send status updates as messages: progress goes on the "
        "task, where it can be read without costing anybody a turn.",
        task_id);
}

void
clawt_task_hold_completion(ClawtTask *self)
{
    g_return_if_fail(self != NULL);

    self->holds_completion = TRUE;
    self->hold_armed_at = g_get_real_time();
}

gboolean
clawt_task_take_completion_hold(ClawtTask *self)
{
    gboolean held;

    g_return_val_if_fail(self != NULL, FALSE);

    held = self->holds_completion;
    self->holds_completion = FALSE;
    self->hold_armed_at = 0;

    return held;
}

gboolean
clawt_task_release_completion_hold(ClawtTask *self, gint64 when)
{
    g_return_val_if_fail(self != NULL, FALSE);

    /*
     * At or after, not strictly after: a step stamped in the same
     * microsecond as the note is as likely one as the other, and the
     * hold is only worth keeping when the note is plainly the last thing.
     */
    if (!self->holds_completion || when < self->hold_armed_at)
        return FALSE;

    self->holds_completion = FALSE;
    self->hold_armed_at = 0;

    return TRUE;
}

void
clawt_task_keep_open(ClawtTask *self)
{
    g_return_if_fail(self != NULL);

    self->kept_open_at = g_get_real_time();
}

gboolean
clawt_task_resume_kept_open(ClawtTask *self, gint64 when)
{
    g_return_val_if_fail(self != NULL, FALSE);

    if (self->kept_open_at == 0 || when < self->kept_open_at)
        return FALSE;

    self->kept_open_at = 0;

    return TRUE;
}

gint64
clawt_task_get_kept_open_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->kept_open_at;
}

gboolean
clawt_task_get_holds_completion(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->holds_completion;
}

gboolean
clawt_task_get_result_inferred(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->result_inferred;
}

void
clawt_task_set_result_inferred(ClawtTask *self, gboolean inferred)
{
    g_return_if_fail(self != NULL);

    self->result_inferred = inferred;
}

gboolean
clawt_task_get_review_inferred(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->review_inferred;
}

void
clawt_task_set_review_inferred(ClawtTask *self, gboolean inferred)
{
    g_return_if_fail(self != NULL);

    self->review_inferred = inferred;
}

ClawtTaskState
clawt_task_get_state(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_TASK_FAILED);
    return self->state;
}

gint
clawt_task_get_depth(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->depth;
}

gint64
clawt_task_get_created_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->created_at;
}

gint64
clawt_task_get_finished_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->finished_at;
}

void
clawt_task_set_finished_at(ClawtTask *self, gint64 at)
{
    g_return_if_fail(self != NULL);

    if (clawt_task_is_finished(self))
        self->finished_at = at;
}

gint64
clawt_task_get_started_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->started_at;
}

/*
 * The longest a title may be, in bytes, cut on a character boundary.
 * Enough for a sentence; a list row that wraps is a list nobody scans.
 */
#define CLAWT_TASK_TITLE_MAX (120)

gchar *
clawt_task_title_from_prompt(const gchar *prompt)
{
    const gchar *start;
    const gchar *end;
    g_autofree gchar *line = NULL;

    if (prompt == NULL)
        return g_strdup("");

    /*
     * The first line that says anything.  A prompt that opens with a
     * blank line or a lone heading marker would otherwise be titled with
     * nothing, which reads as a task with no work in it.
     */
    start = prompt;

    while (*start != '\0') {
        const gchar *p = start;

        while (*p == ' ' || *p == '\t' || *p == '#' || *p == '*' ||
               *p == '-' || *p == '>')
            p++;

        end = strchr(p, '\n');

        if (end == NULL)
            end = p + strlen(p);

        if (end > p) {
            line = g_strndup(p, (gsize)(end - p));
            break;
        }

        if (*end == '\0')
            break;

        start = end + 1;
    }

    if (line == NULL)
        return g_strdup("");

    g_strstrip(line);

    return clawt_utf8_truncate(line, CLAWT_TASK_TITLE_MAX, FALSE);
}

const gchar *
clawt_task_get_title(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    /*
     * Derived on first read rather than at creation, so a task built
     * from JSON written before titles existed gets one too.
     */
    if (self->title == NULL)
        self->title = clawt_task_title_from_prompt(self->prompt);

    return self->title;
}

void
clawt_task_set_title(ClawtTask *self, const gchar *title)
{
    g_return_if_fail(self != NULL);

    g_free(self->title);
    self->title = (title != NULL && *title != '\0')
        ? clawt_utf8_truncate(title, CLAWT_TASK_TITLE_MAX, FALSE) : NULL;
}

/* Appends a phase report, dropping the oldest past the bound. */
static void
add_phase_mark(ClawtTask *self, ClawtTaskPhase phase, gint64 at)
{
    PhaseMark mark;

    if (self->phases == NULL)
        self->phases = g_array_new(FALSE, TRUE, sizeof(PhaseMark));

    mark.phase = phase;
    mark.at = at;
    g_array_append_val(self->phases, mark);

    while (self->phases->len > CLAWT_TASK_PHASES_KEPT)
        g_array_remove_index(self->phases, 0);
}

void
clawt_task_set_state(ClawtTask *self, ClawtTaskState state)
{
    gboolean changed;

    g_return_if_fail(self != NULL);

    changed = (self->state != state);

    /*
     * Closed as done after it stalled: that is when it finished, and what
     * lists the last day's work reads (VENTURE #1026).
     */
    if (self->state == CLAWT_TASK_STALLED && state == CLAWT_TASK_COMPLETED)
        self->finished_at = 0;

    self->state = state;

    /*
     * When it last moved, which is what "how long has this waited for a
     * verdict" and "how long since anything happened" are read from.
     * Only on a real change: a setter called with the state it already
     * has is not news.
     *
     * Going back to pending starts another attempt -- a retry, a review
     * sending it back, a release from a hold -- and the phase its
     * assignee reported described the last one, so it goes, with a mark
     * that says so for the timeline.
     */
    if (changed) {
        self->state_at = g_get_real_time() / G_USEC_PER_SEC;
        self->stuck_since = 0;

        if (state == CLAWT_TASK_PENDING &&
            self->phase != CLAWT_TASK_PHASE_NONE) {
            self->phase = CLAWT_TASK_PHASE_NONE;
            self->phase_at = self->state_at;
            add_phase_mark(self, CLAWT_TASK_PHASE_NONE, self->state_at);
        }
    }

    /*
     * When somebody first picked it up.  Once: a retry is the same task
     * on its second attempt, and the first start is when it began.
     */
    if (state == CLAWT_TASK_RUNNING && self->started_at == 0)
        self->started_at = g_get_real_time() / G_USEC_PER_SEC;

    /*
     * Stamped once, when the task reaches a state it will not leave.  A
     * finish time that moved would make "how long did this take" unanswerable.
     */
    if (clawt_task_is_finished(self) && self->finished_at == 0)
        self->finished_at = g_get_real_time() / G_USEC_PER_SEC;

    /*
     * It needs nobody any more.  Left there, the mark outlived the agent's
     * absence, and once the task was retried it read as an agent that had
     * only now come back (#1034).
     */
    if (clawt_task_is_finished(self))
        clawt_task_set_missing(self, NULL, 0);
}

void
clawt_task_set_depth(ClawtTask *self, gint depth)
{
    g_return_if_fail(self != NULL);
    self->depth = depth;
}

/* ── Phase, and the times the board reads (0.78.0) ───────────────── */

ClawtTaskPhase
clawt_task_get_phase(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_TASK_PHASE_NONE);
    return self->phase;
}

gint64
clawt_task_get_phase_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->phase_at;
}

gboolean
clawt_task_set_phase(ClawtTask *self, ClawtTaskPhase phase, gint64 at)
{
    g_return_val_if_fail(self != NULL, FALSE);

    /*
     * The same phase again is not a new report: a progress note that
     * repeats "gating" must not move the time the gating began, which is
     * what the timeline measures from.
     */
    if (self->phase == phase)
        return FALSE;

    if (at <= 0)
        at = g_get_real_time() / G_USEC_PER_SEC;

    self->phase = phase;
    self->phase_at = at;
    add_phase_mark(self, phase, at);

    return TRUE;
}

guint
clawt_task_get_phase_count(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->phases != NULL ? self->phases->len : 0;
}

ClawtTaskPhase
clawt_task_get_phase_nth(ClawtTask *self, guint index, gint64 *at)
{
    PhaseMark *mark;

    g_return_val_if_fail(self != NULL, CLAWT_TASK_PHASE_NONE);

    if (self->phases == NULL || index >= self->phases->len) {
        if (at != NULL)
            *at = 0;
        return CLAWT_TASK_PHASE_NONE;
    }

    mark = &g_array_index(self->phases, PhaseMark, index);

    if (at != NULL)
        *at = mark->at;

    return mark->phase;
}

gint64
clawt_task_get_state_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->state_at;
}

void
clawt_task_set_state_at(ClawtTask *self, gint64 at)
{
    g_return_if_fail(self != NULL);
    self->state_at = at;
}

gint64
clawt_task_get_progress_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->progress_at;
}

void
clawt_task_set_progress_at(ClawtTask *self, gint64 at)
{
    g_return_if_fail(self != NULL);
    self->progress_at = at;
}

gint64
clawt_task_get_reported_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->reported_at;
}

void
clawt_task_set_reported_at(ClawtTask *self, gint64 at)
{
    g_return_if_fail(self != NULL);
    self->reported_at = at;
}

gint64
clawt_task_get_activity_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->activity_at;
}

void
clawt_task_note_activity(ClawtTask *self, gint64 at)
{
    g_return_if_fail(self != NULL);

    /* A step taken since the stall began is the task moving again. */
    if (self->stuck_since > 0 && at >= self->stuck_since)
        self->stuck_since = 0;

    /* Steps can arrive out of order; the latest is the one that counts. */
    if (at > self->activity_at)
        self->activity_at = at;
}

const gchar *
clawt_task_get_missing_agent(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->missing_agent;
}

gint64
clawt_task_get_missing_since(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->missing_since;
}

void
clawt_task_set_missing(ClawtTask *self, const gchar *agent_id, gint64 since)
{
    gchar *copy;

    g_return_if_fail(self != NULL);

    copy = g_strdup(agent_id);
    g_free(self->missing_agent);
    self->missing_agent = copy;
    self->missing_since = (agent_id != NULL) ? since : 0;
}

gchar *
clawt_task_dup_missing_note(ClawtTask *self)
{
    const gchar *who;

    g_return_val_if_fail(self != NULL, NULL);

    who = self->missing_agent;
    if (who == NULL || clawt_task_is_finished(self))
        return NULL;

    /* Read against who it needs now: it may have moved on since. */
    if (g_strcmp0(who, self->assignee) == 0)
        return g_strdup_printf("%s is not in the fleet, so nobody is working "
                               "on this", who);
    if (g_strcmp0(who, self->waiting_on) == 0)
        return g_strdup_printf("it waits on %s, who is not in the fleet",
                               who);
    if (g_strcmp0(who, self->reviewer) == 0)
        return g_strdup_printf("%s, who is to review it, is not in the fleet",
                               who);

    return NULL;
}

gint64
clawt_task_get_stuck_since(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->stuck_since;
}

void
clawt_task_set_stuck_since(ClawtTask *self, gint64 since)
{
    g_return_if_fail(self != NULL);
    self->stuck_since = since;
}

guint
clawt_task_get_stuck_nudges(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->stuck_nudges;
}

void
clawt_task_set_stuck_nudges(ClawtTask *self, guint nudges)
{
    g_return_if_fail(self != NULL);
    self->stuck_nudges = nudges;
}

gchar *
clawt_task_stuck_label(gint64 stuck_since, gint64 now)
{
    if (stuck_since <= 0)
        return NULL;

    return g_strdup_printf("stuck %" G_GINT64_FORMAT "m",
                           MAX(now - stuck_since, 0) / 60);
}

gint64
clawt_task_get_last_sign_of_life(ClawtTask *self)
{
    gint64 last;

    g_return_val_if_fail(self != NULL, 0);

    /*
     * Every one of these is the task, or its assignee on it, doing
     * something somebody could see: made, started, moved, reported on,
     * or a streamed step.  A phase report is a report too.
     */
    last = self->created_at;
    last = MAX(last, self->started_at);
    last = MAX(last, self->state_at);
    last = MAX(last, self->progress_at);
    last = MAX(last, self->phase_at);
    last = MAX(last, self->activity_at);

    return last;
}

const gchar *
clawt_task_phase_to_nick(ClawtTaskPhase phase)
{
    return clawt_enum_to_nick(CLAWT_TYPE_TASK_PHASE, phase);
}

gboolean
clawt_task_phase_parse(const gchar     *nick,
                       ClawtTaskPhase  *phase,
                       GError         **error)
{
    gint value = CLAWT_TASK_PHASE_NONE;

    /*
     * `none` is refused as well as anything unknown: a phase is reported,
     * and clearing one is the task going back to pending, not something
     * an agent says.  The message lists what is accepted, because the
     * agent reading it has to try again with one of them.
     */
    if (nick == NULL ||
        !clawt_enum_from_nick(CLAWT_TYPE_TASK_PHASE, nick, &value) ||
        value == CLAWT_TASK_PHASE_NONE) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a phase; use one of planning, delegated, "
                    "reviewing, gating, landing or blocked",
                    nick != NULL ? nick : "");
        return FALSE;
    }

    if (phase != NULL)
        *phase = (ClawtTaskPhase)value;

    return TRUE;
}

GPtrArray *
clawt_task_get_owner_history(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->owners;
}

gboolean
clawt_task_has_left(ClawtTask *self, const gchar *agent_id)
{
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);

    if (agent_id == NULL || g_strcmp0(self->assignee, agent_id) == 0)
        return FALSE;

    for (i = 0; self->owners != NULL && i < self->owners->len; i++)
        if (g_strcmp0(g_ptr_array_index(self->owners, i), agent_id) == 0)
            return TRUE;

    return FALSE;
}

guint
clawt_task_get_owner_round(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 1);

    return (self->owners != NULL) ? MAX(self->owners->len, 1) : 1;
}

gboolean
clawt_task_transfer_owner(ClawtTask *self, const gchar *new_owner)
{
    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(new_owner != NULL, FALSE);

    /*
     * Handing a task to whoever already has it is not a move.  Recorded
     * as one it would read as a round trip that never happened, and a
     * chief reading its own history would conclude the work had bounced.
     */
    if (g_strcmp0(self->assignee, new_owner) == 0)
        return FALSE;

    /*
     * Whoever it waits on was asked by the owner it had then, and answers
     * that agent.  Matched on the new owner, the answer ended no wait and
     * the task stayed blocked for good (#1020).
     */
    if (self->waiting_on != NULL && self->asked_by == NULL)
        self->asked_by = g_strdup(self->assignee);
    if (g_strcmp0(self->asked_by, new_owner) == 0)
        g_clear_pointer(&self->asked_by, g_free);

    g_free(self->assignee);
    self->assignee = g_strdup(new_owner);
    self->stuck_since = 0;

    g_ptr_array_add(self->owners, g_strdup(new_owner));

    return TRUE;
}

/* @field made @to when it is @from; whether it was. */
static gboolean
rename_field(gchar **field, const gchar *from, const gchar *to)
{
    if (g_strcmp0(*field, from) != 0)
        return FALSE;

    g_free(*field);
    *field = g_strdup(to);
    return TRUE;
}

/* @field's room id, as it reads once @from is @to; whether it changed. */
static gboolean
rename_room(gchar **field, const gchar *from, const gchar *to)
{
    gchar *renamed = clawt_room_id_rename_agent(*field, from, to);

    if (renamed == NULL)
        return FALSE;

    g_free(*field);
    *field = renamed;
    return TRUE;
}

/* @field with @from in front of it, or all of it, made @to. */
static gboolean
move_path(gchar **field, const gchar *from, const gchar *to)
{
    gchar *moved;

    if (*field == NULL || !g_str_has_prefix(*field, from) ||
        ((*field)[strlen(from)] != '/' && (*field)[strlen(from)] != '\0'))
        return FALSE;

    moved = g_strconcat(to, *field + strlen(from), NULL);
    g_free(*field);
    *field = moved;
    return TRUE;
}

gboolean
clawt_task_rename_agent(ClawtTask *self, const gchar *from, const gchar *to)
{
    gboolean changed = FALSE;
    guint i;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(from != NULL, FALSE);
    g_return_val_if_fail(to != NULL, FALSE);

    changed |= rename_field(&self->origin, from, to);
    changed |= rename_field(&self->assignee, from, to);
    changed |= rename_field(&self->reviewer, from, to);
    changed |= rename_field(&self->waiting_on, from, to);
    changed |= rename_field(&self->asked_by, from, to);
    changed |= rename_field(&self->cancelled_by, from, to);
    changed |= rename_field(&self->retried_by, from, to);
    changed |= rename_field(&self->stopped_by, from, to);
    changed |= rename_field(&self->missing_agent, from, to);
    changed |= rename_room(&self->room, from, to);
    changed |= rename_room(&self->thread_room, from, to);
    changed |= rename_room(&self->stalled_room, from, to);

    for (i = 0; self->owners != NULL && i < self->owners->len; i++)
        changed |= rename_field((gchar **)&g_ptr_array_index(self->owners, i),
                                from, to);

    /* "PARTY: question", as clawt_task_manager_note_unasked() writes it. */
    if (self->unasked != NULL && g_str_has_prefix(self->unasked, from) &&
        self->unasked[strlen(from)] == ':') {
        gchar *unasked = g_strconcat(to, self->unasked + strlen(from), NULL);

        g_free(self->unasked);
        self->unasked = unasked;
        changed = TRUE;
    }

    /*
     * A shared computer shows each workspace under its agent's id,
     * wherever it is on the host.
     */
    {
        g_autofree gchar *shared_from = g_build_filename(
            CLAWT_SHARED_WORKSPACES_ROOT, from, NULL);
        g_autofree gchar *shared_to = g_build_filename(
            CLAWT_SHARED_WORKSPACES_ROOT, to, NULL);

        changed |= move_path(&self->checkout_guest, shared_from, shared_to);
    }

    return changed;
}

gboolean
clawt_task_move_workspace(ClawtTask *self, const gchar *from,
                          const gchar *to)
{
    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(from != NULL && to != NULL, FALSE);

    return move_path(&self->checkout_path, from, to);
}

gboolean
clawt_task_is_finished(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, TRUE);

    return clawt_task_state_is_finished(self->state);
}

const gchar *
clawt_task_state_tone(ClawtTaskState state)
{
    /*
     * No `default:`, deliberately. -Wswitch then names a state nobody
     * classified -- a warning rather than an error, since this tree does
     * not build with -Werror, so the zero-warning rule is what makes it
     * stop somebody; tests/test-task.c is what actually goes red.
     *
     * Worth the belt and the braces, because the string comparison this
     * replaces named two nicknames the enum has never had, and both
     * clients rendered the result without complaint.
     */
    switch (state) {
    case CLAWT_TASK_COMPLETED:
        return "good";

    case CLAWT_TASK_FAILED:
    case CLAWT_TASK_CANCELLED:
        return "bad";

    case CLAWT_TASK_STALLED:
        return "warn";

    case CLAWT_TASK_RUNNING:
    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_NOT_CHOSEN:
        return "info";

    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_AWAITING_PICK:
        return "warn";

    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_UNASSIGNED:
        return "neutral";

    case CLAWT_TASK_CHOSEN:
        return "good";
    }

    /*
     * Only reachable from an integer cast to the type, which is a
     * programming error rather than a state.
     */
    g_return_val_if_reached("neutral");
}

void
clawt_task_set_thread_room(ClawtTask *self, const gchar *room)
{
    g_return_if_fail(self != NULL);

    g_free(self->thread_room);
    self->thread_room = (room != NULL && *room != '\0') ? g_strdup(room) : NULL;
}

void
clawt_task_set_request_message(ClawtTask *self, const gchar *message_id)
{
    g_return_if_fail(self != NULL);

    g_free(self->request_message);
    self->request_message = (message_id != NULL && *message_id != '\0')
        ? g_strdup(message_id) : NULL;
}

void
clawt_task_set_remote(ClawtTask *self, const gchar *peer, const gchar *task_id)
{
    g_return_if_fail(self != NULL);

    g_free(self->remote_peer);
    self->remote_peer = (peer != NULL && *peer != '\0') ? g_strdup(peer) : NULL;
    g_free(self->remote_task);
    self->remote_task = (task_id != NULL && *task_id != '\0') ? g_strdup(task_id) : NULL;
}

gboolean
clawt_task_get_consult(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->consult;
}

void
clawt_task_set_consult(ClawtTask *self, gboolean consult)
{
    g_return_if_fail(self != NULL);

    self->consult = consult;
}

gchar *
clawt_task_thread_summary(const gchar *thread_room)
{
    if (thread_room == NULL || *thread_room == '\0')
        return NULL;

    return g_strdup_printf("runs in its own room, %s", thread_room);
}

const gchar *
clawt_task_consult_label(void)
{
    /* The chat says the same word for the same thing. */
    return clawt_message_consult_label(CLAWT_CONSULT_ASKED);
}

gboolean
clawt_task_state_is_retryable(ClawtTaskState state)
{
    /* Every state named, no default: -Wswitch catches the next one. */
    switch (state) {
    case CLAWT_TASK_FAILED:
    case CLAWT_TASK_STALLED:
        return TRUE;

    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_RUNNING:
    case CLAWT_TASK_COMPLETED:
    case CLAWT_TASK_CANCELLED:
    case CLAWT_TASK_UNASSIGNED:
    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_AWAITING_PICK:
    case CLAWT_TASK_CHOSEN:
    case CLAWT_TASK_NOT_CHOSEN:
        return FALSE;
    }

    return FALSE;
}

gboolean
clawt_task_json_retryable(JsonObject *task)
{
    gint state = 0;

    g_return_val_if_fail(task != NULL, FALSE);

    if (json_object_has_member(task, "retryable"))
        return clawt_ipc_payload_boolean(task, "retryable", FALSE);

    return clawt_enum_from_nick(CLAWT_TYPE_TASK_STATE,
                                clawt_ipc_payload_string(task, "state"),
                                &state) &&
           clawt_task_state_is_retryable((ClawtTaskState)state);
}

gboolean
clawt_task_state_is_finished(ClawtTaskState state)
{
    /* Every state named, no default: -Wswitch catches the next one. */
    switch (state) {
    case CLAWT_TASK_COMPLETED:
    case CLAWT_TASK_FAILED:
    case CLAWT_TASK_CANCELLED:
    case CLAWT_TASK_STALLED:
    case CLAWT_TASK_CHOSEN:
    case CLAWT_TASK_NOT_CHOSEN:
        return TRUE;

    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_RUNNING:
    case CLAWT_TASK_UNASSIGNED:
    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_AWAITING_PICK:
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_task_state_is_success(ClawtTaskState state)
{
    /* Every state named, no default: -Wswitch catches the next one. */
    switch (state) {
    case CLAWT_TASK_COMPLETED:
    case CLAWT_TASK_CHOSEN:
        return TRUE;

    case CLAWT_TASK_FAILED:
    case CLAWT_TASK_CANCELLED:
    case CLAWT_TASK_STALLED:
    case CLAWT_TASK_NOT_CHOSEN:
    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_RUNNING:
    case CLAWT_TASK_UNASSIGNED:
    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_AWAITING_PICK:
        return FALSE;
    }

    return FALSE;
}

gboolean
clawt_task_state_is_active(ClawtTaskState state)
{
    /*
     * Handed to its assignee and theirs to move: the states a turn can
     * be working on.  Not the three that wait on somebody else -- a
     * backlog item, a task held for its blockers, a result being
     * checked -- which no turn timeout, crash or idle continuation is
     * about.
     */
    switch (state) {
    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_RUNNING:
        return TRUE;

    case CLAWT_TASK_COMPLETED:
    case CLAWT_TASK_FAILED:
    case CLAWT_TASK_CANCELLED:
    case CLAWT_TASK_STALLED:
    case CLAWT_TASK_UNASSIGNED:
    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_AWAITING_PICK:
    case CLAWT_TASK_CHOSEN:
    case CLAWT_TASK_NOT_CHOSEN:
        return FALSE;
    }

    return FALSE;
}

gboolean
clawt_task_state_is_cancellable(ClawtTaskState state)
{
    /*
     * Anything that has not ended, and a stalled task: clawtilla stopped
     * that one, nobody finished it, and it waits for its delegator to
     * retry it or call it off (VENTURE #921).  Every state named, no
     * default: -Wswitch catches the next one.
     */
    switch (state) {
    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_RUNNING:
    case CLAWT_TASK_STALLED:
    case CLAWT_TASK_UNASSIGNED:
    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_AWAITING_PICK:
        return TRUE;

    case CLAWT_TASK_COMPLETED:
    case CLAWT_TASK_FAILED:
    case CLAWT_TASK_CANCELLED:
    case CLAWT_TASK_CHOSEN:
    case CLAWT_TASK_NOT_CHOSEN:
        return FALSE;
    }

    return FALSE;
}

gboolean
clawt_task_state_nick_is_cancellable(const gchar *nick)
{
    gint value;

    if (nick == NULL ||
        !clawt_enum_from_nick(CLAWT_TYPE_TASK_STATE, nick, &value))
        return FALSE;

    return clawt_task_state_is_cancellable((ClawtTaskState)value);
}

/* ── Saving and restoring ────────────────────────────────────────── */

/*
 * Every field, by name.  The member names are the store's on-disk
 * format, so they are spelled once here and never renamed: a field
 * added later is a new member, and a task saved before it existed reads
 * it as absent -- the zero value, which every field is written to mean
 * "never set".
 */
static void
add_string(JsonBuilder *builder, const gchar *name, const gchar *value)
{
    if (value == NULL)
        return;

    json_builder_set_member_name(builder, name);
    json_builder_add_string_value(builder, value);
}

static void
add_strv(JsonBuilder *builder, const gchar *name, gchar **values)
{
    guint i;

    if (values == NULL)
        return;

    json_builder_set_member_name(builder, name);
    json_builder_begin_array(builder);
    for (i = 0; values[i] != NULL; i++)
        json_builder_add_string_value(builder, values[i]);
    json_builder_end_array(builder);
}

static void
add_int(JsonBuilder *builder, const gchar *name, gint64 value)
{
    json_builder_set_member_name(builder, name);
    json_builder_add_int_value(builder, value);
}

static void
add_bool(JsonBuilder *builder, const gchar *name, gboolean value)
{
    json_builder_set_member_name(builder, name);
    json_builder_add_boolean_value(builder, value);
}

JsonNode *
clawt_task_to_json(ClawtTask *self)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    json_builder_begin_object(builder);

    add_string(builder, "id", self->id);
    add_string(builder, "origin", self->origin);
    add_string(builder, "assignee", self->assignee);
    add_string(builder, "prompt", self->prompt);
    add_string(builder, "result", self->result);
    add_string(builder, "room", self->room);
    add_string(builder, "parent_id", self->parent_id);
    add_string(builder, "reason", self->reason);
    add_string(builder, "model", self->model);
    add_string(builder, "session_key", self->session_key);
    add_string(builder, "title", self->title);
    add_string(builder, "reviewer", self->reviewer);
    add_int(builder, "review_round", self->review_round);
    add_string(builder, "project", self->project);
    add_string(builder, "project_brief", self->project_brief);
    if (self->checkout_mode != CLAWT_CHECKOUT_NONE) {
        add_string(builder, "checkout_repo", self->checkout_repo);
        add_string(builder, "checkout_path", self->checkout_path);
        add_string(builder, "checkout_branch", self->checkout_branch);
        add_string(builder, "checkout_base", self->checkout_base);
        add_string(builder, "checkout_guest", self->checkout_guest);
        add_string(builder, "checkout_mode",
                   clawt_enum_to_nick(CLAWT_TYPE_CHECKOUT_MODE,
                                      self->checkout_mode));
    }
    add_string(builder, "thread_room", self->thread_room);
    add_string(builder, "request_message", self->request_message);
    add_string(builder, "remote_peer", self->remote_peer);
    add_string(builder, "remote_task", self->remote_task);
    add_string(builder, "progress_note", self->progress_note);
    add_string(builder, "waiting_on", self->waiting_on);
    add_string(builder, "question", self->question);
    add_string(builder, "asked_by", self->asked_by);
    add_string(builder, "cancelled_by", self->cancelled_by);
    add_string(builder, "retried_by", self->retried_by);
    add_string(builder, "stopped_by", self->stopped_by);
    add_string(builder, "missing_agent", self->missing_agent);
    if (self->missing_since != 0)
        add_int(builder, "missing_since", self->missing_since);
    add_string(builder, "stalled_room", self->stalled_room);
    add_string(builder, "unasked", self->unasked);

    add_bool(builder, "consult", self->consult);
    add_bool(builder, "holds_completion", self->holds_completion);
    add_bool(builder, "result_inferred", self->result_inferred);
    add_bool(builder, "review_inferred", self->review_inferred);
    add_bool(builder, "retried_after_restart", self->retried_after_restart);

    add_int(builder, "retries", self->retries);
    add_int(builder, "depth", self->depth);
    add_int(builder, "created_at", self->created_at);
    add_int(builder, "started_at", self->started_at);
    add_int(builder, "finished_at", self->finished_at);
    add_int(builder, "state_at", self->state_at);
    add_int(builder, "progress_at", self->progress_at);
    add_int(builder, "reported_at", self->reported_at);
    add_int(builder, "kept_open_at", self->kept_open_at);
    if (self->stuck_nudges > 0)
        add_int(builder, "stuck_nudges", self->stuck_nudges);

    /* By nickname, so the file survives the enum being reordered. */
    json_builder_set_member_name(builder, "state");
    json_builder_add_string_value(builder,
        clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE, self->state));

    /*
     * The phase and its reports (0.78.0), by nickname like the state.
     * Left out entirely for a task nobody reported a phase on, which is
     * most of them, so their rows read as they always did.
     */
    if (self->phase != CLAWT_TASK_PHASE_NONE)
        add_string(builder, "phase", clawt_task_phase_to_nick(self->phase));
    if (self->phase_at != 0)
        add_int(builder, "phase_at", self->phase_at);

    if (self->phases != NULL && self->phases->len > 0) {
        json_builder_set_member_name(builder, "phases");
        json_builder_begin_array(builder);

        for (i = 0; i < self->phases->len; i++) {
            PhaseMark *mark = &g_array_index(self->phases, PhaseMark, i);

            json_builder_begin_object(builder);
            add_string(builder, "phase", clawt_task_phase_to_nick(mark->phase));
            add_int(builder, "at", mark->at);
            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);
    }

    json_builder_set_member_name(builder, "owners");
    json_builder_begin_array(builder);

    for (i = 0; self->owners != NULL && i < self->owners->len; i++)
        json_builder_add_string_value(builder,
                                      g_ptr_array_index(self->owners, i));

    json_builder_end_array(builder);

    /*
     * Best-of, only when set.  A task that is neither a group nor a
     * candidate writes nothing here, so a row from before this existed
     * round-trips as the same row.
     */
    if (self->best_of)
        add_bool(builder, "best_of", TRUE);
    if (self->candidate_index >= 0)
        add_int(builder, "candidate_index", self->candidate_index);
    add_string(builder, "group_id", self->group_id);
    if (self->best_of_count > 0)
        add_int(builder, "best_of_count", self->best_of_count);
    if (self->auto_pick)
        add_bool(builder, "auto_pick", TRUE);
    if (self->deadline_at != 0)
        add_int(builder, "deadline_at", self->deadline_at);
    if (self->deadline_seconds > 0)
        add_int(builder, "deadline_seconds", self->deadline_seconds);
    add_string(builder, "rank_order", self->rank_order);
    add_string(builder, "rank_pick", self->rank_pick);
    add_string(builder, "rank_reasons", self->rank_reasons);
    add_string(builder, "rank_merge", self->rank_merge);
    add_string(builder, "pinned_base", self->pinned_base);
    add_strv(builder, "tags", self->tags);
    if (self->rank_sent)
        add_bool(builder, "rank_sent", TRUE);
    if (self->from_cli)
        add_bool(builder, "from_cli", TRUE);

    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

static gchar *
dup_member(JsonObject *object, const gchar *name)
{
    JsonNode *node = json_object_get_member(object, name);

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;

    return g_strdup(json_node_get_string(node));
}

static gchar **
tag_set_member(JsonObject *object, const gchar *name)
{
    JsonNode *node = json_object_get_member(object, name);
    g_autoptr(GPtrArray) values = g_ptr_array_new();
    JsonArray *array;
    guint i;

    if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
        return NULL;

    array = json_node_get_array(node);
    for (i = 0; i < json_array_get_length(array); i++) {
        JsonNode *element = json_array_get_element(array, i);

        if (JSON_NODE_HOLDS_VALUE(element) &&
            json_node_get_value_type(element) == G_TYPE_STRING)
            g_ptr_array_add(values, (gpointer)json_node_get_string(element));
    }
    g_ptr_array_add(values, NULL);

    return clawt_usage_tag_set_new((const gchar *const *)values->pdata);
}

static gint64
int_member(JsonObject *object, const gchar *name)
{
    JsonNode *node = json_object_get_member(object, name);

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
        return 0;

    return json_node_get_int(node);
}

static gboolean
bool_member(JsonObject *object, const gchar *name)
{
    JsonNode *node = json_object_get_member(object, name);

    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_BOOLEAN)
        return FALSE;

    return json_node_get_boolean(node);
}

ClawtTask *
clawt_task_new_from_json(JsonNode *node, GError **error)
{
    JsonObject *object;
    ClawtTask *self;
    g_autofree gchar *state = NULL;
    gint state_value = CLAWT_TASK_FAILED;
    JsonArray *owners;
    guint i;

    if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "a saved task is not a JSON object");
        return NULL;
    }

    object = json_node_get_object(node);

    /*
     * The two fields without which there is no task: a row with no id
     * cannot be found again, and one with no prompt says nothing about
     * what was asked.  Refused rather than repaired, so the caller can
     * name the row and skip it.
     */
    if (!json_object_has_member(object, "id") ||
        !json_object_has_member(object, "prompt")) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "a saved task has no id or no prompt");
        return NULL;
    }

    self = g_new0(ClawtTask, 1);
    self->ref_count = 1;

    self->id = dup_member(object, "id");
    self->origin = dup_member(object, "origin");
    self->assignee = dup_member(object, "assignee");
    self->prompt = dup_member(object, "prompt");
    self->result = dup_member(object, "result");
    self->room = dup_member(object, "room");
    self->parent_id = dup_member(object, "parent_id");
    self->reason = dup_member(object, "reason");
    self->model = dup_member(object, "model");
    self->session_key = dup_member(object, "session_key");
    self->title = dup_member(object, "title");
    self->reviewer = dup_member(object, "reviewer");
    self->checkout_repo = dup_member(object, "checkout_repo");
    self->checkout_path = dup_member(object, "checkout_path");
    self->checkout_branch = dup_member(object, "checkout_branch");
    self->checkout_base = dup_member(object, "checkout_base");
    self->checkout_guest = dup_member(object, "checkout_guest");
    self->project = dup_member(object, "project");
    self->project_brief = dup_member(object, "project_brief");
    {
        g_autofree gchar *mode = dup_member(object, "checkout_mode");
        gint value = CLAWT_CHECKOUT_NONE;

        if (mode != NULL &&
            clawt_enum_from_nick(CLAWT_TYPE_CHECKOUT_MODE, mode, &value))
            self->checkout_mode = (ClawtCheckoutMode)value;
    }
    self->review_round = (guint)MAX(int_member(object, "review_round"), 0);
    self->thread_room = dup_member(object, "thread_room");
    self->request_message = dup_member(object, "request_message");
    self->remote_peer = dup_member(object, "remote_peer");
    self->remote_task = dup_member(object, "remote_task");
    self->progress_note = dup_member(object, "progress_note");
    self->waiting_on = dup_member(object, "waiting_on");
    self->question = dup_member(object, "question");
    self->asked_by = dup_member(object, "asked_by");
    self->cancelled_by = dup_member(object, "cancelled_by");
    self->retried_by = dup_member(object, "retried_by");
    self->stopped_by = dup_member(object, "stopped_by");
    self->missing_agent = dup_member(object, "missing_agent");
    self->missing_since = int_member(object, "missing_since");
    self->stalled_room = dup_member(object, "stalled_room");
    self->unasked = dup_member(object, "unasked");

    self->consult = bool_member(object, "consult");
    self->holds_completion = bool_member(object, "holds_completion");
    self->result_inferred = bool_member(object, "result_inferred");
    self->review_inferred = bool_member(object, "review_inferred");
    self->retried_after_restart = bool_member(object,
                                              "retried_after_restart");

    self->retries = (guint)MAX(int_member(object, "retries"), 0);
    self->depth = (gint)int_member(object, "depth");
    self->created_at = int_member(object, "created_at");
    self->started_at = int_member(object, "started_at");
    self->finished_at = int_member(object, "finished_at");
    self->progress_at = int_member(object, "progress_at");
    self->reported_at = int_member(object, "reported_at");
    self->kept_open_at = int_member(object, "kept_open_at");
    self->stuck_nudges = (guint)CLAMP(int_member(object, "stuck_nudges"), 0,
                                      (gint64)G_MAXUINT);

    /*
     * When the state last moved.  A task saved before 0.78.0 has none:
     * the latest of the times it does have is the best that can be said,
     * and it is never later than the truth.
     */
    self->state_at = int_member(object, "state_at");
    if (self->state_at == 0)
        self->state_at = MAX(self->created_at,
                             MAX(self->started_at, self->finished_at));

    /*
     * The phase and its reports.  An unknown nickname -- a later build's
     * phase -- reads as none rather than failing the task: a phase only
     * decides where a card is drawn.
     */
    {
        g_autofree gchar *phase = dup_member(object, "phase");
        gint value = CLAWT_TASK_PHASE_NONE;
        JsonArray *marks = json_object_has_member(object, "phases") &&
                           JSON_NODE_HOLDS_ARRAY(json_object_get_member(
                               object, "phases"))
            ? json_object_get_array_member(object, "phases") : NULL;

        if (phase != NULL &&
            clawt_enum_from_nick(CLAWT_TYPE_TASK_PHASE, phase, &value))
            self->phase = (ClawtTaskPhase)value;

        self->phase_at = int_member(object, "phase_at");
        self->phases = g_array_new(FALSE, TRUE, sizeof(PhaseMark));

        for (i = 0; marks != NULL && i < json_array_get_length(marks); i++) {
            JsonNode *element = json_array_get_element(marks, i);
            g_autofree gchar *nick = NULL;
            gint mark = CLAWT_TASK_PHASE_NONE;

            if (!JSON_NODE_HOLDS_OBJECT(element))
                continue;

            nick = dup_member(json_node_get_object(element), "phase");

            if (nick == NULL ||
                !clawt_enum_from_nick(CLAWT_TYPE_TASK_PHASE, nick, &mark))
                continue;

            add_phase_mark(self, (ClawtTaskPhase)mark,
                           int_member(json_node_get_object(element), "at"));
        }
    }

    /*
     * A state this build does not know is read as failed, said once:
     * a task restored as "pending" from a nickname nobody recognises
     * would be work that runs again.  Failed is the state a person can
     * look at and retry.
     */
    state = dup_member(object, "state");

    if (state == NULL ||
        !clawt_enum_from_nick(CLAWT_TYPE_TASK_STATE, state, &state_value)) {
        g_warning("task %s: saved state '%s' is not one this build knows; "
                  "reading it as failed", self->id,
                  state != NULL ? state : "(none)");
        state_value = CLAWT_TASK_FAILED;
    }

    self->state = (ClawtTaskState)state_value;

    /* One saved before the mark went with the ending. */
    if (clawt_task_is_finished(self))
        clawt_task_set_missing(self, NULL, 0);

    if (self->session_key == NULL)
        self->session_key = g_strdup_printf("clawtilla-task-%s", self->id);

    self->owners = g_ptr_array_new_with_free_func(g_free);
    owners = json_object_has_member(object, "owners")
        ? json_object_get_array_member(object, "owners") : NULL;

    for (i = 0; owners != NULL && i < json_array_get_length(owners); i++) {
        const gchar *owner = json_array_get_string_element(owners, i);

        if (owner != NULL)
            g_ptr_array_add(self->owners, g_strdup(owner));
    }

    /*
     * Absent means "not a candidate".  0 is a real index, so the zero
     * g_new0 left here is wrong until the member is read, or confirmed
     * missing.
     */
    self->candidate_index = -1;
    if (json_object_has_member(object, "candidate_index"))
        self->candidate_index = (gint)int_member(object, "candidate_index");
    self->group_id = dup_member(object, "group_id");
    self->best_of = bool_member(object, "best_of");
    self->best_of_count = (gint)MAX(int_member(object, "best_of_count"), 0);
    self->auto_pick = bool_member(object, "auto_pick");
    self->deadline_at = int_member(object, "deadline_at");
    self->deadline_seconds = (gint)MAX(int_member(object, "deadline_seconds"),
                                       0);
    self->rank_order = dup_member(object, "rank_order");
    self->rank_pick = dup_member(object, "rank_pick");
    self->rank_reasons = dup_member(object, "rank_reasons");
    self->rank_merge = dup_member(object, "rank_merge");
    self->pinned_base = dup_member(object, "pinned_base");
    self->rank_sent = bool_member(object, "rank_sent");
    self->from_cli = bool_member(object, "from_cli");

    self->tags = tag_set_member(object, "tags");

    /* The history's last entry is the assignee, by the type's own rule. */
    if (self->assignee != NULL &&
        (self->owners->len == 0 ||
         g_strcmp0(g_ptr_array_index(self->owners, self->owners->len - 1),
                   self->assignee) != 0))
        g_ptr_array_add(self->owners, g_strdup(self->assignee));

    return self;
}

JsonNode *
clawt_task_build_held_delivery(const gchar *via,
                             const gchar *from,
                             const gchar *target,
                             const gchar *body,
                             gint         depth,
                             gint         priority,
                             const gchar *turn_room)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    g_return_val_if_fail(via != NULL && from != NULL, NULL);
    g_return_val_if_fail(target != NULL && body != NULL, NULL);

    json_builder_begin_object(builder);
    add_string(builder, "via", via);
    add_string(builder, "from", from);
    add_string(builder, "target", target);
    add_string(builder, "body", body);
    add_int(builder, "depth", depth);
    add_int(builder, "priority", priority);
    add_string(builder, "turn_room", turn_room);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

gchar *
clawt_task_waiting_caption(JsonArray *waiting_on)
{
    g_autoptr(GString) out = g_string_new("waiting for ");
    guint n = (waiting_on != NULL) ? json_array_get_length(waiting_on) : 0;
    guint i;

    if (n == 0)
        return g_strdup("");

    /* Three named, the rest counted: a row is one line. */
    for (i = 0; i < n && i < 3; i++)
        g_string_append_printf(out, "%s%s", i > 0 ? ", " : "",
                               json_array_get_string_element(waiting_on, i));

    if (n > 3)
        g_string_append_printf(out, " and %u more", n - 3);

    g_string_append(out, " to complete");
    return g_string_free(g_steal_pointer(&out), FALSE);
}

/* The most of a question a row's one line shows, in characters. */
#define WAITS_QUESTION_MAX (160)

gchar *
clawt_task_waits_caption(JsonObject *task)
{
    JsonNode *on = (task != NULL)
        ? json_object_get_member(task, "waiting_on") : NULL;
    const gchar *question;
    g_autofree gchar *line = NULL;
    g_autofree gchar *cut = NULL;

    if (on == NULL)
        return g_strdup("");

    if (JSON_NODE_HOLDS_ARRAY(on))
        return clawt_task_waiting_caption(json_node_get_array(on));

    if (!JSON_NODE_HOLDS_VALUE(on) ||
        json_node_get_value_type(on) != G_TYPE_STRING ||
        *json_node_get_string(on) == '\0')
        return g_strdup("");

    question = clawt_ipc_payload_string(task, "question");

    if (question == NULL || *question == '\0')
        return g_strdup_printf("waiting on %s", json_node_get_string(on));

    line = g_strstrip(g_strdelimit(g_strdup(question), "\r\n\t", ' '));

    if (g_utf8_strlen(line, -1) > WAITS_QUESTION_MAX)
        cut = g_utf8_substring(line, 0, WAITS_QUESTION_MAX);

    return g_strdup_printf("waiting on %s: %s%s", json_node_get_string(on),
                           cut != NULL ? cut : line,
                           cut != NULL ? "\xe2\x80\xa6" : "");
}

const gchar *
clawt_task_get_reviewer(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->reviewer;
}

void
clawt_task_set_reviewer(ClawtTask *self, const gchar *reviewer)
{
    g_return_if_fail(self != NULL);

    g_free(self->reviewer);
    self->reviewer = (reviewer != NULL && *reviewer != '\0')
        ? g_strdup(reviewer) : NULL;
}

static void
set_owned_string(gchar **slot, const gchar *value)
{
    g_free(*slot);
    *slot = (value != NULL && *value != '\0') ? g_strdup(value) : NULL;
}

void
clawt_task_set_group_id(ClawtTask *self, const gchar *group_id)
{
    g_return_if_fail(self != NULL);
    set_owned_string(&self->group_id, group_id);
}

gint
clawt_task_get_candidate_index(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, -1);
    return self->candidate_index;
}

void
clawt_task_set_candidate_index(ClawtTask *self, gint index)
{
    g_return_if_fail(self != NULL);
    self->candidate_index = index;
}

gboolean
clawt_task_get_best_of(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);
    return self->best_of;
}

void
clawt_task_set_best_of(ClawtTask *self, gboolean best_of)
{
    g_return_if_fail(self != NULL);
    self->best_of = best_of;
}

gint
clawt_task_get_best_of_count(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->best_of_count;
}

void
clawt_task_set_best_of_count(ClawtTask *self, gint count)
{
    g_return_if_fail(self != NULL);
    self->best_of_count = count;
}

gboolean
clawt_task_get_auto_pick(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);
    return self->auto_pick;
}

void
clawt_task_set_auto_pick(ClawtTask *self, gboolean auto_pick)
{
    g_return_if_fail(self != NULL);
    self->auto_pick = auto_pick;
}

gint64
clawt_task_get_deadline_at(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->deadline_at;
}

void
clawt_task_set_deadline_at(ClawtTask *self, gint64 deadline_at)
{
    g_return_if_fail(self != NULL);
    self->deadline_at = deadline_at;
}

gint
clawt_task_get_deadline_seconds(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->deadline_seconds;
}

void
clawt_task_set_deadline_seconds(ClawtTask *self, gint seconds)
{
    g_return_if_fail(self != NULL);
    self->deadline_seconds = seconds;
}

void
clawt_task_set_rank_order(ClawtTask *self, const gchar *order)
{
    g_return_if_fail(self != NULL);
    set_owned_string(&self->rank_order, order);
}

void
clawt_task_set_rank_pick(ClawtTask *self, const gchar *pick)
{
    g_return_if_fail(self != NULL);
    set_owned_string(&self->rank_pick, pick);
}

void
clawt_task_set_rank_reasons(ClawtTask *self, const gchar *reasons)
{
    g_return_if_fail(self != NULL);
    set_owned_string(&self->rank_reasons, reasons);
}

void
clawt_task_set_rank_merge(ClawtTask *self, const gchar *merge)
{
    g_return_if_fail(self != NULL);
    set_owned_string(&self->rank_merge, merge);
}

void
clawt_task_set_pinned_base(ClawtTask *self, const gchar *base)
{
    g_return_if_fail(self != NULL);
    set_owned_string(&self->pinned_base, base);
}

const gchar *const *
clawt_task_get_tags(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return (const gchar *const *)self->tags;
}

void
clawt_task_set_tags(ClawtTask *self, const gchar *const *tags)
{
    g_return_if_fail(self != NULL);
    g_clear_pointer(&self->tags, g_strfreev);
    self->tags = clawt_usage_tag_set_new(tags);
}

gboolean
clawt_task_get_rank_sent(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);
    return self->rank_sent;
}

void
clawt_task_set_rank_sent(ClawtTask *self, gboolean sent)
{
    g_return_if_fail(self != NULL);
    self->rank_sent = sent;
}

gboolean
clawt_task_get_from_cli(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, FALSE);
    return self->from_cli;
}

void
clawt_task_set_from_cli(ClawtTask *self, gboolean from_cli)
{
    g_return_if_fail(self != NULL);
    self->from_cli = from_cli;
}

gboolean
clawt_task_is_best_of_group(ClawtTask *self)
{
    return self != NULL && self->best_of && self->candidate_index < 0;
}

gboolean
clawt_task_is_best_of_candidate(ClawtTask *self)
{
    return self != NULL && self->candidate_index >= 0;
}

guint
clawt_task_get_review_round(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->review_round;
}

void
clawt_task_set_review_round(ClawtTask *self, guint round)
{
    g_return_if_fail(self != NULL);
    self->review_round = round;
}

/* The rehearsal @agent_id is a copy in, or %NULL for anybody else. */
static const gchar *
rehearsal_of(ClawtConfig *config, const gchar *agent_id)
{
    ClawtAgentConfig *agent = (config != NULL && agent_id != NULL)
        ? clawt_config_get_agent(config, agent_id) : NULL;

    return (agent != NULL) ? clawt_agent_config_get_rehearsal_id(agent)
                           : NULL;
}

gchar *
clawt_task_resolve_reviewer(ClawtConfig  *config,
                            const gchar  *spec,
                            const gchar  *origin,
                            const gchar  *assignee,
                            GError      **error)
{
    const gchar *who = NULL;
    const gchar *ours = rehearsal_of(config, assignee);

    if (spec == NULL || *spec == '\0' || g_strcmp0(spec, "none") == 0)
        return NULL;

    /*
     * A rehearsal's copy is reviewed inside its rehearsal or not at all
     * (security review of #148): the operator's decision and a live
     * reviewer's notice would each carry its result out of it.
     */
    if (g_strcmp0(spec, "operator") == 0 || g_strcmp0(spec, "user") == 0)
        return (ours == NULL) ? g_strdup("user") : NULL;

    if (g_strcmp0(spec, "delegator") == 0) {
        who = origin;
    } else if (g_strcmp0(spec, "lead") == 0) {
        /* The rule the incident desk uses: the lead, else the chief. */
        if (config != NULL && assignee != NULL)
            who = clawt_incident_resolve_recipient(config, assignee,
                                                   CLAWT_INCIDENT_TO_LEAD,
                                                   NULL);
    } else {
        if (config != NULL && clawt_config_get_agent(config, spec) == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                        "there is no agent called '%s' to review it", spec);
            return NULL;
        }

        who = spec;
    }

    /*
     * Never across a rehearsal's edge.  A copy named outright for live
     * work is refused, as a delegation to one is; one reached by
     * `lead` or `delegator` cannot be (a copy has no live work), and
     * so is the live reviewer of a copy's work -- contained, no review.
     */
    if (who != NULL && g_strcmp0(rehearsal_of(config, who), ours) != 0) {
        if (rehearsal_of(config, who) != NULL && g_strcmp0(who, spec) == 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                        "%s is a rehearsal's throwaway copy; it reviews "
                        "nothing from outside its rehearsal", who);
            return NULL;
        }

        return NULL;
    }

    /*
     * Nobody reviews their own work.  For a spelling like `lead` that is
     * the fleet's shape rather than a mistake (a lead's own task), so it
     * means no review; an agent named outright is refused.
     */
    if (who == NULL || g_strcmp0(who, assignee) == 0) {
        if (who != NULL && g_strcmp0(who, spec) == 0)
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "%s cannot review its own work", who);
        return NULL;
    }

    /* The operator delegated it: the operator reviews it. */
    if (g_strcmp0(who, "user") == 0)
        return g_strdup("user");

    return g_strdup(who);
}

gchar *
clawt_task_resolve_default_reviewer(ClawtConfig  *config,
                                    ClawtTask    *task,
                                    const gchar  *spec,
                                    const gchar  *origin,
                                    GError      **error)
{
    g_autoptr(GError) local = NULL;
    g_autofree gchar *who = NULL;
    const gchar *lead = NULL;

    g_return_val_if_fail(task != NULL, NULL);

    who = clawt_task_resolve_reviewer(config, spec, origin, task->assignee,
                                      &local);

    if (local != NULL) {
        g_propagate_error(error, g_steal_pointer(&local));
        return NULL;
    }

    /* Named outright (an agent, the operator) or no review: as it says. */
    if (!task->from_cli || (g_strcmp0(spec, "delegator") != 0 &&
                            g_strcmp0(spec, "lead") != 0))
        return g_steal_pointer(&who);

    g_clear_pointer(&who, g_free);

    if (config != NULL && task->origin != NULL)
        lead = clawt_incident_resolve_recipient(config, task->origin,
                                                CLAWT_INCIDENT_TO_LEAD, NULL);

    /*
     * Asked as the lead's own delegation, not by its id: an agent may be
     * called "lead", and that word in a spec means something else.
     */
    if (lead != NULL && g_strcmp0(lead, task->assignee) != 0)
        who = clawt_task_resolve_reviewer(config, "delegator", lead,
                                          task->assignee, NULL);

    return who != NULL ? g_steal_pointer(&who)
        : clawt_task_resolve_reviewer(config, "operator", origin,
                                      task->assignee, NULL);
}

void
clawt_task_set_checkout(ClawtTask         *self,
                        const gchar       *repository,
                        const gchar       *path,
                        const gchar       *branch,
                        const gchar       *base,
                        ClawtCheckoutMode  mode)
{
    g_return_if_fail(self != NULL);

    g_free(self->checkout_repo);
    g_free(self->checkout_path);
    g_free(self->checkout_branch);
    g_free(self->checkout_base);
    self->checkout_repo = g_strdup(repository);
    self->checkout_path = g_strdup(path);
    self->checkout_branch = g_strdup(branch);
    self->checkout_base = g_strdup(base);
    self->checkout_mode = (path != NULL) ? mode : CLAWT_CHECKOUT_NONE;
}

ClawtCheckoutMode
clawt_task_get_checkout_mode(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, CLAWT_CHECKOUT_NONE);
    return self->checkout_mode;
}

const gchar *
clawt_task_get_checkout_repo(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->checkout_repo;
}

const gchar *
clawt_task_get_checkout_path(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->checkout_path;
}

const gchar *
clawt_task_get_checkout_branch(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->checkout_branch;
}

const gchar *
clawt_task_get_checkout_base(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->checkout_base;
}

const gchar *
clawt_task_get_checkout_guest(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->checkout_guest;
}

void
clawt_task_set_checkout_guest(ClawtTask *self, const gchar *guest)
{
    g_return_if_fail(self != NULL);

    g_free(self->checkout_guest);
    self->checkout_guest = g_strdup(guest);
}

gchar *
clawt_task_assignment_guidance_for(ClawtTask *task)
{
    g_autofree gchar *checkout = NULL;
    g_autofree gchar *contract = NULL;

    g_return_val_if_fail(task != NULL, NULL);

    /*
     * The checkout first, the contract last: the contract is what the
     * daemon recognises the assignment by, as a suffix, and both are
     * functions of the stored task -- so the text composed when it was
     * sent and the text matched when it is delivered are the same, held
     * or not, restarted or not.
     */
    checkout = clawt_task_checkout_guidance(task);
    contract = clawt_task_assignment_guidance(clawt_task_get_id(task));

    /* The project first: what the work is for, then where, then how. */
    if (task->project_brief != NULL)
        return g_strconcat("\n\n[clawtilla] ", task->project_brief, checkout,
                           contract, NULL);

    return g_strconcat(checkout, contract, NULL);
}

const gchar *
clawt_task_get_project(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->project;
}

const gchar *
clawt_task_get_project_brief(ClawtTask *self)
{
    g_return_val_if_fail(self != NULL, NULL);
    return self->project_brief;
}

void
clawt_task_set_project(ClawtTask   *self,
                       const gchar *project,
                       const gchar *brief)
{
    g_return_if_fail(self != NULL);

    g_free(self->project);
    g_free(self->project_brief);
    self->project = (project != NULL && *project != '\0')
        ? g_strdup(project) : NULL;
    self->project_brief = (self->project != NULL && brief != NULL &&
                           *brief != '\0') ? g_strdup(brief) : NULL;
}
