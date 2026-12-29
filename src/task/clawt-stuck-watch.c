/*
 * clawt-stuck-watch.c - Noticing a stuck task the minute it is stuck
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "task/clawt-stuck-watch.h"

/* The share of the hung-turn budget the CPU is measured over: a sixth. */
#define CPU_WINDOW_DIVISOR (6)

typedef enum {
    PHASE_QUIET = 0,   /* waiting for the budget to run out */
    PHASE_CPU          /* measuring the processes before saying so */
} TurnPhase;

/*
 * One task, as far as being stuck goes.
 *
 * @mode is the condition the task is in and @since when it began; the
 * timer is what will say so.  A condition that has been reported keeps
 * its mode with no timer, which is what stops it being reported twice:
 * the timer comes back only when the condition clears and starts again.
 *
 * A record with @known unset is a stub: a parent heard of only through a
 * child, kept so the child can be counted against it, dropped when its
 * last open child goes.
 */
typedef struct {
    ClawtStuckWatch  *watch;          /* not a reference: the watch owns us */
    gchar            *id;
    gchar            *owner;
    gchar            *parent;
    ClawtTaskState    state;
    gboolean          known;
    GHashTable       *open_children;  /* child id set */

    ClawtStuckSignal  mode;
    gint64            since_mono;     /* when the clock started, usec */
    gint64            since_real;     /* when the condition began, usec */
    gboolean          reported;
    GSource          *timer;

    gboolean          handback;       /* a child settled; a turn is owed */
    gboolean          rested;         /* the owner has not worked since */
    gchar            *handback_child;
    gint64            handback_real;
} TaskRec;

/* One agent: its activity, what it owns, and its hung-turn timer. */
typedef struct {
    ClawtStuckWatch    *watch;
    gchar              *id;
    ClawtAgentActivity  activity;
    gboolean            known;
    GHashTable         *tasks;        /* owned task id set */
    gchar              *turn_task;

    TurnPhase           phase;
    gint64              heard_mono;   /* the last thing heard, usec */
    gint64              heard_real;
    gint64              measured_from; /* heard_mono when the CPU window began */
    gboolean            reported;
    GSource            *timer;
} AgentRec;

struct _ClawtStuckWatch {
    GObject parent_instance;

    GMainContext *context;
    guint         orphaned_ms;
    guint         handback_ms;
    guint         hung_turn_ms;

    GHashTable   *tasks;    /* id -> TaskRec* */
    GHashTable   *agents;   /* id -> AgentRec* */

    ClawtStuckCpuFunc cpu;
    gpointer          cpu_data;
    GDestroyNotify    cpu_notify;
};

