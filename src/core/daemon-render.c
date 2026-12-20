/*
 * daemon-render.c - One serial worker for every agent's rendered files
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #358.  Rendering an agent -- its scaffold, .mcp.json,
 * config.yaml, credentials, and the regions clawtilla owns in TOOLS.org,
 * USER.org and PROJECTS.org -- used to read and write every one of those
 * files on the daemon's main context, per agent, in one dispatch: a
 * fleet re-render at start, on reload and on every verb that changes the
 * fleet was dozens of reads and writes with nothing else served.
 *
 * Now the main context only *plans* a render (ClawtFilePlan: pure string
 * work from the config) and hands it here.  One worker thread applies
 * plans in the order they were queued, so two writes to one file can
 * never interleave, and no other code path writes these files: anything
 * that renders queues.  A plan queued for an agent whose earlier plan
 * has not started yet is folded into it (clawt_file_plan_absorb()), so
 * two quick changes produce one write with the final content.
 *
 * What a plan did comes back to the main context, where its failures are
 * logged exactly as the synchronous renderer logged them and whoever
 * queued it is told.  Three things wait on that:
 *
 *  - an agent start, which spawns only once its own render has landed,
 *    because the process reads TOOLS.org as it starts;
 *  - a reply to an IPC request that queued a render, held by the IPC
 *    server's reply gate until the files say what the reply implies --
 *    and given the render's failures in its `refused` list;
 *  - an in-process request (a test, or anything else calling
 *    clawt_daemon_handle_request() without a connection), which has
 *    nobody to answer later and so waits for the worker, the way an
 *    in-process request already waits for a config save (VENTURE #243).
 *
 * Shutdown drains: every plan already queued is written, and no plan is
 * written after the daemon is gone.  Callbacks are not run then -- an
 * agent start chained on a render must not launch a process into a
 * daemon that is stopping -- only released.
 */

#include "clawtilla.h"
#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "agent/clawt-file-plan.h"

#include <string.h>

/* How many recent failures are kept for the reply gate to report. */
#define RENDER_FAILURES_KEPT (256)

/*
 * How long a fleet pass plans in one dispatch before it lets the loop
 * turn.  At least one agent is planned per dispatch whatever it costs.
 */
#define RENDER_FLEET_SLICE_USEC (4000)

typedef struct {
    ClawtDaemonRenderDone  done;
    gpointer               data;
    GDestroyNotify         destroy;
} Callback;

typedef struct {
    gchar                *agent_id;
    ClawtFilePlan        *plan;
    GPtrArray            *callbacks;   /* Callback*, owned */
    guint64               min_seq;
    guint64               max_seq;
    /*
     * The requests its failures are reported to, by sequence number:
     * its own, or for a plan a fleet pass queued, the pass's holds --
     * the replies that pass was asked for (VENTURE #828).
     */
    guint64               for_min;
    guint64               for_max;
    gboolean              started;     /* the worker has it */
    gboolean              finished;    /* the worker is done with it */
    gboolean              taken;       /* run inline instead; worker frees */
    gboolean              hold;        /* no plan: released by its holder */
    gboolean              skip;        /* do not apply; still finish it */
    ClawtFilePlanOutcome  outcome;
} Job;

typedef struct {
    guint64                 seq;
    ClawtDaemonRenderAfter  func;
    gpointer                data;
    GDestroyNotify          destroy;
} Waiter;

typedef struct {
    guint64              min_seq;
    guint64              max_seq;
    gchar               *agent_id;
    gchar               *message;
    ClawtFilePlanReport  report;
} Failure;

/*
 * One fleet re-render, planned a slice at a time on the main context
 * (VENTURE #370).  Referenced by the queue while it plans and by each
 * plan it queued until that plan lands; its holds are let go when both
 * are over.  Main context only.
 */
typedef struct {
    gint         ref;
    ClawtDaemon *daemon;    /* not owned */
    GPtrArray   *ids;       /* agent ids, taken at the first slice */
    guint        next;      /* the next of @ids to plan */
    GPtrArray   *holds;     /* render holds; released, never freed here */
    guint64      seq;       /* the newest hold's number */
    guint64      first_seq; /* the oldest hold's number */
    guint        pending;   /* plans queued and not yet landed */
    gboolean     planned;   /* every agent of @ids planned */
} FleetPass;

struct _ClawtDaemonRender {
    ClawtDaemon  *daemon;       /* not owned: the daemon owns this */
    GMainContext *context;      /* owned: where results are delivered */
    GThreadPool  *pool;         /* one thread: the order is the queue's */

    /* Everything below is under lock, unless it says main only. */
    GMutex        lock;
    GCond         cond;
    GHashTable   *queued;       /* agent id -> Job*, not yet started */
    GQueue        outstanding;  /* Job*, queued and not yet delivered */
    GQueue        done;         /* Job*, finished, awaiting delivery */
    GSource      *deliver;      /* the pending delivery, or NULL */
    guint64       seq;          /* the last sequence number handed out */

    /* Serialises applying: the worker, and an inline run_now(). */
    GMutex        exec_lock;

    GPtrArray    *waiters;      /* Waiter*, main only */
    GPtrArray    *failures;     /* Failure*, main only */
    gboolean      delivering;   /* main only */

    FleetPass    *fleet;        /* main only: the pass being planned */
    FleetPass    *planning;     /* main only: the pass inside plan_agent */
    GSource      *fleet_source; /* main only: its next slice */
    GPtrArray    *fleet_again;  /* main only: holds for the pass after */

    /*
     * Agent ids whose files are being removed (VENTURE #465).  Under
     * lock.  A plan for one of them is not applied.  The store writer
     * waits on @cond until the ones already started have finished.
     */
    GHashTable   *purging;      /* agent id -> itself */
    gboolean      dead;         /* teardown has claimed this struct */
};

/* Held across quiesce and across teardown's free of the struct. */
static GMutex render_use_lock;

static void
callback_release(gpointer data)
{
    Callback *callback = data;

    if (callback->destroy != NULL)
        callback->destroy(callback->data);
    g_free(callback);
}

