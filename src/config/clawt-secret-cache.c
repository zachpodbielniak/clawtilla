/*
 * clawt-secret-cache.c - Secrets asked for without waiting on the loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Each of the daemon's doors that needs a credential resolved it where it
 * stood, on the loop, and each was found and fixed by itself: the webhook
 * listener, the inboxes, the notifiers.  The wait is the bug and it is in
 * the resolve, so the resolve is what has to know better.
 */

#include "clawtilla.h"

#include "clawt-secret-cache.h"
#include "config/clawt-secret-cache-private.h"
#include "config/clawt-secret-ref-private.h"

#include <string.h>

/*
 * How long a program's answer is current.  Long enough that a tool called
 * ten times in a turn asks a password manager once; short enough that a
 * secret rotated in it is picked up without a reload.
 */
#define FRESH_USEC (60 * G_USEC_PER_SEC)

/*
 * How long a failure is left alone before a read asks again of its own
 * accord.  At the next read rather than on a timer: a password manager
 * that prompts would otherwise prompt all night for a phone nobody is
 * waiting on.
 */
#define RETRY_USEC (15 * G_USEC_PER_SEC)

/*
 * How long after it first fails a secret's last good value goes on being
 * used.  Long enough for a password manager locked overnight; not for
 * ever, because one that leaves with an error may as well have had the
 * entry deleted from it.
 */
#define KEEP_USEC (G_GINT64_CONSTANT(24) * 60 * 60 * G_USEC_PER_SEC)

typedef struct {
    ClawtSecretCacheFunc func;
    gpointer             user_data;
} Waiter;

/* One secret, found by its reference ("command:pass show ntfy"). */
typedef struct {
    ClawtSecretRef *ref;
    gchar          *used_by;      /* the first to need it, for messages */
    gchar          *value;        /* the last one that resolved */
    gint64          answered_at;  /* monotonic, of @value; 0 for expired */
    GError         *problem;      /* why the last attempt failed */
    gint64          failed_at;    /* monotonic, of that attempt; 0: go again */
    gint64          failing_since; /* of the first since it last worked, or 0 */
    gboolean        recheck;      /* expired, and not answered since */
    gboolean        forgotten;    /* named no more: goes when it answers */
    gboolean        asking;       /* its program is running */
    gboolean        again;        /* and may answer with an old value */
    guint           handing_out;  /* its waiters are being called */
    GQueue          waiting;      /* Waiter* */
} Entry;

struct _ClawtSecretCache {
    GObject parent_instance;

    ClawtConfig  *config;     /* owned */
    GMainContext *context;    /* where the answers arrive */
    GHashTable   *entries;    /* described reference -> Entry* */
};

G_DEFINE_FINAL_TYPE(ClawtSecretCache, clawt_secret_cache, G_TYPE_OBJECT)

static void
wipe(gchar *value)
{
    if (value == NULL)
        return;

    memset(value, 0, strlen(value));
    g_free(value);
}

static void
entry_free(gpointer data)
{
    Entry *entry = data;

    clawt_secret_ref_free(entry->ref);
    g_free(entry->used_by);
    wipe(entry->value);
    g_clear_error(&entry->problem);
    /* Nobody waits: a program under way holds the cache until it ends. */
    g_queue_clear_full(&entry->waiting, g_free);
    g_free(entry);
}

static void
clawt_secret_cache_finalize(GObject *object)
{
    ClawtSecretCache *self = CLAWT_SECRET_CACHE(object);

    g_clear_object(&self->config);
    g_clear_pointer(&self->entries, g_hash_table_unref);
    g_clear_pointer(&self->context, g_main_context_unref);

    G_OBJECT_CLASS(clawt_secret_cache_parent_class)->finalize(object);
}

static void
clawt_secret_cache_class_init(ClawtSecretCacheClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_secret_cache_finalize;
}

static void
clawt_secret_cache_init(ClawtSecretCache *self)
{
    self->context = g_main_context_ref_thread_default();
    self->entries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                          entry_free);
}

ClawtSecretCache *
clawt_secret_cache_new(void)
{
    return g_object_new(CLAWT_TYPE_SECRET_CACHE, NULL);
}