enum {
    SIGNAL_STUCK,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(ClawtStuckWatch, clawt_stuck_watch, G_TYPE_OBJECT)

const gchar *
clawt_stuck_signal_nick(ClawtStuckSignal signal)
{
    switch (signal) {
    case CLAWT_STUCK_ORPHANED:        return "orphaned";
    case CLAWT_STUCK_MISSED_HANDBACK: return "missed_handback";
    case CLAWT_STUCK_HUNG_TURN:       return "hung_turn";
    case CLAWT_STUCK_NONE:
    default:                          return "none";
    }
}

/* ── Timers ──────────────────────────────────────────────────────── */

static void
timer_stop(GSource **slot)
{
    if (*slot == NULL)
        return;

    g_source_destroy(*slot);
    g_clear_pointer(slot, g_source_unref);
}

static void
timer_arm(ClawtStuckWatch *self, GSource **slot, gint64 usec,
          GSourceFunc callback, gpointer data)
{
    gint64 ms = (usec + 999) / 1000;

    timer_stop(slot);

    *slot = g_timeout_source_new((guint)CLAMP(ms, 0, (gint64)G_MAXUINT));
    g_source_set_callback(*slot, callback, data, NULL);
    g_source_attach(*slot, self->context);
}

/* ── Records ─────────────────────────────────────────────────────── */

static void
task_rec_free(gpointer data)
{
    TaskRec *rec = data;

    timer_stop(&rec->timer);
    g_free(rec->id);
    g_free(rec->owner);
    g_free(rec->parent);
    g_free(rec->handback_child);
    g_hash_table_unref(rec->open_children);
    g_free(rec);
}

static void
agent_rec_free(gpointer data)
{
    AgentRec *rec = data;

    timer_stop(&rec->timer);
    g_free(rec->id);
    g_free(rec->turn_task);
    g_hash_table_unref(rec->tasks);
    g_free(rec);
}

static TaskRec *
task_get(ClawtStuckWatch *self, const gchar *id, gboolean create)
{
    TaskRec *rec = g_hash_table_lookup(self->tasks, id);

    if (rec != NULL || !create)
        return rec;

    rec = g_new0(TaskRec, 1);
    rec->watch = self;
    rec->id = g_strdup(id);
    rec->open_children = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    g_hash_table_insert(self->tasks, rec->id, rec);

    return rec;
}

static AgentRec *
agent_get(ClawtStuckWatch *self, const gchar *id, gboolean create)
{
    AgentRec *rec = g_hash_table_lookup(self->agents, id);

    if (rec != NULL || !create)
        return rec;

    rec = g_new0(AgentRec, 1);
    rec->watch = self;
    rec->id = g_strdup(id);
    rec->tasks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_insert(self->agents, rec->id, rec);

    return rec;
}

static guint
budget_ms(ClawtStuckWatch *self, ClawtStuckSignal signal)
{
    switch (signal) {
    case CLAWT_STUCK_ORPHANED:        return self->orphaned_ms;
    case CLAWT_STUCK_MISSED_HANDBACK: return self->handback_ms;
    case CLAWT_STUCK_HUNG_TURN:       return self->hung_turn_ms;
    case CLAWT_STUCK_NONE:
    default:                          return 0;
    }
}

/* ── Saying so ───────────────────────────────────────────────────── */

/*
 * Copies first: a handler is free to call back in, and what it does may
 * free the record this came from.
 */
static void
emit_stuck(ClawtStuckWatch *self, const gchar *task_id, const gchar *agent_id,
           ClawtStuckSignal signal, gint64 since_real, const gchar *child)
{
    g_autofree gchar *task = g_strdup(task_id);
    g_autofree gchar *agent = g_strdup(agent_id);
    g_autofree gchar *child_id = g_strdup(child);

    g_object_ref(self);
    g_signal_emit(self, signals[SIGNAL_STUCK], 0, task, agent, (gint)signal,
                  since_real, child_id);
    g_object_unref(self);
}

/* ── A task's own two signals ────────────────────────────────────── */

static gboolean on_task_timer(gpointer data);

/* Starts @rec's clock for @mode, from @from_mono. */
static void
task_arm(TaskRec *rec, ClawtStuckSignal mode, gint64 from_mono)
{
    ClawtStuckWatch *self = rec->watch;
    gint64 due = from_mono + (gint64)budget_ms(self, mode) * 1000;

    timer_arm(self, &rec->timer, MAX(due - g_get_monotonic_time(), 0),
              on_task_timer, rec);
}

static void
task_clear(TaskRec *rec)
{
    timer_stop(&rec->timer);
    rec->mode = CLAWT_STUCK_NONE;
    rec->reported = FALSE;
}

static void
handback_clear(TaskRec *rec)
{
    rec->handback = FALSE;
    rec->rested = FALSE;
    g_clear_pointer(&rec->handback_child, g_free);
}

/*
 * Where @rec stands now, from scratch.  Cheap, and called whenever
 * anything it reads may have changed: its own state or owner, its
 * owner's activity, a child, a budget.
 */
static void
task_evaluate(TaskRec *rec)
{
    ClawtStuckWatch *self = rec->watch;
    AgentRec *owner = (rec->owner != NULL)
        ? agent_get(self, rec->owner, FALSE) : NULL;
    gboolean open = rec->known && owner != NULL &&
                    clawt_task_state_is_active(rec->state);
    gboolean orphaned;

    if (!open) {
        handback_clear(rec);
        task_clear(rec);
        return;
    }

    if (rec->handback && self->handback_ms == 0)
        handback_clear(rec);

    if (rec->handback) {
        if (owner->known && owner->activity == CLAWT_AGENT_ACTIVITY_WORKING) {
            /*
             * Working.  If it has stopped since the child settled, this is
             * a turn begun after the news -- the hand-back happened.  If
             * not, it is the turn that was already running, which is no
             * answer: the clock waits for it to end.
             */
            if (rec->rested) {
                handback_clear(rec);
                task_clear(rec);
            } else {
                timer_stop(&rec->timer);
                return;
            }
        } else {
            if (rec->mode != CLAWT_STUCK_MISSED_HANDBACK) {
                task_clear(rec);
                rec->mode = CLAWT_STUCK_MISSED_HANDBACK;
                /*
                 * The clock from now -- the settle, or the end of the turn
                 * that was running then -- and the report from the settle.
                 */
                rec->since_mono = g_get_monotonic_time();
                rec->since_real = rec->handback_real;
            }

            rec->rested = TRUE;

            if (!rec->reported && rec->timer == NULL)
                task_arm(rec, CLAWT_STUCK_MISSED_HANDBACK, rec->since_mono);
            return;
        }
    }

    /*
     * Orphaned: its owner idle, and none of it out with anybody else -- a
     * delegator waiting on a child is waiting, not orphaned, and the
     * child settling is the hand-back's business.
     */
    orphaned = self->orphaned_ms > 0 && owner->known &&
               owner->activity == CLAWT_AGENT_ACTIVITY_IDLE &&
               g_hash_table_size(rec->open_children) == 0;

    if (!orphaned) {
        task_clear(rec);
        return;
    }

    if (rec->mode != CLAWT_STUCK_ORPHANED) {
        task_clear(rec);
        rec->mode = CLAWT_STUCK_ORPHANED;
        rec->since_mono = g_get_monotonic_time();
        rec->since_real = g_get_real_time();
    }

    if (!rec->reported && rec->timer == NULL)
        task_arm(rec, CLAWT_STUCK_ORPHANED, rec->since_mono);
}

static gboolean
on_task_timer(gpointer data)
{
    TaskRec *rec = data;
    ClawtStuckWatch *self = rec->watch;
    guint budget = budget_ms(self, rec->mode);

    g_clear_pointer(&rec->timer, g_source_unref);

    if (budget == 0 || rec->mode == CLAWT_STUCK_NONE)
        return G_SOURCE_REMOVE;

    /* early, by a context's rounding: wait out the rest */
    if (g_get_monotonic_time() < rec->since_mono + (gint64)budget * 1000) {
        task_arm(rec, rec->mode, rec->since_mono);
        return G_SOURCE_REMOVE;
    }

    rec->reported = TRUE;
    emit_stuck(self, rec->id, rec->owner, rec->mode, rec->since_real,
               rec->mode == CLAWT_STUCK_MISSED_HANDBACK
                   ? rec->handback_child : NULL);

    return G_SOURCE_REMOVE;
}

/* ── An agent's hung turn ────────────────────────────────────────── */

static gboolean on_turn_timer(gpointer data);

static gint64
cpu_window_usec(ClawtStuckWatch *self)
{
    if (self->cpu == NULL)
        return 0;

    return MAX((gint64)self->hung_turn_ms * 1000 / CPU_WINDOW_DIVISOR, 1000);
}

/* Waits for the quiet part of the budget, counted from the last word. */
static void
turn_arm_quiet(AgentRec *rec)
{
    ClawtStuckWatch *self = rec->watch;
    gint64 due = rec->heard_mono + (gint64)self->hung_turn_ms * 1000 -
                 cpu_window_usec(self);

    rec->phase = PHASE_QUIET;
    timer_arm(self, &rec->timer, MAX(due - g_get_monotonic_time(), 0),
              on_turn_timer, rec);
}

/* The task a hung turn is reported against, or %NULL for none. */
static const gchar *
turn_task_of(AgentRec *rec)
{
    ClawtStuckWatch *self = rec->watch;
    GHashTableIter iter;
    gpointer key;
    const gchar *best = NULL;

    if (rec->turn_task != NULL) {
        TaskRec *task = g_hash_table_lookup(self->tasks, rec->turn_task);

        if (task != NULL && task->known &&
            clawt_task_state_is_active(task->state))
            return rec->turn_task;
    }

    /* the lowest id, so the answer does not depend on hash order */
    g_hash_table_iter_init(&iter, rec->tasks);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        TaskRec *task = g_hash_table_lookup(self->tasks, key);

        if (task != NULL && task->known &&
            clawt_task_state_is_active(task->state) &&
            (best == NULL || g_strcmp0(key, best) < 0))
            best = key;
    }

