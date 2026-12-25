/*
 * daemon-secret.c - The secrets the daemon's own doors read
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A connector's client secret, a media or search key, the mail server's
 * administrator, an inbox service's organisation key.  Each was resolved
 * on the loop where it was needed, so a `command:` reference to a locked
 * password manager held every client and every agent for its timeout.
 *
 * They are all read through one ClawtSecretCache now.  A door that finds
 * its secret is not in hand asks for it and runs again when it answers:
 * from the top, since the configuration may have moved on meanwhile.
 */

#include "clawtilla.h"

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/* Made on first use, and dropped by a stop. */
static ClawtSecretCache *
secrets(ClawtDaemon *self)
{
    if (self->secrets == NULL) {
        if (self->main_context != NULL)
            g_main_context_push_thread_default(self->main_context);
        self->secrets = clawt_secret_cache_new();
        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
    }

    /* A reload replaces the configuration; this is always today's. */
    if (self->config != NULL)
        clawt_secret_cache_set_config(self->secrets, self->config);

    return self->secrets;
}

gboolean
clawt_daemon_secret_is_ready(ClawtDaemon *self, ClawtSecretRef *ref)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), TRUE);

    return ref == NULL || clawt_secret_cache_is_ready(secrets(self), ref);
}

gchar *
clawt_daemon_secret_read(ClawtDaemon *self, ClawtSecretRef *ref,
                         const gchar *used_by, GError **error)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    g_return_val_if_fail(ref != NULL, NULL);

    return clawt_secret_cache_read(secrets(self), ref, used_by, error);
}

void
clawt_daemon_secret_expire(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->secrets != NULL)
        clawt_secret_cache_expire(self->secrets);
}

gboolean
clawt_daemon_secret_is_current(ClawtDaemon *self, ClawtSecretRef *ref)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(ref != NULL, FALSE);

    return clawt_secret_cache_is_current(secrets(self), ref);
}

void
clawt_daemon_secret_forget(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) named = NULL;
    g_autoptr(GHashTable) used = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->secrets == NULL || self->config == NULL)
        return;

    named = clawt_config_get_secret_refs(self->config);
    used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (i = 0; i < named->len; i++)
        g_hash_table_add(used, clawt_secret_ref_describe(
                                   g_ptr_array_index(named, i)));
    clawt_secret_cache_keep(self->secrets, used);
}

typedef struct {
    ClawtDaemon           *daemon;    /* owned */
    ClawtDaemonSecretFunc  func;
    gpointer               data;
} SecretAsk;

static void
on_answered(ClawtSecretCache *cache, gpointer user_data)
{
    SecretAsk *ask = user_data;

    /* Another cache, or none: the daemon was stopped while it ran. */
    ask->func(ask->daemon, ask->daemon->secrets != cache, ask->data);

    g_object_unref(ask->daemon);
    g_free(ask);
}

void
clawt_daemon_secret_ask(ClawtDaemon *self, ClawtSecretRef *ref,
                        const gchar *used_by, ClawtDaemonSecretFunc func,
                        gpointer data)
{
    SecretAsk *ask;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(ref != NULL && func != NULL);

    ask = g_new0(SecretAsk, 1);
    ask->daemon = g_object_ref(self);
    ask->func = func;
    ask->data = data;
    clawt_secret_cache_ask(secrets(self), ref, used_by, on_answered, ask);
}

/* ── A request that needs one ────────────────────────────────────── */

static JsonNode *
serve_again(JsonNode *request, gpointer user_data)
{
    return clawt_daemon_handle_request(user_data, request);
}

/*
 * The request, served again now that its secret is in hand -- the whole
 * of it, so that what it is about is judged as it is now.  Not at all
 * when whoever sent it hung up or was revoked while it waited:
 * clawt_ipc_server_dispatch_pending() answers for that, since the checks
 * of the first time were made before the handler was reached.  NULL from
 * the handler means that it deferred in its own right.  Either way this
 * token is released without a word.
 */
static void
on_request_secret(ClawtDaemon *self, gboolean stopped, gpointer data)
{
    ClawtIpcPending *pending = data;
    JsonNode *reply = NULL;

    if (!stopped && self->ipc_server != NULL)
        reply = clawt_ipc_server_dispatch_pending(self->ipc_server, pending,
                                                  serve_again, self);

    clawt_ipc_pending_respond(pending, reply);
}

typedef struct {
    gboolean answered;
    gboolean stopped;
} Turned;

static void
on_turned(ClawtDaemon *self, gboolean stopped, gpointer data)
{
    Turned *turned = data;

    (void)self;

    turned->stopped = stopped;
    turned->answered = TRUE;
}

gboolean
clawt_daemon_secret_defer(ClawtDaemon *self, JsonNode *request,
                          ClawtSecretRef *ref, const gchar *used_by,
                          JsonNode **reply)
{
    GMainContext *context;
    Turned turned = { FALSE, FALSE };

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    g_return_val_if_fail(reply != NULL, FALSE);

    *reply = NULL;

    if (clawt_daemon_secret_is_ready(self, ref))
        return FALSE;

    if (self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server)) {
        clawt_daemon_secret_ask(self, ref, used_by, on_request_secret,
                                clawt_ipc_server_defer(self->ipc_server,
                                                       request));
        return TRUE;
    }

    /*
     * In-process, with nobody to answer later: waited for by turning the
     * daemon's own loop, as a config save is (saves_wait_in_process()),
     * so that everything else on it runs meanwhile.  Everything includes
     * a reload, so the handler's agent, integration and the rest may be
     * gone when it returns: the request is served again from the top, as
     * a deferred one is, and that is its reply.  A thread that cannot
     * turn the loop goes on, and the read that follows says what it had.
     */
    context = self->main_context != NULL ? self->main_context
                                         : g_main_context_default();
    if (!g_main_context_acquire(context))
        return FALSE;

    g_main_context_push_thread_default(context);
    clawt_daemon_secret_ask(self, ref, used_by, on_turned, &turned);
    while (!turned.answered)
        g_main_context_iteration(context, TRUE);
    g_main_context_pop_thread_default(context);
    g_main_context_release(context);

    *reply = turned.stopped
        ? clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                              "the daemon is stopping")
        : clawt_daemon_handle_request(self, request);

    return TRUE;
}