static void
job_free(Job *job)
{
    g_free(job->agent_id);
    g_clear_pointer(&job->plan, clawt_file_plan_free);
    g_clear_pointer(&job->callbacks, g_ptr_array_unref);
    clawt_file_plan_outcome_clear(&job->outcome);
    g_free(job);
}

static void
waiter_release(gpointer data)
{
    Waiter *waiter = data;

    if (waiter->destroy != NULL)
        waiter->destroy(waiter->data);
    g_free(waiter);
}

static void
failure_free(gpointer data)
{
    Failure *failure = data;

    g_free(failure->agent_id);
    g_free(failure->message);
    g_free(failure);
}

/* ── The worker ──────────────────────────────────────────────────── */

static gboolean deliver_idle(gpointer user_data);
static void fleet_cancel(ClawtDaemonRender *render);

/* Called with the lock held. */
static void
schedule_delivery(ClawtDaemonRender *render)
{
    if (render->deliver != NULL)
        return;

    render->deliver = g_idle_source_new();
    g_source_set_priority(render->deliver, G_PRIORITY_DEFAULT);
    g_source_set_callback(render->deliver, deliver_idle, render, NULL);
    g_source_set_static_name(render->deliver, "clawtilla render results");
    g_source_attach(render->deliver, render->context);
}

/*
 * One plan, on the worker.  The plan is the only thing read: nothing of
 * the daemon's is touched here, which is what makes it safe.
 */
static void
render_worker(gpointer data, gpointer user_data)
{
    Job *job = data;
    ClawtDaemonRender *render = user_data;

    g_mutex_lock(&render->lock);

    /*
     * Taken by clawt_daemon_render_run_now() before it got here: its
     * plan and callbacks went with it, and nothing on the main context
     * refers to it any more, so it ends here.
     */
    if (job->taken) {
        g_mutex_unlock(&render->lock);
        job_free(job);
        return;
    }

    job->started = TRUE;
    if (g_hash_table_lookup(render->queued, job->agent_id) == job)
        g_hash_table_remove(render->queued, job->agent_id);

    /*
     * A purge owns this agent's files now (VENTURE #465).  Applying
     * would put them back beside the removal, or into a directory the
     * removal is in the middle of.  The job still finishes: a quiesce
     * waiting on @finished, and the delivery idle, both have to see it.
     */
    if (job->skip ||
        (render->purging != NULL &&
         g_hash_table_contains(render->purging, job->agent_id))) {
        job->skip = TRUE;
        job->outcome.skipped = TRUE;
        g_mutex_unlock(&render->lock);
    } else {
        g_mutex_unlock(&render->lock);
        g_mutex_lock(&render->exec_lock);
        clawt_file_plan_apply(job->plan, &job->outcome);
        g_mutex_unlock(&render->exec_lock);
    }

    g_mutex_lock(&render->lock);
    job->finished = TRUE;
    g_queue_push_tail(&render->done, job);
    schedule_delivery(render);
    g_cond_broadcast(&render->cond);
    g_mutex_unlock(&render->lock);
}

/* ── Delivery, on the main context ───────────────────────────────── */

/* Whether everything numbered @seq or lower has been delivered. */
static gboolean
render_settled(ClawtDaemonRender *render, guint64 seq)
{
    GList *l;
    gboolean settled = TRUE;

    g_mutex_lock(&render->lock);
    for (l = render->outstanding.head; l != NULL; l = l->next) {
        Job *job = l->data;

        if (job->min_seq <= seq) {
            settled = FALSE;
            break;
        }
    }
    g_mutex_unlock(&render->lock);

    return settled;
}

/*
 * Each failure said where the synchronous renderer said it, in the words
 * it used, and kept for the reply gate.
 */
static void
report_failures(ClawtDaemonRender *render, Job *job)
{
    guint i;

    for (i = 0; job->outcome.failures != NULL &&
                i < job->outcome.failures->len; i++) {
        ClawtFilePlanFailure *failure =
            g_ptr_array_index(job->outcome.failures, i);
        const gchar *prefix = failure->prefix != NULL ? failure->prefix : "";
        Failure *kept;

        if (failure->report == CLAWT_FILE_PLAN_REPORT_RETURN)
            continue;

        if (failure->report == CLAWT_FILE_PLAN_REPORT_NOTE)
            g_message("%s%s", prefix, failure->error->message);
        else
            g_warning("%s%s", prefix, failure->error->message);

        kept = g_new0(Failure, 1);
        kept->min_seq = job->for_min;
        kept->max_seq = job->for_max;
        kept->agent_id = g_strdup(job->agent_id);
        kept->message = g_strdup(failure->error->message);
        kept->report = failure->report;
        g_ptr_array_add(render->failures, kept);
    }

    if (render->failures->len > RENDER_FAILURES_KEPT)
        g_ptr_array_remove_range(render->failures, 0,
                                 render->failures->len -
                                 RENDER_FAILURES_KEPT);
}

static void
run_callbacks(ClawtDaemonRender *render, const gchar *agent_id,
              GPtrArray *callbacks, const ClawtFilePlanOutcome *outcome)
{
    guint i;

    for (i = 0; callbacks != NULL && i < callbacks->len; i++) {
        Callback *callback = g_ptr_array_index(callbacks, i);

        if (callback->done != NULL)
            callback->done(render->daemon, agent_id, outcome,
                           callback->data);
    }
}

/* The waiters whose renders have all landed, in the order they asked. */
static void
run_waiters(ClawtDaemonRender *render)
{
    guint i = 0;

    while (i < render->waiters->len) {
        Waiter *waiter = g_ptr_array_index(render->waiters, i);

        if (!render_settled(render, waiter->seq)) {
            i++;
            continue;
        }

        g_ptr_array_steal_index(render->waiters, i);
        waiter->func(render->daemon, waiter->data);
        waiter_release(waiter);
    }
}

