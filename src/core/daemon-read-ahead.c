/*
 * daemon-read-ahead.c - Reading the task store before a request is answered
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #242.  The task store runs every statement on a thread of its
 * own, so nothing on the daemon's main loop waits on the disk.  Most of
 * what a request asks about is in memory -- the live tasks, the links,
 * the mirror's refs -- but some is not: a task that finished long ago,
 * its notes, its journal, a page of history, the mirror's outbox for it.
 *
 * Rather than have each handler grow a callback for each of those, the
 * request is read ahead: what it will ask for is named, read on the
 * store's thread, and handed to the task manager for the length of one
 * dispatch.  The handler then runs exactly as it always did, finding in
 * memory what it used to read.  A request from a connection is deferred
 * while that happens; one made in-process (a test, an embedding host)
 * has no connection to answer later, so it waits instead -- the only
 * path on which a read blocks, and never a running daemon's socket.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

struct _ClawtDaemonReadAhead {
    ClawtDaemon     *daemon;      /* owned */
    JsonNode        *request;     /* owned */
    ClawtIpcPending *pending;     /* nullable: deferred */
    gchar           *actor;       /* who the request acts as */
    gchar           *via;

    GPtrArray       *tasks;       /* ids to have in memory */
    gboolean         notes;       /* and their notes */
    GPtrArray       *journals;    /* ids whose journal is wanted */
    gboolean         page_journals; /* and those of every page's tasks */
    GPtrArray       *queries;     /* ClawtTaskQuery *, strings owned */
    GPtrArray       *outboxes;    /* ids whose outbox state is wanted */

    GHashTable      *journal_out; /* id -> JsonNode */
    GHashTable      *page_out;    /* query key -> ClawtTaskPage */
    GHashTable      *outbox_out;  /* id -> ClawtVentureOutboxState */

    ClawtDaemonReadAheadFunc finish;
    gpointer                 finish_data;
    GDestroyNotify           finish_destroy;

    guint            waiting;
    gboolean         second_pass;
};

static void
query_free(ClawtTaskQuery *query)
{
    g_free((gchar *)query->assignee);
    g_free((gchar *)query->origin);
    g_free((gchar *)query->before_id);
    g_free(query);
}

ClawtDaemonReadAhead *
clawt_daemon_read_ahead_new(ClawtDaemon *self)
{
    ClawtDaemonReadAhead *ra = g_new0(ClawtDaemonReadAhead, 1);

    ra->daemon = g_object_ref(self);
    ra->tasks = g_ptr_array_new_with_free_func(g_free);
    ra->journals = g_ptr_array_new_with_free_func(g_free);
    ra->queries = g_ptr_array_new_with_free_func((GDestroyNotify)query_free);
    ra->outboxes = g_ptr_array_new_with_free_func(g_free);
    ra->journal_out = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                            (GDestroyNotify)json_node_unref);
    ra->page_out = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free,
        (GDestroyNotify)clawt_task_page_free);
    ra->outbox_out = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free,
        (GDestroyNotify)clawt_venture_outbox_state_free);

    return ra;
}

void
clawt_daemon_read_ahead_free(ClawtDaemonReadAhead *ra)
{
    if (ra == NULL)
        return;

    if (ra->finish_destroy != NULL)
        ra->finish_destroy(ra->finish_data);

    g_object_unref(ra->daemon);
    g_clear_pointer(&ra->request, json_node_unref);
    g_free(ra->actor);
    g_free(ra->via);
    g_ptr_array_unref(ra->tasks);
    g_ptr_array_unref(ra->journals);
    g_ptr_array_unref(ra->queries);
    g_ptr_array_unref(ra->outboxes);
    g_hash_table_unref(ra->journal_out);
    g_hash_table_unref(ra->page_out);
    g_hash_table_unref(ra->outbox_out);
    g_free(ra);
}

static gboolean
contains(GPtrArray *ids, const gchar *id)
{
    guint i;

    for (i = 0; i < ids->len; i++) {
        if (g_strcmp0(g_ptr_array_index(ids, i), id) == 0)
            return TRUE;
    }

    return FALSE;
}