void
clawt_secret_cache_set_config(ClawtSecretCache *self, ClawtConfig *config)
{
    g_return_if_fail(CLAWT_IS_SECRET_CACHE(self));
    g_return_if_fail(CLAWT_IS_CONFIG(config));

    g_set_object(&self->config, config);
}

/* Whether resolving @ref runs a program, which is the one that waits. */
static gboolean
runs_a_program(ClawtSecretRef *ref)
{
    return clawt_secret_ref_get_backend(ref) == CLAWT_SECRET_BACKEND_COMMAND;
}

static Entry *
entry_find(ClawtSecretCache *self, ClawtSecretRef *ref)
{
    g_autofree gchar *key = clawt_secret_ref_describe(ref);

    return g_hash_table_lookup(self->entries, key);
}

static Entry *
entry_ensure(ClawtSecretCache *self, ClawtSecretRef *ref,
             const gchar *used_by)
{
    g_autofree gchar *key = clawt_secret_ref_describe(ref);
    Entry *entry = g_hash_table_lookup(self->entries, key);

    if (entry == NULL) {
        entry = g_new0(Entry, 1);
        entry->ref = clawt_secret_ref_copy(ref);
        entry->used_by = g_strdup(used_by);
        g_queue_init(&entry->waiting);
        g_hash_table_insert(self->entries, g_steal_pointer(&key), entry);
    }

    /* Not by the waiter it is being handed to, which asked before. */
    if (entry->handing_out == 0)
        entry->forgotten = FALSE;

    return entry;
}

/*
 * Keeps an answer, or says why there is none and what is used meanwhile.
 *
 * What last worked goes on being used through a failure, but not for
 * ever: a day, and not past a reload when the failure is an answer.  A
 * reload after the secret was taken away is how somebody takes it away.
 */
static void
entry_note(Entry *entry, gchar *value, gboolean unanswered,
           const GError *error)
{
    gint64 now = g_get_monotonic_time();

    if (value != NULL) {
        wipe(entry->value);
        entry->value = value;
        entry->answered_at = now;
        entry->failing_since = 0;
        entry->recheck = FALSE;
        g_clear_error(&entry->problem);
        return;
    }

    if (entry->failing_since == 0)
        entry->failing_since = now;

    if ((entry->recheck && !unanswered) ||
        now - entry->failing_since >= KEEP_USEC)
        g_clear_pointer(&entry->value, wipe);

    /*
     * Said once per episode for a file, which is read at every use; each
     * run of a program is a thing somebody may have been prompted for,
     * and says so itself.
     */
    if (entry->problem == NULL || entry->recheck ||
        runs_a_program(entry->ref)) {
        g_autofree gchar *described = clawt_secret_ref_describe(entry->ref);

        /* Named by reference, never by value. */
        g_warning("%s: could not resolve %s: %s; %s", entry->used_by,
                  described, error->message,
                  entry->value != NULL
                      ? "still using the one it had, for up to a day; take "
                        "the reference out to stop that at once"
                      : "nothing is done with it until it can be");
    }

    if (!unanswered)
        entry->recheck = FALSE;

    g_clear_error(&entry->problem);
    entry->problem = g_error_copy(error);
    entry->failed_at = now;
}

static void begin(ClawtSecretCache *self, Entry *entry);

typedef struct {
    ClawtSecretCache *cache;    /* owned: the answer has to find it */
    gchar            *key;
} Job;