/* Every finished job, on the main context. */
static void
deliver(ClawtDaemonRender *render)
{
    g_object_ref(render->daemon);

    for (;;) {
        Job *job;

        g_mutex_lock(&render->lock);
        job = g_queue_pop_head(&render->done);
        if (job != NULL)
            g_queue_remove(&render->outstanding, job);
        g_mutex_unlock(&render->lock);

        if (job == NULL)
            break;

        report_failures(render, job);
        clawt_daemon_note_agent_token(render->daemon, job->agent_id,
                                      job->outcome.token);
        run_callbacks(render, job->agent_id, job->callbacks, &job->outcome);
        job_free(job);
    }

    run_waiters(render);
    g_object_unref(render->daemon);
}

static gboolean
deliver_idle(gpointer user_data)
{
    ClawtDaemonRender *render = user_data;

    g_mutex_lock(&render->lock);
    g_clear_pointer(&render->deliver, g_source_unref);
    g_mutex_unlock(&render->lock);

    deliver(render);

    return G_SOURCE_REMOVE;
}

/* ── Setting up and tearing down ─────────────────────────────────── */

static ClawtDaemonRender *
render_get(ClawtDaemon *self)
{
    ClawtDaemonRender *render;

    if (self->render != NULL)
        return self->render;

    render = g_new0(ClawtDaemonRender, 1);
    render->daemon = self;
    render->context = g_main_context_ref(self->main_context != NULL
                                         ? self->main_context
                                         : g_main_context_default());
    g_mutex_init(&render->lock);
    g_cond_init(&render->cond);
    g_mutex_init(&render->exec_lock);
    render->queued = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           NULL);
    g_queue_init(&render->outstanding);
    g_queue_init(&render->done);
    render->waiters = g_ptr_array_new();
    render->failures = g_ptr_array_new_with_free_func(failure_free);
    render->purging = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, NULL);

    /*
     * Exactly one thread, not exclusive: a pool that keeps one thread is
     * still serial, and it lets the thread go when the fleet is idle.
     */
    render->pool = g_thread_pool_new(render_worker, render, 1, FALSE, NULL);

    self->render = render;

    return render;
}

void
clawt_daemon_render_teardown(ClawtDaemon *self)
{
    ClawtDaemonRender *render;
    GPtrArray *waiters;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    render = self->render;
    if (render == NULL)
        return;

    /*
     * A fleet pass still to plan is dropped (the stop planned what it
     * had left first, clawt_daemon_render_fleet_finish()), and its holds
     * let go while the queue that owns them is still here.
     */
    fleet_cancel(render);

    /*
     * Drained, not dropped: every plan already queued is written before
     * this returns -- the files say what the daemon last decided, and
     * nothing is written after it is gone.  The worker never touches the
     * daemon, so waiting for it here cannot deadlock on it.
     */
    g_thread_pool_free(render->pool, FALSE, TRUE);
    render->pool = NULL;

    /*
     * No quiesce is inside: it holds render_use_lock for the whole
     * wait, and this takes that lock only once the worker has been
     * joined.  A purge that has not reached its wait yet sees a NULL
     * queue and removes the trees with nobody left writing them.
     */
    g_mutex_lock(&render_use_lock);
    self->render = NULL;

    g_mutex_lock(&render->lock);
    render->dead = TRUE;
    g_cond_broadcast(&render->cond);
    if (render->deliver != NULL) {
        g_source_destroy(render->deliver);
        g_clear_pointer(&render->deliver, g_source_unref);
    }
    g_mutex_unlock(&render->lock);

    /*
     * Logged, but nobody is told: an agent start chained on its render
     * must not launch into a daemon that is stopping.  Released only.
     */
    for (;;) {
        Job *job = g_queue_pop_head(&render->done);

        if (job == NULL)
            break;

        g_queue_remove(&render->outstanding, job);
        report_failures(render, job);
        job_free(job);
    }

    /*
     * What is still outstanding is a hold nobody released (its release
     * finds the queue gone and does nothing); everything else was taken
     * inline, and its worker freed it.
     */
    for (;;) {
        Job *job = g_queue_pop_head(&render->outstanding);

        if (job == NULL)
            break;
        if (job->hold)
            job_free(job);
    }

    waiters = render->waiters;
    for (i = 0; i < waiters->len; i++)
        waiter_release(g_ptr_array_index(waiters, i));
    g_ptr_array_unref(waiters);

    g_ptr_array_unref(render->failures);
    g_hash_table_unref(render->queued);
    g_hash_table_unref(render->purging);
    g_mutex_clear(&render->exec_lock);
    g_cond_clear(&render->cond);
    g_mutex_clear(&render->lock);
    g_main_context_unref(render->context);
    g_free(render);
    g_mutex_unlock(&render_use_lock);
}

/* ── Queueing ────────────────────────────────────────────────────── */

static Callback *
callback_new(ClawtDaemonRenderDone done, gpointer data,
             GDestroyNotify destroy)
{
    Callback *callback = g_new0(Callback, 1);

    callback->done = done;
    callback->data = data;
    callback->destroy = destroy;

    return callback;
}

/* Whether @agent_id's files are being moved by agent.rename. */
static gboolean
render_skips_renaming(ClawtDaemon *self, const gchar *agent_id)
{
    return self->renaming != NULL && agent_id != NULL &&
           g_hash_table_contains(self->renaming, agent_id);
}

void
clawt_daemon_render_skip_agent(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtDaemonRender *render;
    GList *link;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(agent_id != NULL);

    /* Main context only: render_get publishes the queue. */
    render = render_get(self);

    g_mutex_lock(&render->lock);
    g_hash_table_replace(render->purging, g_strdup(agent_id),
                         GINT_TO_POINTER(TRUE));

    for (link = render->outstanding.head; link != NULL; link = link->next) {
        Job *job = link->data;

        if (!job->started && !job->taken &&
            g_strcmp0(job->agent_id, agent_id) == 0)
            job->skip = TRUE;
    }
    g_mutex_unlock(&render->lock);
}

