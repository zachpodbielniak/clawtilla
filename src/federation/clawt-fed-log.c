/*
 * clawt-fed-log.c - Federation's record of what arrived, off the loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "federation/clawt-fed-log.h"
#include "clawt-store-writer.h"

/*
 * Shared by its owner and every job, so a write the disk still holds
 * when the owner lets go has everything it touches.
 */
struct _ClawtFedLog {
    gatomicrefcount  ref_count;
    ClawtFedStore   *store;      /* the worker's, from the first job on */
    GMainContext    *context;    /* owned until closed */
    GThreadPool     *pool;       /* one thread: the order is the queue's */
    gboolean         closed;     /* main context only */

    GMutex           lock;
    GCond            cond;
    guint            queued;     /* jobs not finished */
    guint            audits;     /* ... that are audit rows */
    guint            dropped;    /* rows not taken since the last that was */
};

typedef enum {
    JOB_NONCE,
    JOB_AUDIT,
    JOB_LIST,
    JOB_PRUNE
} JobKind;

/* A caller of clawt_fed_log_audit_list_wait(), waiting on the log's cond. */
typedef struct {
    gboolean   done;
    JsonArray *entries;
} ListWait;

typedef struct {
    JobKind            kind;
    ClawtFedLog       *log;         /* owned */
    GMainContext      *context;     /* owned: where the answer goes */
    gchar             *fleet;       /* JOB_NONCE; JOB_LIST: the peer */
    gchar             *nonce;
    gint64             time;        /* JOB_NONCE; JOB_PRUNE: the audit's */
    gint64             nonces_before;
    JsonObject        *entry;       /* JOB_AUDIT: this job's own copy */
    guint              limit;
    ClawtFedLogStored  stored;
    ClawtFedLogListed  listed;
    gpointer           user_data;
    gboolean           ok;          /* what became of it */
    JsonArray         *entries;
    ListWait          *wait;
} Job;

static void
log_unref(
    ClawtFedLog *self
){
    if (!g_atomic_ref_count_dec(&self->ref_count))
        return;
    g_clear_object(&self->store);
    g_clear_pointer(&self->context, g_main_context_unref);
    g_cond_clear(&self->cond);
    g_mutex_clear(&self->lock);
    g_free(self);
}

static void
job_free(
    gpointer data
){
    Job *job = data;

    g_clear_pointer(&job->context, g_main_context_unref);
    g_clear_pointer(&job->entry, json_object_unref);
    g_clear_pointer(&job->entries, json_array_unref);
    g_free(job->fleet);
    g_free(job->nonce);
    log_unref(job->log);
    g_free(job);
}

/* On the owner's context: the answer, unless it has let go. */
static gboolean
on_job_done(
    gpointer data
){
    Job *job = data;

    if (job->log->closed)
        return G_SOURCE_REMOVE;
    if (job->kind == JOB_NONCE)
        job->stored(job->ok, job->user_data);
    else
        job->listed(g_steal_pointer(&job->entries), job->user_data);
    return G_SOURCE_REMOVE;
}

static void
run_job(
    gpointer data,
    gpointer user_data
){
    Job *job = data;
    ClawtFedLog *self = job->log;
    g_autoptr(GError) error = NULL;

    (void)user_data;
    switch (job->kind) {
    case JOB_NONCE:
        job->ok = clawt_fed_store_nonce_add(self->store, job->fleet, job->nonce, job->time,
                                            &error);
        if (!job->ok)
            g_warning("federation: a nonce was not recorded, so what it came with is "
                      "refused: %s", error->message);
        break;
    case JOB_AUDIT:
        clawt_fed_store_audit_add(self->store, job->entry);
        break;
    case JOB_LIST:
        job->entries = clawt_fed_store_audit_list(self->store, job->fleet, job->limit);
        break;
    case JOB_PRUNE:
        clawt_fed_store_audit_prune(self->store, job->time);
        clawt_fed_store_nonces_prune(self->store, job->nonces_before);
        break;
    }

    g_mutex_lock(&self->lock);
    self->queued--;
    if (job->kind == JOB_AUDIT)
        self->audits--;
    if (job->wait != NULL) {
        job->wait->entries = g_steal_pointer(&job->entries);
        job->wait->done = TRUE;
    }
    g_cond_broadcast(&self->cond);
    g_mutex_unlock(&self->lock);

    if (job->stored != NULL || job->listed != NULL) {
        g_autoptr(GMainContext) context = g_steal_pointer(&job->context);

        /*
         * One source each, at one priority, attached by one thread: they
         * are dispatched in the order the writes were asked for.
         */
        clawt_store_writer_return(context, on_job_done, job, job_free);
        return;
    }
    job_free(job);
}

static Job *
job_new(
    ClawtFedLog *self,
    JobKind      kind
){
    Job *job = g_new0(Job, 1);

    g_atomic_ref_count_inc(&self->ref_count);
    job->log = self;
    job->kind = kind;
    job->context = g_main_context_ref(self->context);
    return job;
}

static void
push(
    ClawtFedLog *self,
    Job         *job
){
    g_mutex_lock(&self->lock);
    self->queued++;
    if (job->kind == JOB_AUDIT)
        self->audits++;
    g_mutex_unlock(&self->lock);
    g_thread_pool_push(self->pool, job, NULL);
}