void
clawt_daemon_read_ahead_task(ClawtDaemonReadAhead *ra, const gchar *task_id)
{
    if (task_id != NULL && !contains(ra->tasks, task_id))
        g_ptr_array_add(ra->tasks, g_strdup(task_id));
}

void
clawt_daemon_read_ahead_notes(ClawtDaemonReadAhead *ra, gboolean notes)
{
    ra->notes = notes;
}

void
clawt_daemon_read_ahead_journal(ClawtDaemonReadAhead *ra,
                                const gchar          *task_id)
{
    if (task_id != NULL && !contains(ra->journals, task_id))
        g_ptr_array_add(ra->journals, g_strdup(task_id));
}

void
clawt_daemon_read_ahead_page_journals(ClawtDaemonReadAhead *ra,
                                      gboolean              wanted)
{
    ra->page_journals = wanted;
}

void
clawt_daemon_read_ahead_page(ClawtDaemonReadAhead *ra,
                             const ClawtTaskQuery *query)
{
    ClawtTaskQuery *copy = g_new0(ClawtTaskQuery, 1);

    copy->state = -1;

    if (query != NULL) {
        *copy = *query;
        copy->assignee = g_strdup(query->assignee);
        copy->origin = g_strdup(query->origin);
        copy->before_id = g_strdup(query->before_id);
    }

    g_ptr_array_add(ra->queries, copy);
}

void
clawt_daemon_read_ahead_outbox(ClawtDaemonReadAhead *ra,
                               const gchar          *task_id)
{
    if (task_id != NULL && !contains(ra->outboxes, task_id))
        g_ptr_array_add(ra->outboxes, g_strdup(task_id));
}

/* Whether anything named is not already in memory. */
static gboolean
needs_reading(ClawtDaemonReadAhead *ra)
{
    ClawtDaemon *self = ra->daemon;

    if (self->task_store == NULL || self->tasks == NULL)
        return FALSE;

    g_ptr_array_add(ra->tasks, NULL);

    if (clawt_task_manager_needs_fetch(
            self->tasks, (const gchar * const *)ra->tasks->pdata,
            ra->notes)) {
        g_ptr_array_remove_index(ra->tasks, ra->tasks->len - 1);
        return TRUE;
    }

    g_ptr_array_remove_index(ra->tasks, ra->tasks->len - 1);

    return ra->journals->len > 0 || ra->queries->len > 0 ||
           ra->outboxes->len > 0;
}

/* ── Answering ─────────────────────────────────────────────────────── */

static JsonNode *
dispatch_now(JsonNode *request, gpointer data)
{
    ClawtDaemonReadAhead *ra = data;

    return ra->finish(ra->daemon, request, ra->finish_data);
}

static JsonNode *
dispatch(ClawtDaemonReadAhead *ra)
{
    ClawtDaemon *self = ra->daemon;
    JsonNode *reply;

    clawt_task_manager_set_read_ahead(self->tasks, ra->journal_out,
                                      ra->page_out);
    self->read_ahead = ra;

    if (ra->actor != NULL)
        clawt_change_actor_push(ra->actor, ra->via);

    /*
     * A deferred request is answered with its connection current again,
     * so a handler that defers in its own right still can.  Not at all
     * when whoever sent it hung up or was revoked during the read.
     */
    if (ra->pending != NULL)
        reply = clawt_ipc_server_dispatch_pending(self->ipc_server,
                                                  ra->pending, dispatch_now,
                                                  ra);
    else
        reply = dispatch_now(ra->request, ra);

    if (ra->actor != NULL)
        clawt_change_actor_pop();

    self->read_ahead = NULL;
    clawt_task_manager_set_read_ahead(self->tasks, NULL, NULL);

    return reply;
}

static void
answer(ClawtDaemonReadAhead *ra)
{
    JsonNode *reply = dispatch(ra);

    /*
     * NULL: the handler deferred in its own right and will answer through
     * its own token, so this one is released without a word.
     */
    clawt_ipc_pending_respond(g_steal_pointer(&ra->pending), reply);
    clawt_daemon_read_ahead_free(ra);
}

static void start_second_pass(ClawtDaemonReadAhead *ra);