void
clawt_daemon_render_quiesce_agent(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtDaemonRender *render;

    g_return_if_fail(self != NULL);
    g_return_if_fail(agent_id != NULL);

    /*
     * The store writer's purge calls this.  render_use_lock is held for
     * the whole wait so teardown cannot free the struct under it.
     * cond_wait releases @lock only, which is what the worker needs to
     * mark the job finished and broadcast.
     */
    g_mutex_lock(&render_use_lock);
    render = self->render;

    if (render == NULL || render->dead) {
        g_mutex_unlock(&render_use_lock);
        return;
    }

    g_mutex_lock(&render->lock);

    for (;;) {
        GList *link;
        gboolean busy = FALSE;

        if (render->dead)
            break;

        for (link = render->outstanding.head; link != NULL;
             link = link->next) {
            Job *job = link->data;

            if (job->hold)
                continue;
            if (g_strcmp0(job->agent_id, agent_id) == 0 && !job->finished) {
                busy = TRUE;
                break;
            }
        }

        if (!busy)
            break;

        g_cond_wait(&render->cond, &render->lock);
    }

    g_mutex_unlock(&render->lock);
    g_mutex_unlock(&render_use_lock);
}

void
clawt_daemon_render_unskip_agent(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtDaemonRender *render;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(agent_id != NULL);

    render = self->render;
    if (render == NULL)
        return;

    g_mutex_lock(&render->lock);
    if (render->purging != NULL)
        g_hash_table_remove(render->purging, agent_id);
    g_mutex_unlock(&render->lock);
}

gboolean
clawt_daemon_render_is_purging(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtDaemonRender *render;
    gboolean purging = FALSE;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (agent_id == NULL)
        return FALSE;

    render = self->render;
    if (render == NULL)
        return FALSE;

    g_mutex_lock(&render->lock);
    if (render->purging != NULL)
        purging = g_hash_table_contains(render->purging, agent_id);
    g_mutex_unlock(&render->lock);

    return purging;
}

guint64
clawt_daemon_render_enqueue(ClawtDaemon           *self,
                            ClawtFilePlan         *plan,
                            ClawtDaemonRenderDone  done,
                            gpointer               data,
                            GDestroyNotify         destroy)
{
    ClawtDaemonRender *render;
    const gchar *agent_id;
    Job *job;
    guint64 seq;
    guint64 for_min;
    guint64 for_max;
    gboolean skip;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);
    g_return_val_if_fail(plan != NULL, 0);

    render = render_get(self);
    agent_id = clawt_file_plan_get_agent_id(plan);
    if (agent_id == NULL)
        agent_id = "";

    /*
     * Not for an agent whose files are moving (agent.rename): a plan
     * names the old workspace, and written after the move it would make
     * that directory again beside the moved one -- a render queued by a
     * reload did, in a test, a write the rename had just moved out from
     * under.  The rename's own reload renders it under the new id.
     */
    skip = render_skips_renaming(self, agent_id);

    g_mutex_lock(&render->lock);

    /*
     * Not while its files are being removed: the plan names directories
     * the purge is about to delete, and applying it afterwards makes
     * them again (VENTURE #465).
     */
    if (render->purging != NULL &&
        g_hash_table_contains(render->purging, agent_id))
        skip = TRUE;

    seq = ++render->seq;

    /*
     * Skipped, but still finished and delivered as the worker finishes a
     * job it skips: @done runs, from the delivery idle, with nothing
     * written.  Only @destroy ran here once, so whoever counted on @done
     * waited for ever -- a fleet pass planning an agent being purged
     * never settled, and every later reply the gate held hung with it
     * (VENTURE #760).
     */
    if (skip) {
        job = g_new0(Job, 1);
        job->agent_id = g_strdup(agent_id);
        job->callbacks = g_ptr_array_new_with_free_func(callback_release);
        g_ptr_array_add(job->callbacks, callback_new(done, data, destroy));
        job->min_seq = job->max_seq = seq;
        job->for_min = job->for_max = seq;
        job->skip = TRUE;
        job->outcome.skipped = TRUE;
        job->started = TRUE;
        job->finished = TRUE;
        g_queue_push_tail(&render->outstanding, job);
        g_queue_push_tail(&render->done, job);
        schedule_delivery(render);
        g_mutex_unlock(&render->lock);

        clawt_file_plan_free(plan);
        return seq;
    }

    for_min = for_max = seq;
    if (render->planning != NULL) {
        for_min = render->planning->first_seq;
        for_max = render->planning->seq;
    }

    /*
     * Folded into this agent's plan that has not started yet, if there
     * is one: it keeps its place in the queue, and the files are written
     * once, with what this later plan says.
     */
    job = g_hash_table_lookup(render->queued, agent_id);

    if (job != NULL && !job->started && !job->taken) {
        clawt_file_plan_absorb(job->plan, plan);
        g_ptr_array_add(job->callbacks, callback_new(done, data, destroy));
        job->max_seq = seq;
        job->for_min = MIN(job->for_min, for_min);
        job->for_max = MAX(job->for_max, for_max);
        g_mutex_unlock(&render->lock);

        return seq;
    }

    job = g_new0(Job, 1);
    job->agent_id = g_strdup(agent_id);
    job->plan = plan;
    job->callbacks = g_ptr_array_new_with_free_func(callback_release);
    g_ptr_array_add(job->callbacks, callback_new(done, data, destroy));
    job->min_seq = seq;
    job->max_seq = seq;
    job->for_min = for_min;
    job->for_max = for_max;

    g_hash_table_replace(render->queued, g_strdup(agent_id), job);
    g_queue_push_tail(&render->outstanding, job);
    g_mutex_unlock(&render->lock);

    g_thread_pool_push(render->pool, job, NULL);

    return seq;
}