    return best;
}

static void
turn_report(AgentRec *rec)
{
    const gchar *task = turn_task_of(rec);

    rec->reported = TRUE;

    if (task == NULL)
        return;

    emit_stuck(rec->watch, task, rec->id, CLAWT_STUCK_HUNG_TURN,
               rec->heard_real, NULL);
}

static gboolean
on_turn_timer(gpointer data)
{
    AgentRec *rec = data;
    ClawtStuckWatch *self = rec->watch;
    gint64 now = g_get_monotonic_time();
    gint64 window = cpu_window_usec(self);

    g_clear_pointer(&rec->timer, g_source_unref);

    if (self->hung_turn_ms == 0 || !rec->known ||
        rec->activity != CLAWT_AGENT_ACTIVITY_WORKING)
        return G_SOURCE_REMOVE;

    /* Heard from while measuring: not hung, start the quiet wait again. */
    if (rec->phase == PHASE_CPU && rec->heard_mono != rec->measured_from)
        rec->phase = PHASE_QUIET;

    if (rec->phase == PHASE_QUIET) {
        gint64 due = rec->heard_mono + (gint64)self->hung_turn_ms * 1000 -
                     window;

        /*
         * Events only move @heard_mono; the timer finds out here, which
         * is what keeps a chatty turn to a timestamp per event rather
         * than a source destroyed and made again for each.
         */
        if (now < due) {
            turn_arm_quiet(rec);
            return G_SOURCE_REMOVE;
        }

        if (self->cpu == NULL) {
            turn_report(rec);
            return G_SOURCE_REMOVE;
        }

        self->cpu(rec->id, TRUE, self->cpu_data);
        rec->phase = PHASE_CPU;
        rec->measured_from = rec->heard_mono;
        timer_arm(self, &rec->timer, window, on_turn_timer, rec);
        return G_SOURCE_REMOVE;
    }

    /*
     * Silent for the budget but working the CPU -- a long build, a test
     * suite.  Not hung; measured again a window later, from here.
     */
    /* The CPU hook may have been taken away mid-measurement. */
    if (self->cpu != NULL && self->cpu(rec->id, FALSE, self->cpu_data)) {
        timer_arm(self, &rec->timer, window, on_turn_timer, rec);
        return G_SOURCE_REMOVE;
    }

    turn_report(rec);
    return G_SOURCE_REMOVE;
}

