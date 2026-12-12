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
    gboolean              started;     /* the worker has it */
    gboolean              finished;    /* the worker is done with it */
    gboolean              taken;       /* run inline instead; worker frees */
    gboolean              hold;        /* no plan: released by its holder */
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
};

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
    g_mutex_unlock(&render->lock);

    g_mutex_lock(&render->exec_lock);
    clawt_file_plan_apply(job->plan, &job->outcome);
    g_mutex_unlock(&render->exec_lock);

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
        kept->min_seq = job->min_seq;
        kept->max_seq = job->max_seq;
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
     * Drained, not dropped: every plan already queued is written before
     * this returns -- the files say what the daemon last decided, and
     * nothing is written after it is gone.  The worker never touches the
     * daemon, so waiting for it here cannot deadlock on it.
     */
    g_thread_pool_free(render->pool, FALSE, TRUE);
    render->pool = NULL;

    g_mutex_lock(&render->lock);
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
    g_mutex_clear(&render->exec_lock);
    g_cond_clear(&render->cond);
    g_mutex_clear(&render->lock);
    g_main_context_unref(render->context);
    g_free(render);

    self->render = NULL;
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

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);
    g_return_val_if_fail(plan != NULL, 0);

    render = render_get(self);
    agent_id = clawt_file_plan_get_agent_id(plan);
    if (agent_id == NULL)
        agent_id = "";

    g_mutex_lock(&render->lock);
    seq = ++render->seq;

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
     * This agent's plan that has not started yet comes with it, so the
     * two land together and in order -- the queued one's writes first,
     * this one's over them -- and nothing of it is written again later.
     */
    g_mutex_lock(&render->lock);
    job = g_hash_table_lookup(render->queued, agent_id);

    if (job != NULL && !job->started && !job->taken) {
        ClawtFilePlan *queued_plan = g_steal_pointer(&job->plan);

        job->taken = TRUE;
        g_hash_table_remove(render->queued, agent_id);
        g_queue_remove(&render->outstanding, job);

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
        report_failures(render, &reported);
    }

    clawt_daemon_note_agent_token(self, agent_id, outcome.token);
    run_callbacks(render, agent_id, callbacks, &outcome);
    ok = outcome.failures->len == 0;
    clawt_file_plan_outcome_clear(&outcome);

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
clawt_daemon_render_failures_since(ClawtDaemon *self, guint64 stamp)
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

        if (failure->max_seq <= stamp ||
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
add_late_refusals(ClawtDaemon *self, JsonNode *reply, guint64 stamp)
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
    refusals = clawt_daemon_render_failures_since(self, stamp);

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

    add_late_refusals(self, held->reply, held->stamp);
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
     * Nothing queued since the request arrived: nothing it could depend
     * on is still being written, and it goes at once.  Most replies.
     */
    if (!clawt_daemon_render_pending_since(self, stamp))
        return FALSE;

    held = g_new0(HeldReply, 1);
    held->pending = pending;
    held->reply = response;
    held->stamp = stamp;

    /* Until everything queued *now* has landed: what the reply implies. */
    clawt_daemon_render_after(self, clawt_daemon_render_stamp(self),
                              on_held_reply_rendered, held,
                              held_reply_release);
    return TRUE;
}

JsonNode *
clawt_daemon_render_settle_in_process(ClawtDaemon *self,
                                      guint64      stamp,
                                      JsonNode    *reply)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), reply);

    if (reply == NULL || !clawt_daemon_render_pending_since(self, stamp))
        return reply;

    clawt_daemon_render_flush(self);
    add_late_refusals(self, reply, stamp);

    return reply;
}