static void
step(ClawtDaemonReadAhead *ra)
{
    if (--ra->waiting > 0)
        return;

    if (!ra->second_pass && ra->page_journals) {
        start_second_pass(ra);
        return;
    }

    answer(ra);
}

/* ── The reads ─────────────────────────────────────────────────────── */

static void
on_fetched(GObject *source, GAsyncResult *result, gpointer data)
{
    clawt_task_manager_fetch_finish(CLAWT_TASK_MANAGER(source), result, NULL);
    step(data);
}

typedef struct {
    ClawtDaemonReadAhead *ra;
    gchar                *key;
} Keyed;

static Keyed *
keyed_new(ClawtDaemonReadAhead *ra, const gchar *key)
{
    Keyed *k = g_new0(Keyed, 1);

    k->ra = ra;
    k->key = g_strdup(key);
    return k;
}

static void
on_journal(GObject *source, GAsyncResult *result, gpointer data)
{
    Keyed *k = data;
    JsonNode *journal = clawt_task_store_journal_finish(
        CLAWT_TASK_STORE(source), result, NULL);

    if (journal != NULL)
        g_hash_table_replace(k->ra->journal_out, g_steal_pointer(&k->key),
                             journal);

    step(k->ra);
    g_free(k->key);
    g_free(k);
}

static void
on_page(GObject *source, GAsyncResult *result, gpointer data)
{
    Keyed *k = data;
    ClawtTaskPage *page = clawt_task_store_list_page_finish(
        CLAWT_TASK_STORE(source), result, NULL);

    if (page != NULL)
        g_hash_table_replace(k->ra->page_out, g_steal_pointer(&k->key), page);

    step(k->ra);
    g_free(k->key);
    g_free(k);
}

static void
on_outbox(GObject *source, GAsyncResult *result, gpointer data)
{
    Keyed *k = data;
    ClawtVentureOutboxState *state = clawt_task_store_outbox_state_finish(
        CLAWT_TASK_STORE(source), result, NULL);

    if (state != NULL)
        g_hash_table_replace(k->ra->outbox_out, g_steal_pointer(&k->key),
                             state);

    step(k->ra);
    g_free(k->key);
    g_free(k);
}

static void
read_journal(ClawtDaemonReadAhead *ra, const gchar *task_id)
{
    if (g_hash_table_contains(ra->journal_out, task_id))
        return;

    ra->waiting++;
    clawt_task_store_journal_async(ra->daemon->task_store, task_id, NULL,
                                   on_journal, keyed_new(ra, task_id));
}

static void
start_second_pass(ClawtDaemonReadAhead *ra)
{
    GHashTableIter iter;
    gpointer value;
    guint i;

    ra->second_pass = TRUE;
    ra->waiting = 1;

    /* The journal of every task the pages found. */
    g_hash_table_iter_init(&iter, ra->page_out);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        GPtrArray *tasks = ((ClawtTaskPage *)value)->tasks;

        for (i = 0; i < tasks->len; i++)
            read_journal(ra, clawt_task_get_id(g_ptr_array_index(tasks, i)));
    }

    step(ra);
}

static void
start_reads(ClawtDaemonReadAhead *ra)
{
    ClawtDaemon *self = ra->daemon;
    guint i;

    /* One extra, released at the end, so no read can finish it early. */
    ra->waiting = 1;

    ra->waiting++;
    g_ptr_array_add(ra->tasks, NULL);
    clawt_task_manager_fetch_async(self->tasks,
                                   (const gchar * const *)ra->tasks->pdata,
                                   ra->notes, NULL, on_fetched, ra);
    g_ptr_array_remove_index(ra->tasks, ra->tasks->len - 1);

    for (i = 0; i < ra->journals->len; i++)
        read_journal(ra, g_ptr_array_index(ra->journals, i));

    for (i = 0; i < ra->queries->len; i++) {
        ClawtTaskQuery *query = g_ptr_array_index(ra->queries, i);
        g_autofree gchar *key = clawt_task_query_key(query);

        ra->waiting++;
        clawt_task_store_list_page_async(self->task_store, query, NULL,
                                         on_page, keyed_new(ra, key));
    }

    for (i = 0; i < ra->outboxes->len; i++) {
        const gchar *task_id = g_ptr_array_index(ra->outboxes, i);

        ra->waiting++;
        clawt_task_store_outbox_state_async(self->task_store, task_id, NULL,
                                            on_outbox,
                                            keyed_new(ra, task_id));
    }

    step(ra);
}