gboolean
clawt_daemon_render_run_now(ClawtDaemon           *self,
                            ClawtFilePlan         *plan,
                            ClawtDaemonRenderDone  done,
                            gpointer               data,
                            GDestroyNotify         destroy)
{
    ClawtDaemonRender *render;
    g_autofree gchar *agent_id = NULL;
    g_autoptr(GPtrArray) callbacks = NULL;
    ClawtFilePlanOutcome outcome;
    gboolean ok;
    gboolean skip;
    guint64 seq;
    guint64 for_min;
    Job *job;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(plan != NULL, FALSE);

    render = render_get(self);

    /*
     * A copy: the plan that names the agent is freed below -- absorbed
     * into a queued one, or once applied -- and the failures, the token
     * and the callbacks are all reported after that.  Borrowed, the
     * callbacks were handed freed memory as the agent's id (found by
     * VENTURE #421, whose token went to no agent at all).
     */
    agent_id = g_strdup(clawt_file_plan_get_agent_id(plan));
    if (agent_id == NULL)
        agent_id = g_strdup("");

    callbacks = g_ptr_array_new_with_free_func(callback_release);

    /*
     * As clawt_daemon_render_enqueue(): not while its files move, and
     * not while a purge owns them.  @done still runs, with nothing
     * written, so a caller reading what it left gets an answer.
     */
    skip = render_skips_renaming(self, agent_id);

    /*
     * This agent's plan that has not started yet comes with it, so the
     * two land together and in order -- the queued one's writes first,
     * this one's over them -- and nothing of it is written again later.
     */
    g_mutex_lock(&render->lock);

    if (render->purging != NULL &&
        g_hash_table_contains(render->purging, agent_id))
        skip = TRUE;

    /*
     * Numbered like a queued job, so its failures reach the replies
     * stamped before it: with no number they were 0, below every stamp,
     * and no reply's `refused` list could carry them (VENTURE #828).
     */
    seq = ++render->seq;

    if (skip) {
        g_mutex_unlock(&render->lock);
        clawt_file_plan_free(plan);
        g_ptr_array_add(callbacks, callback_new(done, data, destroy));
        memset(&outcome, 0, sizeof outcome);
        outcome.skipped = TRUE;
        run_callbacks(render, agent_id, callbacks, &outcome);
        run_waiters(render);
        return FALSE;
    }

    for_min = seq;
    job = g_hash_table_lookup(render->queued, agent_id);

    if (job != NULL && !job->started && !job->taken) {
        ClawtFilePlan *queued_plan = g_steal_pointer(&job->plan);

        job->taken = TRUE;
        g_hash_table_remove(render->queued, agent_id);
        g_queue_remove(&render->outstanding, job);
        for_min = MIN(job->for_min, seq);

        while (job->callbacks->len > 0)
            g_ptr_array_add(callbacks,
                            g_ptr_array_steal_index(job->callbacks, 0));

        clawt_file_plan_absorb(queued_plan, plan);
        plan = queued_plan;
    }
    g_mutex_unlock(&render->lock);

    g_ptr_array_add(callbacks, callback_new(done, data, destroy));

    /*
     * On the calling thread, under the lock the worker applies under, so
     * it cannot interleave with a plan the worker is in the middle of.
     * Blocking: only for callers that hold a client waiting on the answer
     * and have no way to answer later (see clawt-daemon-private.h).
     */
    g_mutex_lock(&render->exec_lock);
    clawt_file_plan_apply(plan, &outcome);
    g_mutex_unlock(&render->exec_lock);
    clawt_file_plan_free(plan);

    {
        Job reported = { 0 };

        reported.agent_id = agent_id;
        reported.outcome = outcome;
        reported.min_seq = reported.for_min = for_min;
        reported.max_seq = reported.for_max = seq;
        report_failures(render, &reported);
    }

    clawt_daemon_note_agent_token(self, agent_id, outcome.token);
    run_callbacks(render, agent_id, callbacks, &outcome);
    ok = outcome.failures->len == 0;
    clawt_file_plan_outcome_clear(&outcome);

    /*
     * A queued job taken here left the queue without a delivery, so a
     * waiter that was waiting only for it is run now rather than at
     * whichever unrelated delivery comes next (VENTURE #828).
     */
    run_waiters(render);

    return ok;
}

/* ── Holds ───────────────────────────────────────────────────────── */

gpointer
clawt_daemon_render_hold(ClawtDaemon *self)
{
    ClawtDaemonRender *render;
    Job *job;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    render = render_get(self);

    /*
     * A job with nothing to write, outstanding until its holder lets go:
     * a reply waiting for renders waits for it too, which is how a reply
     * that reports an agent start goes out only once the start is over.
     */
    job = g_new0(Job, 1);
    job->agent_id = g_strdup("");
    job->callbacks = g_ptr_array_new_with_free_func(callback_release);
    job->hold = TRUE;

    g_mutex_lock(&render->lock);
    job->min_seq = job->max_seq = ++render->seq;
    job->for_min = job->for_max = job->min_seq;
    g_queue_push_tail(&render->outstanding, job);
    g_mutex_unlock(&render->lock);

    return job;
}

void
clawt_daemon_render_release(ClawtDaemon *self, gpointer hold)
{
    ClawtDaemonRender *render;
    Job *job = hold;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    render = self->render;
    if (render == NULL || hold == NULL)
        return;

    /* Only a hold this queue still has: one torn down with it is gone. */
    g_mutex_lock(&render->lock);
    if (g_queue_find(&render->outstanding, job) != NULL && job->hold &&
        !job->finished) {
        job->finished = TRUE;
        g_queue_push_tail(&render->done, job);
        schedule_delivery(render);
        g_cond_broadcast(&render->cond);
    }
    g_mutex_unlock(&render->lock);
}

/* ── The fleet pass ──────────────────────────────────────────────── */

static ClawtDaemonRenderPlanHook plan_hook;
static gpointer plan_hook_data;

void
clawt_daemon_render_set_plan_hook(ClawtDaemonRenderPlanHook hook,
                                  gpointer                  data)
{
    plan_hook = hook;
    plan_hook_data = data;
}

static FleetPass *
fleet_pass_new(ClawtDaemon *daemon)
{
    FleetPass *pass = g_new0(FleetPass, 1);

    pass->ref = 1;
    pass->daemon = daemon;
    pass->holds = g_ptr_array_new();

    return pass;
}