static void
turn_start(AgentRec *rec)
{
    rec->heard_mono = g_get_monotonic_time();
    rec->heard_real = g_get_real_time();
    rec->reported = FALSE;

    if (rec->watch->hung_turn_ms > 0)
        turn_arm_quiet(rec);
    else
        timer_stop(&rec->timer);
}

static void
agent_evaluate_tasks(AgentRec *rec)
{
    ClawtStuckWatch *self = rec->watch;
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key;
    guint i;

    /* by copy: evaluating never drops a record, but cheaply safe if it did */
    g_hash_table_iter_init(&iter, rec->tasks);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(ids, g_strdup(key));

    for (i = 0; i < ids->len; i++) {
        TaskRec *task = g_hash_table_lookup(self->tasks,
                                            g_ptr_array_index(ids, i));

        if (task != NULL)
            task_evaluate(task);
    }
}

/* ── Public ──────────────────────────────────────────────────────── */

ClawtStuckWatch *
clawt_stuck_watch_new(GMainContext *context)
{
    ClawtStuckWatch *self = g_object_new(CLAWT_TYPE_STUCK_WATCH, NULL);

    self->context = (context != NULL)
        ? g_main_context_ref(context)
        : g_main_context_ref_thread_default();

    return self;
}

void
clawt_stuck_watch_set_budgets(ClawtStuckWatch *self, guint orphaned_ms,
                              guint handback_ms, guint hung_turn_ms)
{
    GHashTableIter iter;
    gpointer value;

    g_return_if_fail(CLAWT_IS_STUCK_WATCH(self));

    self->orphaned_ms = orphaned_ms;
    self->handback_ms = handback_ms;
    self->hung_turn_ms = hung_turn_ms;

    /*
     * Every armed clock again, against its new budget and from when its
     * condition began -- one pass, on a reload, never on a timer.
     */
    g_hash_table_iter_init(&iter, self->tasks);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        TaskRec *rec = value;

        if (rec->timer != NULL && budget_ms(self, rec->mode) > 0)
            task_arm(rec, rec->mode, rec->since_mono);

        task_evaluate(rec);
    }

    g_hash_table_iter_init(&iter, self->agents);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        AgentRec *rec = value;

        if (hung_turn_ms == 0 || !rec->known ||
            rec->activity != CLAWT_AGENT_ACTIVITY_WORKING) {
            timer_stop(&rec->timer);
            continue;
        }

        if (!rec->reported)
            turn_arm_quiet(rec);
    }
}