/* The same reads, waited for: an in-process request has nobody to defer. */
static void
read_now(ClawtDaemonReadAhead *ra)
{
    ClawtDaemon *self = ra->daemon;
    GHashTableIter iter;
    gpointer value;
    guint i;

    g_ptr_array_add(ra->tasks, NULL);
    clawt_task_manager_fetch(self->tasks,
                             (const gchar * const *)ra->tasks->pdata,
                             ra->notes);
    g_ptr_array_remove_index(ra->tasks, ra->tasks->len - 1);

    for (i = 0; i < ra->queries->len; i++) {
        ClawtTaskQuery *query = g_ptr_array_index(ra->queries, i);
        ClawtTaskPage *page = clawt_task_store_list_page(self->task_store,
                                                         query, NULL);

        if (page != NULL)
            g_hash_table_replace(ra->page_out, clawt_task_query_key(query),
                                 page);
    }

    if (ra->page_journals) {
        g_hash_table_iter_init(&iter, ra->page_out);

        while (g_hash_table_iter_next(&iter, NULL, &value)) {
            GPtrArray *tasks = ((ClawtTaskPage *)value)->tasks;

            for (i = 0; i < tasks->len; i++)
                clawt_daemon_read_ahead_journal(ra, clawt_task_get_id(
                    g_ptr_array_index(tasks, i)));
        }
    }

    for (i = 0; i < ra->journals->len; i++) {
        const gchar *task_id = g_ptr_array_index(ra->journals, i);
        JsonNode *journal = clawt_task_store_journal(self->task_store,
                                                     task_id, NULL);

        if (journal != NULL)
            g_hash_table_replace(ra->journal_out, g_strdup(task_id), journal);
    }

    for (i = 0; i < ra->outboxes->len; i++) {
        const gchar *task_id = g_ptr_array_index(ra->outboxes, i);
        ClawtVentureOutboxState *state = g_new0(ClawtVentureOutboxState, 1);

        clawt_task_store_outbox_state(self->task_store, task_id,
                                      &state->queued, &state->dead,
                                      &state->last_error);
        g_hash_table_replace(ra->outbox_out, g_strdup(task_id), state);
    }
}

JsonNode *
clawt_daemon_read_ahead_run(ClawtDaemonReadAhead     *ra,
                            JsonNode                 *request,
                            ClawtDaemonReadAheadFunc  finish,
                            gpointer                  finish_data,
                            GDestroyNotify            finish_destroy)
{
    ClawtDaemon *self = ra->daemon;
    JsonNode *reply;

    ra->request = json_node_ref(request);
    ra->finish = finish;
    ra->finish_data = finish_data;
    ra->finish_destroy = finish_destroy;

    /* Nothing to read: answered now, as if this were not here. */
    if (!needs_reading(ra)) {
        reply = dispatch(ra);
        clawt_daemon_read_ahead_free(ra);
        return reply;
    }

    if (self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server)) {
        ra->pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (ra->pending != NULL) {
            /* Whoever this request acts as, for when it is answered. */
            ra->actor = g_strdup(clawt_change_actor_get());
            ra->via = g_strdup(clawt_change_actor_get_via());
            start_reads(ra);
            return NULL;
        }
    }

    read_now(ra);
    reply = dispatch(ra);
    clawt_daemon_read_ahead_free(ra);

    return reply;
}

const ClawtVentureOutboxState *
clawt_daemon_read_ahead_get_outbox(ClawtDaemon *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    if (self->read_ahead == NULL || task_id == NULL)
        return NULL;

    return g_hash_table_lookup(self->read_ahead->outbox_out, task_id);
}

/* ── What a request names ──────────────────────────────────────────── */