static void
on_resolved(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Job *job = user_data;
    ClawtSecretCache *self = job->cache;
    /* Still there: clawt_secret_cache_keep() leaves one being asked for. */
    Entry *entry = g_hash_table_lookup(self->entries, job->key);
    g_autoptr(GError) error = NULL;
    gboolean unanswered = FALSE;
    gchar *value = clawt_secret_ref_resolve_finish_full(result, &unanswered,
                                                        &error);
    GQueue waiting = G_QUEUE_INIT;
    Waiter *waiter;

    (void)source;

    entry->asking = FALSE;

    if (entry->again) {
        /*
         * Asked for once more meanwhile: that is the answer they want,
         * and this one is from before whatever changed.
         */
        entry->again = FALSE;
        wipe(value);
        begin(self, entry);
    } else {
        entry_note(entry, value, unanswered, error);
        /*
         * Taken off first: a waiter may ask for the same secret again,
         * and is answered at once rather than put back on this list.
         */
        waiting = entry->waiting;
        g_queue_init(&entry->waiting);
        entry->handing_out++;

        while ((waiter = g_queue_pop_head(&waiting)) != NULL) {
            waiter->func(self, waiter->user_data);
            g_free(waiter);
        }

        entry->handing_out--;

        if (entry->forgotten && !entry->asking && entry->handing_out == 0)
            g_hash_table_remove(self->entries, job->key);
    }

    g_object_unref(job->cache);
    g_free(job->key);
    g_free(job);
}

static gchar *
secrets_dir(ClawtSecretCache *self)
{
    return self->config != NULL
        ? clawt_config_get_path_value(self->config, "secrets.dir") : NULL;
}

static guint
command_timeout(ClawtSecretCache *self)
{
    return self->config != NULL
        ? (guint)clawt_config_get_int(self->config,
                                      "secrets.command_timeout_seconds") : 0;
}

/*
 * Resolves it: a program on a worker, with the answer back on the cache's
 * own context whichever one happens to be thread-default here; a file or
 * a variable now.
 */
static void
begin(ClawtSecretCache *self, Entry *entry)
{
    g_autofree gchar *dir = NULL;

    if (entry->asking)
        return;

    dir = secrets_dir(self);

    if (runs_a_program(entry->ref)) {
        Job *job = g_new0(Job, 1);

        job->cache = g_object_ref(self);
        job->key = clawt_secret_ref_describe(entry->ref);
        entry->asking = TRUE;

        g_main_context_push_thread_default(self->context);
        clawt_secret_ref_resolve_async(entry->ref, dir, command_timeout(self),
                                       NULL, on_resolved, job);
        g_main_context_pop_thread_default(self->context);
        return;
    }

    {
        g_autoptr(GError) error = NULL;
        gchar *value = clawt_secret_ref_resolve(entry->ref, dir, 0, &error);

        entry_note(entry, value, FALSE, error);
    }
}

static gboolean
entry_is_ready(Entry *entry)
{
    if (entry->handing_out > 0)
        return TRUE;

    /* One being read again has an old answer, not a current one. */
    if (entry->asking)
        return FALSE;

    /*
     * A failure is an answer too, for as long as it is left alone: every
     * request in a burst would otherwise run the program again, each
     * after the last one's whole timeout.
     */
    if (entry->problem != NULL)
        return entry->failed_at != 0 &&
               g_get_monotonic_time() - entry->failed_at < RETRY_USEC;

    return entry->value != NULL && entry->answered_at != 0 &&
           g_get_monotonic_time() - entry->answered_at < FRESH_USEC;
}

gboolean
clawt_secret_cache_is_ready(ClawtSecretCache *self, ClawtSecretRef *ref)
{
    Entry *entry;

    g_return_val_if_fail(CLAWT_IS_SECRET_CACHE(self), TRUE);

    if (ref == NULL || !runs_a_program(ref))
        return TRUE;

    entry = entry_find(self, ref);

    return entry != NULL && entry_is_ready(entry);
}

gboolean
clawt_secret_cache_is_current(ClawtSecretCache *self, ClawtSecretRef *ref)
{
    Entry *entry;

    g_return_val_if_fail(CLAWT_IS_SECRET_CACHE(self), FALSE);
    g_return_val_if_fail(ref != NULL, FALSE);

    entry = entry_find(self, ref);

    return entry != NULL && entry->value != NULL && entry->problem == NULL;
}

gboolean
clawt_secret_cache_is_asking(ClawtSecretCache *self, ClawtSecretRef *ref)
{
    Entry *entry;

    g_return_val_if_fail(CLAWT_IS_SECRET_CACHE(self), FALSE);
    g_return_val_if_fail(ref != NULL, FALSE);

    entry = entry_find(self, ref);

    return entry != NULL && entry->asking;
}