static FleetPass *
fleet_pass_ref(FleetPass *pass)
{
    pass->ref++;
    return pass;
}

/*
 * Never releases a hold: by the time the last reference goes at a
 * teardown the queue may have freed them, and fleet_cancel() has
 * already let go of the ones it could.
 */
static void
fleet_pass_unref(gpointer data)
{
    FleetPass *pass = data;

    if (--pass->ref > 0)
        return;

    g_clear_pointer(&pass->ids, g_ptr_array_unref);
    g_ptr_array_unref(pass->holds);
    g_free(pass);
}

static void
fleet_pass_add_hold(FleetPass *pass, gpointer hold)
{
    Job *job = hold;

    g_ptr_array_add(pass->holds, hold);
    pass->seq = MAX(pass->seq, job->max_seq);
    pass->first_seq = (pass->first_seq == 0)
        ? job->min_seq : MIN(pass->first_seq, job->min_seq);
}

/* Both over -- every agent planned, every plan landed: holds let go. */
static void
fleet_pass_settle(FleetPass *pass)
{
    guint i;

    if (!pass->planned || pass->pending > 0)
        return;

    for (i = 0; i < pass->holds->len; i++)
        clawt_daemon_render_release(pass->daemon,
                                    g_ptr_array_index(pass->holds, i));
    g_ptr_array_set_size(pass->holds, 0);
}

static void
on_fleet_plan_landed(ClawtDaemon                *self,
                     const gchar                *agent_id,
                     const ClawtFilePlanOutcome *outcome,
                     gpointer                    data)
{
    FleetPass *pass = data;

    (void)outcome;

    clawt_daemon_render_agent_landed(self, agent_id);

    if (pass->pending > 0)
        pass->pending--;
    fleet_pass_settle(pass);
}

/*
 * A refusal by the config, kept as a failure numbered with the pass's
 * newest hold: every reply the pass is holding was stamped before that,
 * so the gate's late `refused` list carries it (add_late_refusals()).
 */
static void
fleet_note_refusal(ClawtDaemonRender *render, FleetPass *pass,
                   const gchar *agent_id, const gchar *message)
{
    Failure *kept = g_new0(Failure, 1);

    kept->min_seq = pass->first_seq;
    kept->max_seq = pass->seq;
    kept->agent_id = g_strdup(agent_id);
    kept->message = g_strdup(message);
    kept->report = CLAWT_FILE_PLAN_REPORT_REFUSE;
    g_ptr_array_add(render->failures, kept);

    if (render->failures->len > RENDER_FAILURES_KEPT)
        g_ptr_array_remove_range(render->failures, 0,
                                 render->failures->len -
                                 RENDER_FAILURES_KEPT);
}

/*
 * The agents a pass will plan, read when it begins rather than when it
 * was asked for: one created in between is part of the fleet the
 * waiting replies describe.
 */
static void
fleet_pass_begin(FleetPass *pass)
{
    GPtrArray *agents;
    guint i;

    pass->ids = g_ptr_array_new_with_free_func(g_free);

    agents = (pass->daemon->agents != NULL)
        ? clawt_agent_manager_list(pass->daemon->agents) : NULL;

    for (i = 0; agents != NULL && i < agents->len; i++)
        g_ptr_array_add(pass->ids,
                        g_strdup(clawt_agent_get_id(
                            g_ptr_array_index(agents, i))));
}

/* Plans the pass's next agent; FALSE once there is none. */
static gboolean
fleet_plan_next(ClawtDaemonRender *render, FleetPass *pass)
{
    const gchar *agent_id;
    g_autofree gchar *refused = NULL;
    gboolean taken;

    if (pass->ids == NULL)
        fleet_pass_begin(pass);

    if (pass->next >= pass->ids->len)
        return FALSE;

    agent_id = g_ptr_array_index(pass->ids, pass->next);
    pass->next++;

    if (plan_hook != NULL)
        plan_hook(plan_hook_data);

    /* Counted first: nothing lands inside the call, but say so anyway. */
    pass->pending++;
    render->planning = pass;
    taken = clawt_daemon_render_plan_agent(render->daemon, agent_id,
                                           on_fleet_plan_landed,
                                           fleet_pass_ref(pass),
                                           fleet_pass_unref, &refused);
    render->planning = NULL;

    /* FALSE is "not taken" on every path: the reference is still ours. */
    if (!taken) {
        pass->pending--;
        fleet_pass_unref(pass);
    }

    if (refused != NULL)
        fleet_note_refusal(render, pass, agent_id, refused);

    return TRUE;
}

static void fleet_schedule(ClawtDaemonRender *render);

/*
 * The pass that has planned its last agent leaves the queue -- its plans
 * still hold it until they land -- and the calls that arrived while it
 * was planning start the one after it.
 */
static void
fleet_pass_planned(ClawtDaemonRender *render)
{
    FleetPass *pass = g_steal_pointer(&render->fleet);

    pass->planned = TRUE;
    fleet_pass_settle(pass);
    fleet_pass_unref(pass);

    if (render->fleet_again != NULL && render->fleet_again->len > 0) {
        GPtrArray *again = g_steal_pointer(&render->fleet_again);
        guint i;

        render->fleet = fleet_pass_new(render->daemon);
        for (i = 0; i < again->len; i++)
            fleet_pass_add_hold(render->fleet, g_ptr_array_index(again, i));
        g_ptr_array_unref(again);
        fleet_schedule(render);
    }
}

static gboolean
fleet_slice(gpointer user_data)
{
    ClawtDaemonRender *render = user_data;
    gint64 began = g_get_monotonic_time();

    g_object_ref(render->daemon);

    while (fleet_plan_next(render, render->fleet)) {
        if (g_get_monotonic_time() - began >= RENDER_FLEET_SLICE_USEC) {
            g_object_unref(render->daemon);
            return G_SOURCE_CONTINUE;
        }
    }

    g_clear_pointer(&render->fleet_source, g_source_unref);
    fleet_pass_planned(render);
    g_object_unref(render->daemon);

    return G_SOURCE_REMOVE;
}