guint
clawt_stuck_watch_get_budget(ClawtStuckWatch *self, ClawtStuckSignal signal)
{
    g_return_val_if_fail(CLAWT_IS_STUCK_WATCH(self), 0);

    return budget_ms(self, signal);
}

void
clawt_stuck_watch_set_cpu_func(ClawtStuckWatch *self, ClawtStuckCpuFunc func,
                               gpointer user_data, GDestroyNotify notify)
{
    g_return_if_fail(CLAWT_IS_STUCK_WATCH(self));

    if (self->cpu_notify != NULL)
        self->cpu_notify(self->cpu_data);

    self->cpu = func;
    self->cpu_data = user_data;
    self->cpu_notify = notify;
}

void
clawt_stuck_watch_set_activity(ClawtStuckWatch *self, const gchar *agent_id,
                               ClawtAgentActivity activity)
{
    AgentRec *rec;
    gboolean was_working;

    g_return_if_fail(CLAWT_IS_STUCK_WATCH(self));
    g_return_if_fail(agent_id != NULL);

    rec = agent_get(self, agent_id, TRUE);

    if (rec->known && rec->activity == activity)
        return;

    was_working = rec->known &&
                  rec->activity == CLAWT_AGENT_ACTIVITY_WORKING;
    rec->known = TRUE;
    rec->activity = activity;

    if (activity == CLAWT_AGENT_ACTIVITY_WORKING) {
        if (!was_working)
            turn_start(rec);
    } else {
        timer_stop(&rec->timer);
        rec->reported = FALSE;
        g_clear_pointer(&rec->turn_task, g_free);
    }

    agent_evaluate_tasks(rec);
}

void
clawt_stuck_watch_set_turn_task(ClawtStuckWatch *self, const gchar *agent_id,
                                const gchar *task_id)
{
    AgentRec *rec;

    g_return_if_fail(CLAWT_IS_STUCK_WATCH(self));
    g_return_if_fail(agent_id != NULL);

    rec = agent_get(self, agent_id, TRUE);

    if (g_strcmp0(rec->turn_task, task_id) == 0)
        return;

    g_free(rec->turn_task);
    rec->turn_task = g_strdup(task_id);
}