/* Every task id anywhere in @node, a few levels down. */
static void
collect_ids(ClawtDaemonReadAhead *ra, JsonNode *node, guint depth)
{
    if (node == NULL || depth > 6)
        return;

    if (JSON_NODE_HOLDS_VALUE(node) &&
        json_node_get_value_type(node) == G_TYPE_STRING) {
        const gchar *text = json_node_get_string(node);

        /* clawt_generate_id("task"): "task-" and twenty characters. */
        if (text != NULL && g_str_has_prefix(text, "task-") &&
            strlen(text) == 25)
            clawt_daemon_read_ahead_task(ra, text);
        return;
    }

    if (JSON_NODE_HOLDS_ARRAY(node)) {
        JsonArray *array = json_node_get_array(node);
        guint i;

        for (i = 0; i < json_array_get_length(array); i++)
            collect_ids(ra, json_array_get_element(array, i), depth + 1);
        return;
    }

    if (JSON_NODE_HOLDS_OBJECT(node)) {
        JsonObjectIter iter;
        JsonNode *member;

        json_object_iter_init(&iter, json_node_get_object(node));

        while (json_object_iter_next(&iter, NULL, &member))
            collect_ids(ra, member, depth + 1);
    }
}

/* The tool a tool.rpc frame calls, or NULL. */
static const gchar *
rpc_tool(JsonObject *payload)
{
    JsonNode *rpc;
    JsonObject *params;

    if (payload == NULL || !json_object_has_member(payload, "rpc"))
        return NULL;

    rpc = json_object_get_member(payload, "rpc");

    if (!JSON_NODE_HOLDS_OBJECT(rpc) ||
        !json_object_has_member(json_node_get_object(rpc), "params"))
        return NULL;

    params = json_object_get_object_member(json_node_get_object(rpc),
                                           "params");

    return (params != NULL)
        ? json_object_get_string_member_with_default(params, "name", NULL)
        : NULL;
}

ClawtDaemonReadAhead *
clawt_daemon_read_ahead_plan(ClawtDaemon *self, const gchar *kind,
                             JsonObject *payload)
{
    ClawtDaemonReadAhead *ra;
    g_autoptr(JsonNode) wrap = NULL;

    if (self->task_store == NULL || self->tasks == NULL || payload == NULL)
        return NULL;

    ra = clawt_daemon_read_ahead_new(self);

    wrap = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(wrap, payload);
    collect_ids(ra, wrap, 0);

    /* What task.show answers with beyond the task: its thread. */
    if (g_strcmp0(kind, "task.show") == 0) {
        const gchar *task_id = clawt_ipc_payload_string(payload, "task");

        clawt_daemon_read_ahead_notes(ra, TRUE);

        if (task_id != NULL) {
            if (self->venture_mirror != NULL)
                clawt_daemon_read_ahead_outbox(ra, task_id);

            if (clawt_ipc_payload_boolean(payload, "journal", FALSE))
                clawt_daemon_read_ahead_journal(ra, task_id);
        }
    }

    if (g_strcmp0(kind, "task.venture_retry") == 0 &&
        self->venture_mirror != NULL)
        clawt_daemon_read_ahead_outbox(
            ra, clawt_ipc_payload_string(payload, "task"));

    /* A page of history, as task.list builds its query. */
    if (g_strcmp0(kind, "task.list") == 0 &&
        clawt_ipc_payload_boolean(payload, "history", FALSE)) {
        ClawtTaskQuery query;

        /* One it cannot parse is the handler's to refuse. */
        if (clawt_daemon_task_list_query(payload, TRUE, &query, NULL))
            clawt_daemon_read_ahead_page(ra, &query);
    }

    /* The one tool that reads a task's notes. */
    if (g_strcmp0(kind, "tool.rpc") == 0 &&
        g_strcmp0(rpc_tool(payload), "clawtilla_task_status") == 0)
        clawt_daemon_read_ahead_notes(ra, TRUE);

    if (ra->tasks->len == 0 && ra->journals->len == 0 &&
        ra->queries->len == 0 && ra->outboxes->len == 0) {
        clawt_daemon_read_ahead_free(ra);
        return NULL;
    }

    return ra;
}