/*
 * On the daemon's context by name, not the ambient one: an embedded
 * daemon's loop is not the default (AGENTS.md, main contexts).
 */
static void
fleet_schedule(ClawtDaemonRender *render)
{
    if (render->fleet_source != NULL)
        return;

    render->fleet_source = g_idle_source_new();
    g_source_set_priority(render->fleet_source, G_PRIORITY_DEFAULT);
    g_source_set_callback(render->fleet_source, fleet_slice, render, NULL);
    g_source_set_static_name(render->fleet_source, "clawtilla fleet render");
    g_source_attach(render->fleet_source, render->context);
}

static void
fleet_cancel(ClawtDaemonRender *render)
{
    guint i;

    if (render->fleet_source != NULL) {
        g_source_destroy(render->fleet_source);
        g_clear_pointer(&render->fleet_source, g_source_unref);
    }

    if (render->fleet != NULL) {
        FleetPass *pass = g_steal_pointer(&render->fleet);

        for (i = 0; i < pass->holds->len; i++)
            clawt_daemon_render_release(render->daemon,
                                        g_ptr_array_index(pass->holds, i));
        g_ptr_array_set_size(pass->holds, 0);
        fleet_pass_unref(pass);
    }

    if (render->fleet_again != NULL) {
        for (i = 0; i < render->fleet_again->len; i++)
            clawt_daemon_render_release(render->daemon,
                                        g_ptr_array_index(render->fleet_again,
                                                          i));
        g_clear_pointer(&render->fleet_again, g_ptr_array_unref);
    }
}

void
clawt_daemon_render_fleet_queue(ClawtDaemon *self)
{
    ClawtDaemonRender *render;
    gpointer hold;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    render = render_get(self);
    hold = clawt_daemon_render_hold(self);

    /*
     * Not begun: this call's change is read when it does, so it rides
     * along -- two quick changes are one pass, and one write per file.
     */
    if (render->fleet == NULL) {
        render->fleet = fleet_pass_new(self);
        fleet_pass_add_hold(render->fleet, hold);
        fleet_schedule(render);
        return;
    }

    if (render->fleet->ids == NULL) {
        fleet_pass_add_hold(render->fleet, hold);
        return;
    }

    /*
     * Under way: agents it has already planned were planned before this
     * change, so one more pass follows it, whatever arrives meanwhile.
     */
    if (render->fleet_again == NULL)
        render->fleet_again = g_ptr_array_new();
    g_ptr_array_add(render->fleet_again, hold);
}

void
clawt_daemon_render_fleet_finish(ClawtDaemon *self)
{
    ClawtDaemonRender *render;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    render = self->render;
    if (render == NULL)
        return;

    while (render->fleet != NULL) {
        while (fleet_plan_next(render, render->fleet))
            ;

        if (render->fleet_source != NULL) {
            g_source_destroy(render->fleet_source);
            g_clear_pointer(&render->fleet_source, g_source_unref);
        }

        /* A pass queued behind it is planned now too. */
        fleet_pass_planned(render);
    }
}

/* ── Waiting ─────────────────────────────────────────────────────── */

guint64
clawt_daemon_render_stamp(ClawtDaemon *self)
{
    guint64 seq;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

    if (self->render == NULL)
        return 0;

    g_mutex_lock(&self->render->lock);
    seq = self->render->seq;
    g_mutex_unlock(&self->render->lock);

    return seq;
}

gboolean
clawt_daemon_render_pending_since(ClawtDaemon *self, guint64 stamp)
{
    ClawtDaemonRender *render;
    GList *l;
    gboolean pending = FALSE;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    render = self->render;
    if (render == NULL)
        return FALSE;

    g_mutex_lock(&render->lock);
    for (l = render->outstanding.head; l != NULL; l = l->next) {
        Job *job = l->data;

        if (job->max_seq > stamp) {
            pending = TRUE;
            break;
        }
    }
    g_mutex_unlock(&render->lock);

    return pending;
}

void
clawt_daemon_render_after(ClawtDaemon            *self,
                          guint64                 seq,
                          ClawtDaemonRenderAfter  func,
                          gpointer                data,
                          GDestroyNotify          destroy)
{
    ClawtDaemonRender *render;
    Waiter *waiter;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(func != NULL);

    render = render_get(self);

    if (render_settled(render, seq)) {
        func(self, data);
        if (destroy != NULL)
            destroy(data);
        return;
    }

    waiter = g_new0(Waiter, 1);
    waiter->seq = seq;
    waiter->func = func;
    waiter->data = data;
    waiter->destroy = destroy;
    g_ptr_array_add(render->waiters, waiter);
}

void
clawt_daemon_render_flush(ClawtDaemon *self)
{
    ClawtDaemonRender *render;
    guint64 target;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /*
     * The test-only contract, checked: never inside a request over a
     * connection, which the reply gate holds instead.  A nested run of
     * the daemon's loop is acceptable only where nothing is being served.
     */
    g_return_if_fail(self->ipc_server == NULL ||
                     !clawt_ipc_server_can_defer(self->ipc_server));

    render = self->render;
    if (render == NULL)
        return;

    /*
     * Everything queued so far -- writes, and the holds an agent start
     * keeps -- landed and delivered, by running the daemon's context
     * until it has: a start needs the loop to finish (its computer's
     * task, its launch), so only running it lets one end.
     *
     * In-process only: what calls this has no connection to answer
     * later (a test, or an embedding with no IPC), so it is the one
     * waiting.  A request over a connection is held by the reply gate
     * instead, and nothing on the loop reaches this.
     */
    g_mutex_lock(&render->lock);
    target = render->seq;
    g_mutex_unlock(&render->lock);

    /*
     * Pushed as well as iterated, as the context is when the daemon runs
     * it.  Iterating does not push, so a callback dispatched here -- a
     * render's own, a start chained on it, or any source of the loop --
     * would otherwise see the caller's thread-default, and whatever it
     * attaches to "the" context (libsoup attaches the sources of a
     * request in flight from inside its own callbacks; g_task_new() takes
     * the thread-default) goes to a loop nobody runs.  An in-process
     * broker.serve lost its tailscaled answer exactly so in the config
     * save wait (VENTURE #400); this wait had the same shape.
     */
    g_main_context_push_thread_default(render->context);

    deliver(render);

    while (!render_settled(render, target))
        g_main_context_iteration(render->context, TRUE);

    g_main_context_pop_thread_default(render->context);
}