/* Drops @rec when nothing needs it: finished or a stub, with no open child. */
static void
task_maybe_drop(ClawtStuckWatch *self, TaskRec *rec)
{
    if (rec->known && !clawt_task_state_is_finished(rec->state))
        return;

    if (g_hash_table_size(rec->open_children) > 0)
        return;

    if (rec->owner != NULL) {
        AgentRec *owner = agent_get(self, rec->owner, FALSE);

        if (owner != NULL)
            g_hash_table_remove(owner->tasks, rec->id);
    }

    g_hash_table_remove(self->tasks, rec->id);
}

void
clawt_stuck_watch_update_task(ClawtStuckWatch *self, const gchar *task_id,
                              const gchar *owner, const gchar *parent_id,
                              ClawtTaskState state, gboolean hands_back)
{
    TaskRec *rec;
    TaskRec *parent;
    gboolean finished = clawt_task_state_is_finished(state);
    gboolean seen;

    g_return_if_fail(CLAWT_IS_STUCK_WATCH(self));
    g_return_if_fail(task_id != NULL);

    rec = task_get(self, task_id, FALSE);

    /* First seen finished: it settled before anybody here was looking. */
    if (finished && (rec == NULL || !rec->known))
        hands_back = FALSE;

    if (rec == NULL && finished)
        return;

    rec = task_get(self, task_id, TRUE);
    seen = rec->known;

    if (g_strcmp0(rec->owner, owner) != 0) {
        AgentRec *old = (rec->owner != NULL)
            ? agent_get(self, rec->owner, FALSE) : NULL;

        if (old != NULL)
            g_hash_table_remove(old->tasks, rec->id);

        g_free(rec->owner);
        rec->owner = g_strdup(owner);

        if (owner != NULL)
            g_hash_table_add(agent_get(self, owner, TRUE)->tasks,
                             g_strdup(rec->id));

        /* a new owner was never sent the news the old one was owed */
        handback_clear(rec);
        task_clear(rec);
    }

    if (g_strcmp0(rec->parent, parent_id) != 0) {
        TaskRec *old = (rec->parent != NULL)
            ? task_get(self, rec->parent, FALSE) : NULL;

        if (old != NULL) {
            g_hash_table_remove(old->open_children, rec->id);
            task_evaluate(old);
            task_maybe_drop(self, old);
        }

        g_free(rec->parent);
        rec->parent = g_strdup(parent_id);
    }

    rec->state = state;
    rec->known = TRUE;

    parent = (rec->parent != NULL)
        ? task_get(self, rec->parent, !finished) : NULL;

    if (!finished) {
        if (parent != NULL) {
            g_hash_table_add(parent->open_children, g_strdup(rec->id));
            task_evaluate(parent);
        }

        task_evaluate(rec);
        return;
    }

    /*
     * Settled.  Its parent's owner is owed a turn -- the settle notice is
     * in its mailbox -- unless it was the one that ended it, by a
     * cancel or by accepting the result.  An earlier
     * hand-back still owed keeps its time: the first unanswered result is
     * the one that has waited longest.
     */
    if (parent != NULL) {
        gboolean was_open = g_hash_table_remove(parent->open_children,
                                                rec->id);

        if (seen && was_open && hands_back && self->handback_ms > 0 &&
            !parent->handback) {
            parent->handback = TRUE;
            parent->rested = FALSE;
            parent->handback_child = g_strdup(rec->id);
            parent->handback_real = g_get_real_time();
        }

        task_evaluate(parent);
    }

    task_clear(rec);
    task_maybe_drop(self, rec);

    if (parent != NULL)
        task_maybe_drop(self, parent);
}

void
clawt_stuck_watch_forget_agent(ClawtStuckWatch *self, const gchar *agent_id)
{
    AgentRec *rec;
    GHashTableIter iter;
    gpointer key;

    g_return_if_fail(CLAWT_IS_STUCK_WATCH(self));

    rec = (agent_id != NULL) ? agent_get(self, agent_id, FALSE) : NULL;

    if (rec == NULL)
        return;

    g_hash_table_iter_init(&iter, rec->tasks);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        TaskRec *task = g_hash_table_lookup(self->tasks, key);

        if (task != NULL) {
            g_clear_pointer(&task->owner, g_free);
            handback_clear(task);
            task_clear(task);
        }
    }

    g_hash_table_remove(self->agents, agent_id);
}