ClawtFedLog *
clawt_fed_log_new(
    ClawtFedStore *store,
    GMainContext  *context
){
    ClawtFedLog *self;

    g_return_val_if_fail(CLAWT_IS_FED_STORE(store), NULL);

    self = g_new0(ClawtFedLog, 1);
    g_atomic_ref_count_init(&self->ref_count);
    g_mutex_init(&self->lock);
    g_cond_init(&self->cond);
    self->store = g_object_ref(store);
    self->context = g_main_context_ref(context != NULL ? context : g_main_context_default());
    self->pool = g_thread_pool_new(run_job, NULL, 1, FALSE, NULL);
    return self;
}

void
clawt_fed_log_nonce(
    ClawtFedLog       *self,
    const gchar       *fleet,
    const gchar       *nonce,
    gint64             time,
    ClawtFedLogStored  stored,
    gpointer           user_data
){
    Job *job;

    g_return_if_fail(self != NULL && !self->closed);
    g_return_if_fail(fleet != NULL && nonce != NULL && stored != NULL);

    job = job_new(self, JOB_NONCE);
    job->fleet = g_strdup(fleet);
    job->nonce = g_strdup(nonce);
    job->time = time;
    job->stored = stored;
    job->user_data = user_data;
    push(self, job);
}

/* A row of its own: json-glib's objects are not shared between threads. */
static JsonObject *
copy_entry(
    JsonObject *entry
){
    static const gchar *const members[] = { "direction", "peer", "kind", "outcome", "detail" };
    JsonObject *copy = json_object_new();
    guint i;

    json_object_set_int_member(copy, "time",
                               json_object_get_int_member_with_default(entry, "time", 0));
    for (i = 0; i < G_N_ELEMENTS(members); i++)
        json_object_set_string_member(copy, members[i],
            json_object_get_string_member_with_default(entry, members[i], ""));
    return copy;
}

void
clawt_fed_log_audit(
    ClawtFedLog *self,
    JsonObject  *entry
){
    Job *job;
    guint dropped = 0;
    gboolean full;

    g_return_if_fail(self != NULL && !self->closed);
    g_return_if_fail(entry != NULL);

    g_mutex_lock(&self->lock);
    full = self->audits >= CLAWT_FED_LOG_AUDIT_MAX;
    if (full)
        self->dropped++;
    else
        dropped = self->dropped;
    if (!full)
        self->dropped = 0;
    g_mutex_unlock(&self->lock);

    if (full)
        return;
    if (dropped > 0)
        g_warning("federation: %u audit row(s) were dropped while the disk held %d",
                  dropped, CLAWT_FED_LOG_AUDIT_MAX);
    job = job_new(self, JOB_AUDIT);
    job->entry = copy_entry(entry);
    push(self, job);
}

void
clawt_fed_log_audit_list(
    ClawtFedLog       *self,
    const gchar       *peer,
    guint              limit,
    ClawtFedLogListed  listed,
    gpointer           user_data
){
    Job *job;

    g_return_if_fail(self != NULL && !self->closed);
    g_return_if_fail(listed != NULL);

    job = job_new(self, JOB_LIST);
    job->fleet = g_strdup(peer);
    job->limit = limit;
    job->listed = listed;
    job->user_data = user_data;
    push(self, job);
}

JsonArray *
clawt_fed_log_audit_list_wait(
    ClawtFedLog *self,
    const gchar *peer,
    guint        limit
){
    ListWait wait = { FALSE, NULL };
    Job *job;

    g_return_val_if_fail(self != NULL && !self->closed, json_array_new());

    job = job_new(self, JOB_LIST);
    job->fleet = g_strdup(peer);
    job->limit = limit;
    job->wait = &wait;
    push(self, job);

    g_mutex_lock(&self->lock);
    while (!wait.done)
        g_cond_wait(&self->cond, &self->lock);
    g_mutex_unlock(&self->lock);
    return wait.entries;
}

void
clawt_fed_log_prune(
    ClawtFedLog *self,
    gint64       audit_before,
    gint64       nonces_before
){
    Job *job;

    g_return_if_fail(self != NULL && !self->closed);

    job = job_new(self, JOB_PRUNE);
    job->time = audit_before;
    job->nonces_before = nonces_before;
    push(self, job);
}

gboolean
clawt_fed_log_close(
    ClawtFedLog *self,
    guint        wait_ms
){
    gint64 until = g_get_monotonic_time() + (gint64)wait_ms * 1000;
    guint left;

    g_return_val_if_fail(self != NULL && !self->closed, FALSE);

    self->closed = TRUE;
    g_mutex_lock(&self->lock);
    while (self->queued > 0 && g_cond_wait_until(&self->cond, &self->lock, until))
        ;
    left = self->queued;
    g_mutex_unlock(&self->lock);
    if (left > 0)
        g_warning("federation: the disk still held %u write(s) of log.db after %u ms; "
                  "not waiting for them", left, wait_ms);

    /* Not waited for: what is still running ends when its disk lets it. */
    g_thread_pool_free(self->pool, FALSE, FALSE);
    log_unref(self);
    return left == 0;
}