gchar *
clawt_secret_cache_read(ClawtSecretCache *self, ClawtSecretRef *ref,
                        const gchar *used_by, GError **error)
{
    Entry *entry;

    g_return_val_if_fail(CLAWT_IS_SECRET_CACHE(self), NULL);
    g_return_val_if_fail(ref != NULL, NULL);

    entry = entry_ensure(self, ref, used_by);

    if (!runs_a_program(ref) ||
        (entry->value == NULL && entry->problem == NULL) ||
        (entry->problem != NULL && entry->handing_out == 0 &&
         g_get_monotonic_time() - entry->failed_at >= RETRY_USEC))
        begin(self, entry);

    /* A program left alone since it failed has nobody to say it is old. */
    if (entry->failing_since != 0 &&
        g_get_monotonic_time() - entry->failing_since >= KEEP_USEC)
        g_clear_pointer(&entry->value, wipe);

    if (entry->value != NULL)
        return g_strdup(entry->value);

    if (entry->problem != NULL)
        g_propagate_error(error, g_error_copy(entry->problem));
    else
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_SECRET,
                            "its command has not answered yet; try again in "
                            "a moment");
    return NULL;
}

void
clawt_secret_cache_ask(ClawtSecretCache *self, ClawtSecretRef *ref,
                       const gchar *used_by, ClawtSecretCacheFunc func,
                       gpointer user_data)
{
    Entry *entry;
    Waiter *waiter;

    g_return_if_fail(CLAWT_IS_SECRET_CACHE(self));
    g_return_if_fail(ref != NULL);
    g_return_if_fail(func != NULL);

    entry = entry_ensure(self, ref, used_by);

    if (!runs_a_program(ref) || entry_is_ready(entry)) {
        func(self, user_data);
        return;
    }

    waiter = g_new0(Waiter, 1);
    waiter->func = func;
    waiter->user_data = user_data;
    g_queue_push_tail(&entry->waiting, waiter);
    begin(self, entry);
}

void
clawt_secret_cache_refresh(ClawtSecretCache *self, ClawtSecretRef *ref,
                           const gchar *used_by)
{
    Entry *entry;

    g_return_if_fail(CLAWT_IS_SECRET_CACHE(self));
    g_return_if_fail(ref != NULL);

    entry = entry_ensure(self, ref, used_by);

    if (entry->asking)
        entry->again = TRUE;
    else
        begin(self, entry);
}

void
clawt_secret_cache_expire(ClawtSecretCache *self)
{
    GHashTableIter iter;
    gpointer value;

    g_return_if_fail(CLAWT_IS_SECRET_CACHE(self));

    g_hash_table_iter_init(&iter, self->entries);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Entry *entry = value;

        entry->answered_at = 0;
        entry->failed_at = 0;
        entry->recheck = TRUE;
        /* What is running began before whatever made them old. */
        if (entry->asking)
            entry->again = TRUE;
    }
}

void
clawt_secret_cache_keep(ClawtSecretCache *self, GHashTable *used)
{
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_return_if_fail(CLAWT_IS_SECRET_CACHE(self));
    g_return_if_fail(used != NULL);

    g_hash_table_iter_init(&iter, self->entries);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        Entry *entry = value;

        if (g_hash_table_contains(used, key))
            continue;

        /* One that somebody waits for goes when they have been told. */
        if (entry->asking || entry->handing_out > 0)
            entry->forgotten = TRUE;
        else
            g_hash_table_iter_remove(&iter);
    }
}

static void
age(gint64 *when, gint64 usec)
{
    /* Zero is "never" in each of them. */
    if (*when != 0 && (*when -= usec) == 0)
        *when = -1;
}

void
clawt_secret_cache_test_age(ClawtSecretCache *self, gint64 usec)
{
    GHashTableIter iter;
    gpointer value;

    g_return_if_fail(CLAWT_IS_SECRET_CACHE(self));

    g_hash_table_iter_init(&iter, self->entries);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Entry *entry = value;

        age(&entry->answered_at, usec);
        age(&entry->failed_at, usec);
        age(&entry->failing_since, usec);
    }
}