static void
heard_from(AgentRec *rec)
{
    if (rec == NULL || !rec->known ||
        rec->activity != CLAWT_AGENT_ACTIVITY_WORKING)
        return;

    rec->heard_mono = g_get_monotonic_time();
    rec->heard_real = g_get_real_time();

    /* reported, and now heard from: the turn was not hung, watch again */
    if (rec->reported) {
        rec->reported = FALSE;
        if (rec->watch->hung_turn_ms > 0)
            turn_arm_quiet(rec);
    }
}

void
clawt_stuck_watch_note_event(ClawtStuckWatch *self, const gchar *agent_id,
                             const gchar *task_id)
{
    AgentRec *agent = NULL;
    TaskRec *task;

    g_return_if_fail(CLAWT_IS_STUCK_WATCH(self));

    if (agent_id != NULL) {
        agent = agent_get(self, agent_id, FALSE);
        heard_from(agent);
    }

    task = (task_id != NULL) ? task_get(self, task_id, FALSE) : NULL;

    if (task != NULL && task->owner != NULL) {
        AgentRec *owner = agent_get(self, task->owner, FALSE);

        if (owner != agent)
            heard_from(owner);
    }
}

void
clawt_stuck_watch_rearm(ClawtStuckWatch *self, const gchar *task_id)
{
    TaskRec *rec;

    g_return_if_fail(CLAWT_IS_STUCK_WATCH(self));
    g_return_if_fail(task_id != NULL);

    rec = task_get(self, task_id, FALSE);

    if (rec == NULL || !rec->reported)
        return;

    handback_clear(rec);
    task_clear(rec);
    task_evaluate(rec);
}

guint
clawt_stuck_watch_count_timers(ClawtStuckWatch *self)
{
    GHashTableIter iter;
    gpointer value;
    guint n = 0;

    g_return_val_if_fail(CLAWT_IS_STUCK_WATCH(self), 0);

    g_hash_table_iter_init(&iter, self->tasks);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        if (((TaskRec *)value)->timer != NULL)
            n++;

    g_hash_table_iter_init(&iter, self->agents);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        if (((AgentRec *)value)->timer != NULL)
            n++;

    return n;
}

/* ── GObject ─────────────────────────────────────────────────────── */

static void
clawt_stuck_watch_finalize(GObject *object)
{
    ClawtStuckWatch *self = CLAWT_STUCK_WATCH(object);

    /* tasks first: a task record reads its owner's, never the reverse */
    g_clear_pointer(&self->tasks, g_hash_table_unref);
    g_clear_pointer(&self->agents, g_hash_table_unref);

    if (self->cpu_notify != NULL)
        self->cpu_notify(self->cpu_data);

    g_clear_pointer(&self->context, g_main_context_unref);

    G_OBJECT_CLASS(clawt_stuck_watch_parent_class)->finalize(object);
}

static void
clawt_stuck_watch_class_init(ClawtStuckWatchClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_stuck_watch_finalize;

    /**
     * ClawtStuckWatch::stuck:
     * @self: the watch
     * @task_id: the task that is stuck
     * @agent_id: its owner -- the agent idle, owed a turn, or hung
     * @signal: the #ClawtStuckSignal, as an int
     * @since: when the condition began, wall-clock microseconds: the owner
     *   going idle with it, the child settling, the last thing heard
     * @child_id: (nullable): for a missed hand-back, the child that settled
     *
     * A task has been stuck for its budget.  Once per stall.
     */
    signals[SIGNAL_STUCK] =
        g_signal_new("stuck", CLAWT_TYPE_STUCK_WATCH, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 5,
                     G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT, G_TYPE_INT64,
                     G_TYPE_STRING);
}

static void
clawt_stuck_watch_init(ClawtStuckWatch *self)
{
    self->tasks = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
                                        task_rec_free);
    self->agents = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
                                         agent_rec_free);
}