GPtrArray *
clawt_daemon_render_failures_between(ClawtDaemon *self,
                                     guint64      stamp,
                                     guint64      until)
{
    GPtrArray *out;
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    out = clawt_daemon_render_refusals_new();

    if (self->render == NULL)
        return out;

    for (i = 0; i < self->render->failures->len; i++) {
        Failure *failure = g_ptr_array_index(self->render->failures, i);
        RenderRefusal *refusal;

        /*
         * Attributed to requests stamp+1..until: a failure numbered for
         * a later request is that request's, and a held reply used to
         * carry every failure that landed while it waited, whoever's it
         * was.
         */
        if (failure->max_seq <= stamp || failure->min_seq > until ||
            failure->report != CLAWT_FILE_PLAN_REPORT_REFUSE)
            continue;

        refusal = g_new0(RenderRefusal, 1);
        refusal->agent_id = g_strdup(failure->agent_id);
        refusal->message = g_strdup(failure->message);
        g_ptr_array_add(out, refusal);
    }

    return out;
}

/* ── Replies that wait for a render ──────────────────────────────── */

/*
 * The render's refusals, added to the reply's `refused` list when it has
 * one -- every handler that re-renders the fleet gives it one
 * (clawt_daemon_add_render_refusals()), and a write that failed on the
 * worker is a refusal exactly as one that failed inline was.
 */
static void
add_late_refusals(ClawtDaemon *self, JsonNode *reply, guint64 stamp,
                  guint64 until)
{
    g_autoptr(GPtrArray) refusals = NULL;
    JsonObject *frame;
    JsonObject *payload;
    JsonArray *refused;
    guint i;

    if (reply == NULL || !JSON_NODE_HOLDS_OBJECT(reply))
        return;

    frame = json_node_get_object(reply);
    if (!json_object_has_member(frame, "payload") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(frame, "payload")))
        return;

    payload = json_object_get_object_member(frame, "payload");
    if (!json_object_has_member(payload, "refused") ||
        !JSON_NODE_HOLDS_ARRAY(json_object_get_member(payload, "refused")))
        return;

    refused = json_object_get_array_member(payload, "refused");
    refusals = clawt_daemon_render_failures_between(self, stamp, until);

    for (i = 0; i < refusals->len; i++) {
        RenderRefusal *refusal = g_ptr_array_index(refusals, i);
        JsonObject *entry = json_object_new();

        json_object_set_string_member(entry, "agent", refusal->agent_id);
        json_object_set_string_member(entry, "message", refusal->message);
        json_array_add_object_element(refused, entry);
    }
}

typedef struct {
    ClawtIpcPending *pending;
    JsonNode        *reply;
    guint64          stamp;
    guint64          until;   /* the newest request the reply describes */
} HeldReply;

static void
held_reply_release(gpointer data)
{
    HeldReply *held = data;

    /* Never sent: the daemon stopped first.  Said rather than dropped. */
    if (held->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&held->pending),
                                  g_steal_pointer(&held->reply));
    g_clear_pointer(&held->reply, json_node_unref);
    g_free(held);
}

static void
on_held_reply_rendered(ClawtDaemon *self, gpointer data)
{
    HeldReply *held = data;

    add_late_refusals(self, held->reply, held->stamp, held->until);
    clawt_ipc_pending_respond(g_steal_pointer(&held->pending),
                              g_steal_pointer(&held->reply));
}

guint64
clawt_daemon_render_reply_stamp(gpointer user_data)
{
    return clawt_daemon_render_stamp(CLAWT_DAEMON(user_data));
}

gboolean
clawt_daemon_render_reply_gate(ClawtIpcPending *pending,
                               guint64          stamp,
                               JsonNode        *response,
                               gpointer         user_data)
{
    ClawtDaemon *self = CLAWT_DAEMON(user_data);
    HeldReply *held;

    /*
     * Nothing queued since the request arrived is still being written:
     * it goes at once.  Most replies.  But what it queued may already
     * have landed -- a reply deferred until its config save, or a fleet
     * pass that ran while something else turned the loop -- and the
     * failures that left behind are still this reply's: "nothing
     * pending" is not "nothing refused" (VENTURE #370).
     */
    if (!clawt_daemon_render_pending_since(self, stamp)) {
        add_late_refusals(self, response, stamp,
                          clawt_daemon_render_stamp(self));
        return FALSE;
    }

    held = g_new0(HeldReply, 1);
    held->pending = pending;
    held->reply = response;
    held->stamp = stamp;
    held->until = clawt_daemon_render_stamp(self);

    /* Until everything queued *now* has landed: what the reply implies. */
    clawt_daemon_render_after(self, held->until,
                              on_held_reply_rendered, held,
                              held_reply_release);
    return TRUE;
}

JsonNode *
clawt_daemon_render_settle_in_process(ClawtDaemon *self,
                                      guint64      stamp,
                                      JsonNode    *reply)
{
    guint64 until;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), reply);

    if (reply == NULL)
        return reply;

    /*
     * Added whether or not anything is still pending: a request that
     * waited for its config save turned the loop meanwhile, and the
     * fleet pass it queued can have planned, refused and landed before
     * this is reached -- which, under load, left agent.set answering an
     * empty `refused` list one run in seven (VENTURE #370).
     */
    until = clawt_daemon_render_stamp(self);
    if (clawt_daemon_render_pending_since(self, stamp))
        clawt_daemon_render_flush(self);
    add_late_refusals(self, reply, stamp, until);

    return reply;
}
