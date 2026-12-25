/*
 * daemon-memory.c - The client surface: memory.* and operator.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Split out of daemon-agent.c when recall and the operator profile
 * arrived: `memory.list` and `memory.search` are about one agent, but
 * `memory.recall` searches the whole fleet's conversations and
 * `operator.*` is about a person rather than an agent -- and a family
 * file whose name no longer describes what is in it is the beginning of
 * the chain this split undid.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"

/* ── recall ──────────────────────────────────────────────────────── */

/*
 * One memory.recall, waiting for its search on the store writer.  Over a
 * connection the reply is deferred and @pending answers it; in-process
 * the caller turns the daemon's context until @done.
 */
typedef struct {
    JsonNode        *request;     /* owned */
    gboolean         full_text;
    ClawtIpcPending *pending;     /* over a connection, or NULL */
    gboolean        *done;        /* in-process: the caller's flag */
    JsonNode       **reply;       /* in-process: where the answer goes */
} RecallAsk;

static void
recall_ask_free(gpointer data)
{
    RecallAsk *ask = data;

    /* never answered (the daemon's context went first): let go */
    if (ask->pending != NULL)
        clawt_ipc_pending_respond(ask->pending, NULL);
    g_clear_pointer(&ask->request, json_node_unref);
    g_free(ask);
}

/* The reply, from what the search found. */
static JsonNode *
recall_reply(JsonNode *request, GPtrArray *hits, gboolean full_text,
             guint indexed)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint i;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "hits");
    json_builder_begin_array(builder);

    for (i = 0; hits != NULL && i < hits->len; i++) {
        ClawtTranscriptHit *hit = g_ptr_array_index(hits, i);

        json_builder_begin_object(builder);
        clawt_daemon_add_string_member(builder, "id", hit->id);
        clawt_daemon_add_string_member(builder, "room", hit->room_id);
        clawt_daemon_add_string_member(builder, "from", hit->sender_id);
        clawt_daemon_add_string_member(builder, "from_name",
                                       hit->sender_name);
        clawt_daemon_add_string_member(builder, "body", hit->body);
        json_builder_set_member_name(builder, "at");
        json_builder_add_int_value(builder, hit->timestamp);
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);

    /*
     * Whether the search was ranked or a substring scan, so a result
     * that looks thin can be told apart from a sqlite without FTS5.
     */
    json_builder_set_member_name(builder, "full_text");
    json_builder_add_boolean_value(builder, full_text);

    json_builder_set_member_name(builder, "indexed");
    json_builder_add_int_value(builder, indexed);

    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* On the daemon's context: the search has run on the writer. */
static void
on_recall_searched(GPtrArray *hits, guint indexed, const GError *error,
                   gpointer user_data)
{
    RecallAsk *ask = user_data;
    JsonNode *reply;

    /* a refused query reads as no matches, as it always has */
    (void)error;

    reply = recall_reply(ask->request, hits, ask->full_text, indexed);

    if (ask->pending != NULL) {
        clawt_ipc_pending_respond(g_steal_pointer(&ask->pending), reply);
        return;
    }

    if (ask->reply != NULL) {
        *ask->reply = reply;
        *ask->done = TRUE;
        return;
    }

    json_node_unref(reply);
}

/*
 * memory.recall: a search of the whole fleet's conversations.
 *
 * Searched on the store writer, never here.  The router indexes each
 * message it records on that writer (VENTURE #416), so a search on the
 * daemon's context straight after a send ran before the insert and
 * missed the message just routed -- /daemon/memory/a-routed-message-can-
 * be-recalled failed on exactly that.  Queued, the search is ordered
 * behind every insert pushed before it.  Over a connection the reply is
 * deferred; in-process the daemon's context is turned until the answer
 * is back, as an in-process save is waited for, and only a caller on
 * another thread -- which holds no loop the daemon needs -- blocks on the
 * writer and searches where it is.
 */
static JsonNode *
recall(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    const gchar *query = clawt_ipc_payload_string(payload, "query");
    const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
    gint64 days = clawt_ipc_payload_int(payload, "days", 0);
    guint limit = (guint)clawt_ipc_payload_int(payload, "limit", 50);
    gint64 since = 0;
    GMainContext *context;
    RecallAsk *ask;
    JsonNode *reply = NULL;

    if (self->transcripts == NULL)
        return clawt_ipc_error_new(
            request, CLAWT_ERROR_NOT_SUPPORTED,
            "this daemon has no transcript index");

    if (query == NULL || *query == '\0')
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "say what to look for");

    if (days > 0)
        since = (g_get_real_time() / G_USEC_PER_SEC) - (days * 86400);

    ask = g_new0(RecallAsk, 1);
    ask->request = json_node_ref(request);
    ask->full_text = clawt_transcript_index_has_full_text(self->transcripts);

    context = self->main_context != NULL ? self->main_context
                                         : g_main_context_default();

    /*
     * NULL rooms: every room.  A client speaks for the operator, who can
     * already open any transcript in the state directory -- the room
     * filter exists to hold an *agent* to the conversations it was part
     * of, and applying it here would hide a person's own fleet from them.
     *
     * `agent` narrows to what one agent said, which is a different
     * question from which rooms may be read.
     */
    if (self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server)) {
        ask->pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (ask->pending != NULL) {
            clawt_transcript_index_search_queued(
                self->transcripts, query, NULL, agent_id, since, limit,
                context, on_recall_searched, ask, recall_ask_free);
            return NULL;
        }
    }

    if (g_main_context_acquire(context)) {
        gboolean done = FALSE;

        /*
         * The ask is the search's from here, freed by its source once it
         * has answered into @reply on this stack.  Pushed as well as
         * iterated, as the context is when the daemon runs it.
         */
        ask->done = &done;
        ask->reply = &reply;
        g_main_context_push_thread_default(context);
        clawt_transcript_index_search_queued(
            self->transcripts, query, NULL, agent_id, since, limit,
            context, on_recall_searched, ask, recall_ask_free);

        while (!done)
            g_main_context_iteration(context, TRUE);

        g_main_context_pop_thread_default(context);
        g_main_context_release(context);

        return reply;
    }

    {
        g_autoptr(GPtrArray) hits = NULL;

        clawt_store_writer_flush();
        hits = clawt_transcript_index_search(self->transcripts, query, NULL,
                                             agent_id, since, limit, NULL);
        reply = recall_reply(request, hits, ask->full_text,
                             clawt_transcript_index_count(self->transcripts));
    }

    recall_ask_free(ask);

    return reply;
}

/* ── memory.* store work off the loop (VENTURE #416) ─────────────── */

/*
 * memory.list, memory.search, memory.journal, memory.undo and the
 * review's proposals read and write SQLite (and a proposals file).  On
 * the daemon's context that is every other agent, timer and client
 * waiting on the disk while a client draws its Memory page.  Each verb
 * is split the way the clawtilla_memory_* tools are: everything that
 * needs the fleet (which agent, which stores, the team, the config) is
 * decided here and copied into the verb's data, with a reference on each
 * store; @run does the store work and builds the payload, touching
 * nothing of the daemon's -- every store holds its own lock.  Over a
 * connection that can be answered later @run is a pool thread's and the
 * reply is deferred; an in-process caller has it run where it calls.
 */
typedef struct {
    ClawtDaemon            *daemon;     /* owned, the deferred route's */
    ClawtIpcPending        *pending;
    gchar                  *agent_id;   /* memory.changed, when changed */
    ClawtDaemonMemoryRun    run;
    gpointer                data;
    GDestroyNotify          data_free;
    JsonNode               *payload;    /* the answer, on success */
    GError                 *error;
    gboolean                changed;
} MemoryVerb;

static guint memory_verb_delay_ms;

void
clawt_daemon_memory_set_io_delay(guint milliseconds)
{
    g_atomic_int_set(&memory_verb_delay_ms, milliseconds);
}

static void
memory_verb_free(gpointer data)
{
    MemoryVerb *verb = data;

    /* never answered (the daemon went first): released, not leaked */
    if (verb->pending != NULL)
        clawt_ipc_pending_respond(verb->pending, NULL);
    g_clear_object(&verb->daemon);
    g_free(verb->agent_id);
    if (verb->data_free != NULL && verb->data != NULL)
        verb->data_free(verb->data);
    g_clear_pointer(&verb->payload, json_node_unref);
    g_clear_error(&verb->error);
    g_free(verb);
}

/* The store work: on the pool thread, or inline. */
static void
memory_verb_run(MemoryVerb *verb)
{
    guint delay = (guint)g_atomic_int_get(&memory_verb_delay_ms);

    /* the test hook's slow disk */
    if (delay > 0)
        g_usleep((gulong)delay * 1000);

    verb->payload = verb->run(verb->data, &verb->changed, &verb->error);
}

/* On the daemon's context: the event a change makes, and the reply. */
static JsonNode *
memory_verb_reply(ClawtDaemon *self, MemoryVerb *verb, JsonNode *request)
{
    if (verb->changed && self->bus != NULL && verb->agent_id != NULL) {
        g_autoptr(ClawtEvent) event = clawt_event_new("memory.changed",
                                                      verb->agent_id);

        clawt_event_bus_publish(self->bus, event);
    }

    if (verb->payload == NULL)
        return clawt_ipc_error_new(
            request,
            verb->error != NULL ? verb->error->code : CLAWT_ERROR_FAILED,
            verb->error != NULL ? verb->error->message
                                : "the memory store did not answer");

    return clawt_ipc_response_new(request, g_steal_pointer(&verb->payload));
}

static void
memory_verb_thread(GTask *task, gpointer source, gpointer data,
                   GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    memory_verb_run(data);
    g_task_return_boolean(task, TRUE);
}

static void
on_memory_verb_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MemoryVerb *verb = g_task_get_task_data(G_TASK(result));
    JsonNode *request = clawt_ipc_pending_get_request(verb->pending);

    (void)source;
    (void)user_data;

    clawt_ipc_pending_respond(g_steal_pointer(&verb->pending),
                              memory_verb_reply(verb->daemon, verb, request));
}

JsonNode *
clawt_daemon_memory_answer(
    ClawtDaemon           *self,
    JsonNode              *request,
    const gchar           *agent_id,
    ClawtDaemonMemoryRun   run,
    gpointer               data,
    GDestroyNotify         data_free
)
{
    g_autoptr(GTask) task = NULL;
    MemoryVerb *verb = g_new0(MemoryVerb, 1);

    verb->agent_id = g_strdup(agent_id);
    verb->run = run;
    verb->data = data;
    verb->data_free = data_free;

    if (self->ipc_server == NULL ||
        !clawt_ipc_server_can_defer(self->ipc_server)) {
        JsonNode *reply;

        memory_verb_run(verb);
        reply = memory_verb_reply(self, verb, request);
        memory_verb_free(verb);
        return reply;
    }

    verb->daemon = g_object_ref(self);
    verb->pending = clawt_ipc_server_defer(self->ipc_server, request);

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    task = g_task_new(NULL, NULL, on_memory_verb_done, NULL);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(task, verb, memory_verb_free);
    g_task_run_in_thread(task, memory_verb_thread);
    return NULL;
}

/* ── memory.list and memory.search ── */

typedef struct {
    ClawtMemoryStore  *own;      /* owned */
    ClawtMemoryScopes *scopes;   /* owned, nullable */
    gchar             *team;
    gchar             *query;    /* NULL or empty: a listing */
    gchar             *category;
    gboolean           pinned_only;
    guint              limit;
} ListAsk;

static void
list_ask_free(gpointer data)
{
    ListAsk *ask = data;

    g_clear_object(&ask->own);
    g_clear_object(&ask->scopes);
    g_free(ask->team);
    g_free(ask->query);
    g_free(ask->category);
    g_free(ask);
}

/*
 * The agent's view, fanned out as clawt_agent_manager_memory_search()
 * does it, so a client sees exactly what the agent sees: its own
 * memories, its team's and the fleet's, each row saying which it came
 * from.  Reading the agent's own store alone would have made the
 * clients disagree with clawtilla_memory_list about what an agent knows.
 */
static JsonNode *
list_run(gpointer data, gboolean *changed, GError **error)
{
    ListAsk *ask = data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GPtrArray) memories = NULL;
    gboolean searching = ask->query != NULL && *ask->query != '\0';
    GError *problem = NULL;
    guint i;

    (void)changed;

    if (ask->scopes == NULL)
        memories = searching
            ? clawt_memory_store_search(ask->own, ask->query, ask->category,
                                        ask->limit, &problem)
            : clawt_memory_store_list(ask->own, ask->category,
                                      ask->pinned_only, ask->limit, &problem);
    else
        memories = searching
            ? clawt_memory_scopes_search(ask->scopes, ask->own, ask->team,
                                         ask->query, ask->category,
                                         ask->limit, &problem)
            : clawt_memory_scopes_list(ask->scopes, ask->own, ask->team,
                                       ask->category, ask->pinned_only,
                                       ask->limit, &problem);

    /* A store that cannot be read is not an empty one (VENTURE #1002). */
    if (problem != NULL) {
        g_propagate_error(error, problem);
        return NULL;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "total");
    json_builder_add_int_value(builder,
                               clawt_memory_store_count(ask->own, FALSE));
    json_builder_set_member_name(builder, "memories");
    json_builder_begin_array(builder);

    for (i = 0; memories != NULL && i < memories->len; i++) {
        ClawtMemory *memory = g_ptr_array_index(memories, i);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, memory->id);
        json_builder_set_member_name(builder, "content");
        json_builder_add_string_value(builder, memory->content);

        if (memory->summary != NULL) {
            json_builder_set_member_name(builder, "summary");
            json_builder_add_string_value(builder, memory->summary);
        }

        json_builder_set_member_name(builder, "category");
        json_builder_add_string_value(builder, memory->category);
        json_builder_set_member_name(builder, "importance");
        json_builder_add_string_value(builder, memory->importance);

        /*
         * Which database it came out of.  A listing that mixes three
         * scopes and does not say which is which turns "the fleet
         * believes this" and "this agent worked it out" into the
         * same row.
         */
        if (memory->scope != NULL) {
            json_builder_set_member_name(builder, "scope");
            json_builder_add_string_value(builder, memory->scope);
        }

        if (memory->tags != NULL) {
            json_builder_set_member_name(builder, "tags");
            json_builder_add_string_value(builder, memory->tags);
        }

        json_builder_set_member_name(builder, "pinned");
        json_builder_add_boolean_value(builder, memory->pinned);
        json_builder_set_member_name(builder, "created_at");
        json_builder_add_int_value(builder, memory->created_at);
        json_builder_set_member_name(builder, "access_count");
        json_builder_add_int_value(builder, memory->access_count);
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/* The team @agent_id is on, as the agent manager's fan-out reads it. */
static gchar *
team_of(ClawtAgent *agent)
{
    const gchar *team = clawt_agent_config_get_string(
        clawt_agent_get_config(agent), "team");

    return (team != NULL && *team != '\0') ? g_strdup(team) : NULL;
}

JsonNode *
clawt_daemon_handle_memory(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;

    /* The review's proposals and its setting have a file of their own. */
    if (g_str_has_prefix(kind, "memory.proposal") ||
        g_str_has_prefix(kind, "memory.review"))
        return clawt_daemon_handle_memory_review(self, kind, request,
                                                 payload, handled);

    builder = json_builder_new();
    *handled = TRUE;

    if (g_strcmp0(kind, "memory.list") == 0 ||
        g_strcmp0(kind, "memory.search") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgent *agent = (agent_id != NULL)
                            ? clawt_agent_manager_get(self->agents, agent_id)
                            : NULL;
        ClawtMemoryStore *store;
        ClawtMemoryScopes *scopes;
        ListAsk *ask;

        if (agent == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        store = clawt_agent_get_memory(agent);

        if (store == NULL)
            return clawt_ipc_error_new(
                request, CLAWT_ERROR_NOT_SUPPORTED,
                "that agent has no memory store; memories.enabled is off");

        scopes = clawt_agent_manager_get_memory_scopes(self->agents);

        ask = g_new0(ListAsk, 1);
        ask->own = g_object_ref(store);
        ask->scopes = (scopes != NULL) ? g_object_ref(scopes) : NULL;
        ask->team = team_of(agent);
        ask->query = (g_strcmp0(kind, "memory.search") == 0)
            ? g_strdup(clawt_ipc_payload_string(payload, "query")) : NULL;
        ask->category = g_strdup(clawt_ipc_payload_string(payload,
                                                          "category"));
        ask->pinned_only = clawt_ipc_payload_boolean(payload, "pinned",
                                                     FALSE);
        ask->limit = (guint)clawt_ipc_payload_int(payload, "limit", 20);

        return clawt_daemon_memory_answer(self, request, NULL, list_run, ask,
                                          list_ask_free);
    }

    /* ── the journal, and undo ── */
    if (g_strcmp0(kind, "memory.journal") == 0)
        return clawt_daemon_memory_journal(self, request, payload);

    if (g_strcmp0(kind, "memory.undo") == 0)
        return clawt_daemon_memory_undo(self, request, payload);

    /* ── recall ── */
    if (g_strcmp0(kind, "memory.recall") == 0)
        return recall(self, request, payload);

    /* ── the operator model ── */
    if (g_strcmp0(kind, "operator.get") == 0) {
        g_autofree gchar *text = NULL;
        g_autoptr(GPtrArray) learned = NULL;
        guint i;

        if (self->operator_profile == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this daemon has no operator profile");

        text = clawt_operator_profile_read_text(self->operator_profile);
        learned = clawt_operator_profile_learned(self->operator_profile, 0);

        json_builder_begin_object(builder);

        /*
         * The two halves separately rather than the rendered whole: what
         * a person wrote is editable and what the fleet recorded is not,
         * and a client that could only see the merged text would have to
         * guess which lines it may offer to change.
         */
        clawt_daemon_add_string_member(builder, "text", text);
        clawt_daemon_add_string_member(
            builder, "path",
            clawt_operator_profile_path(self->operator_profile));

        json_builder_set_member_name(builder, "enabled");
        json_builder_add_boolean_value(
            builder, clawt_config_get_boolean(self->config,
                                              "memories.operator_profile"));

        json_builder_set_member_name(builder, "learned");
        json_builder_begin_array(builder);

        for (i = 0; learned != NULL && i < learned->len; i++) {
            ClawtMemory *memory = g_ptr_array_index(learned, i);

            json_builder_begin_object(builder);
            clawt_daemon_add_string_member(builder, "id", memory->id);
            clawt_daemon_add_string_member(builder, "content",
                                           memory->content);
            clawt_daemon_add_string_member(builder, "source", memory->source);
            json_builder_set_member_name(builder, "created_at");
            json_builder_add_int_value(builder, memory->created_at);
            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "operator.set") == 0) {
        const gchar *text = clawt_ipc_payload_string(payload, "text");
        const gchar *base = clawt_ipc_payload_string(payload, "base");
        g_autoptr(GError) write_error = NULL;

        if (self->operator_profile == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this daemon has no operator profile");

        if (text == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "operator.set needs text");

        /*
         * The text replaces the whole file, so one that began from an
         * older version would take somebody else's change with it --
         * another client's, or an editor's.  A client that says what it
         * began from is told instead.
         */
        if (base != NULL) {
            g_autofree gchar *now =
                clawt_operator_profile_read_text(self->operator_profile);

            if (g_strcmp0(base, now != NULL ? now : "") != 0)
                return clawt_ipc_error_new(request, CLAWT_ERROR_CONFIG_CONFLICT,
                                           "The profile was changed somewhere "
                                           "else since you opened it, so "
                                           "nothing was saved.");
        }

        if (!clawt_operator_profile_write_text(self->operator_profile, text,
                                               &write_error))
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       write_error->message);

        /*
         * Re-rendered into every agent's workspace at once.  A profile a
         * person has just corrected and that reaches no agent until the
         * next daemon start is a correction they will make twice.
         */
        clawt_daemon_render_fleet_queue(self);

        json_builder_begin_object(builder);
        clawt_daemon_add_string_member(
            builder, "path",
            clawt_operator_profile_path(self->operator_profile));
        clawt_daemon_add_render_refusals(builder, NULL);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    *handled = FALSE;
    return NULL;
}

/* ── The journal ─────────────────────────────────────────────────── */

static gint journal_newest_first(gconstpointer a, gconstpointer b);

/* memory.journal's reads: each scope's store, referenced here. */
typedef struct {
    gchar     *agent_id;
    GPtrArray *stores;   /* ClawtMemoryStore * (owned), NULL where none */
    GArray    *scopes;   /* guint: the scope index of each store */
    guint      limit;
    gint64     keep;
} JournalAsk;

static void
journal_ask_free(gpointer data)
{
    JournalAsk *ask = data;
    guint i;

    for (i = 0; ask->stores != NULL && i < ask->stores->len; i++) {
        gpointer store = g_ptr_array_index(ask->stores, i);

        if (store != NULL)
            g_object_unref(store);
    }
    g_clear_pointer(&ask->stores, g_ptr_array_unref);
    g_clear_pointer(&ask->scopes, g_array_unref);
    g_free(ask->agent_id);
    g_free(ask);
}

static JsonNode *
journal_run(gpointer data, gboolean *changed, GError **error)
{
    JournalAsk *ask = data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_memory_journal_entry_free);
    g_autoptr(GError) failure = NULL;
    guint i;

    (void)changed;

    for (i = 0; i < ask->stores->len; i++) {
        ClawtMemoryStore *store = g_ptr_array_index(ask->stores, i);
        guint nth = g_array_index(ask->scopes, guint, i);
        g_autoptr(GPtrArray) rows = NULL;
        guint j;

        if (store == NULL)
            continue;

        rows = clawt_memory_store_journal(store,
            (clawt_memory_scope_nth(nth) == CLAWT_MEMORY_SCOPE_AGENT)
                ? NULL : ask->agent_id,
            ask->limit, failure == NULL ? &failure : NULL);

        for (j = 0; rows != NULL && j < rows->len; j++) {
            ClawtMemoryJournalEntry *entry = g_ptr_array_index(rows, j);

            entry->scope = g_strdup(clawt_memory_scope_nth_nick(nth));
            g_ptr_array_add(all, clawt_memory_journal_entry_copy(entry));
        }
    }

    /* Newest first across the three, then cut to the limit. */
    g_ptr_array_sort(all, journal_newest_first);

    /* As a listing: empty because it could not be read is not empty. */
    if (failure != NULL && all->len == 0) {
        g_propagate_error(error, g_steal_pointer(&failure));
        return NULL;
    }
    if (failure != NULL)
        g_warning("agent %s: a memory journal could not be read: %s",
                  ask->agent_id, failure->message);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder, ask->agent_id);
    json_builder_set_member_name(builder, "keep");
    json_builder_add_int_value(builder, ask->keep);
    json_builder_set_member_name(builder, "entries");
    json_builder_begin_array(builder);

    for (i = 0; i < all->len && i < ask->limit; i++) {
        ClawtMemoryJournalEntry *entry = g_ptr_array_index(all, i);
        g_autofree gchar *line = clawt_memory_journal_describe(entry);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_int_value(builder, entry->id);
        clawt_daemon_add_string_member(builder, "scope", entry->scope);
        json_builder_set_member_name(builder, "at");
        json_builder_add_int_value(builder, entry->at);
        clawt_daemon_add_string_member(builder, "action", entry->action);
        clawt_daemon_add_string_member(builder, "memory_id",
                                       entry->memory_id);
        clawt_daemon_add_string_member(builder, "actor", entry->actor);
        clawt_daemon_add_string_member(builder, "excerpt", entry->excerpt);
        clawt_daemon_add_string_member(builder, "line", line);

        if (entry->undoes > 0) {
            json_builder_set_member_name(builder, "undoes");
            json_builder_add_int_value(builder, entry->undoes);
        }

        json_builder_set_member_name(builder, "undone_at");
        json_builder_add_int_value(builder, entry->undone_at);
        clawt_daemon_add_string_member(builder, "undone_by",
                                       entry->undone_by);
        json_builder_set_member_name(builder, "undoable");
        json_builder_add_boolean_value(builder, entry->undoable);
        clawt_daemon_add_string_member(builder, "why_not", entry->why_not);
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

/*
 * One agent's view of the journals: everything in its own database,
 * whoever made the change, and its *own* changes in its team's and the
 * fleet's -- what it did to shared memories is its review, and what a
 * teammate did is the teammate's.  The stores are chosen here; the
 * reads are journal_run()'s, off the loop when the reply can wait.
 */
JsonNode *
clawt_daemon_memory_journal(
	ClawtDaemon *self,
	JsonNode    *request,
	JsonObject  *payload
){
	const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
	ClawtAgent *agent = (agent_id != NULL)
		? clawt_agent_manager_get(self->agents, agent_id) : NULL;
	JournalAsk *ask;
	guint i;

	if (agent == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			"no such agent");

	if (clawt_agent_get_memory(agent) == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
			"that agent has no memory store; memories.enabled is off");

	ask = g_new0(JournalAsk, 1);
	ask->agent_id = g_strdup(agent_id);
	ask->limit = (guint)CLAMP(clawt_ipc_payload_int(payload, "limit", 50),
		1, 500);
	ask->keep = clawt_config_get_int(self->config, "memories.journal_keep");
	ask->stores = g_ptr_array_new();
	ask->scopes = g_array_new(FALSE, FALSE, sizeof(guint));

	for (i = 0; i < clawt_memory_scope_count(); i++) {
		ClawtMemoryStore *store = clawt_agent_manager_memory_store_for_scope(
			self->agents, agent_id, clawt_memory_scope_nth(i));

		g_ptr_array_add(ask->stores,
			(store != NULL) ? g_object_ref(store) : NULL);
		g_array_append_val(ask->scopes, i);
	}

	return clawt_daemon_memory_answer(self, request, NULL, journal_run, ask,
		journal_ask_free);
}

static gint
journal_newest_first(
	gconstpointer a,
	gconstpointer b
){
	const ClawtMemoryJournalEntry *x =
		*(const ClawtMemoryJournalEntry * const *)a;
	const ClawtMemoryJournalEntry *y =
		*(const ClawtMemoryJournalEntry * const *)b;

	if (x->at != y->at)
		return (x->at > y->at) ? -1 : 1;

	/* Same second: the row id is each database's own order. */
	if (x->id != y->id)
		return (x->id > y->id) ? -1 : 1;

	return 0;
}

/* memory.undo's store work: the permission, then the undo. */
typedef struct {
	ClawtMemoryStore *store;   /* owned */
	gchar            *agent_id;
	gint              scope;
	gint64            entry_id;
} UndoAsk;

static void
undo_ask_free(
	gpointer data
){
	UndoAsk *ask = data;

	g_clear_object(&ask->store);
	g_free(ask->agent_id);
	g_free(ask);
}

static JsonNode *
undo_run(
	gpointer   data,
	gboolean  *changed,
	GError   **error
){
	UndoAsk *ask = data;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(GPtrArray) mine = NULL;
	gboolean allowed = FALSE;
	guint i;

	/*
	 * In a shared database a row is this agent's to review only when it
	 * made the change.  The same rule as the listing, applied where the
	 * undo is decided rather than trusted to the client that drew it.
	 */
	if (ask->scope != CLAWT_MEMORY_SCOPE_AGENT) {
		mine = clawt_memory_store_journal(ask->store, ask->agent_id,
			G_MAXINT, NULL);

		for (i = 0; mine != NULL && i < mine->len; i++)
			if (((ClawtMemoryJournalEntry *)
					g_ptr_array_index(mine, i))->id == ask->entry_id)
				allowed = TRUE;

		if (!allowed) {
			g_set_error_literal(error, CLAWT_ERROR,
				CLAWT_ERROR_PERMISSION_DENIED,
				"that change to a shared memory was not made by this "
				"agent; review it from the agent that made it");
			return NULL;
		}
	}

	if (!clawt_memory_store_undo(ask->store, ask->entry_id, "operator",
			error))
		return NULL;

	*changed = TRUE;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "undone");
	json_builder_add_boolean_value(builder, TRUE);
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

JsonNode *
clawt_daemon_memory_undo(
	ClawtDaemon *self,
	JsonNode    *request,
	JsonObject  *payload
){
	const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
	const gchar *scope_nick = clawt_ipc_payload_string(payload, "scope");
	gint64 entry_id = clawt_ipc_payload_int(payload, "id", 0);
	gint scope = CLAWT_MEMORY_SCOPE_AGENT;
	ClawtMemoryStore *store;
	UndoAsk *ask;

	if (agent_id == NULL ||
		clawt_agent_manager_get(self->agents, agent_id) == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			"no such agent");

	if (entry_id <= 0)
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			"memory.undo needs the journal row's id");

	if (scope_nick != NULL &&
		!clawt_enum_from_nick(CLAWT_TYPE_MEMORY_SCOPE, scope_nick, &scope))
		return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
			"scope is agent, team or fleet");

	store = clawt_agent_manager_memory_store_for_scope(self->agents,
		agent_id, (ClawtMemoryScope)scope);

	if (store == NULL)
		return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
			"that agent has no such memory database");

	ask = g_new0(UndoAsk, 1);
	ask->store = g_object_ref(store);
	ask->agent_id = g_strdup(agent_id);
	ask->scope = scope;
	ask->entry_id = entry_id;

	return clawt_daemon_memory_answer(self, request, agent_id, undo_run, ask,
		undo_ask_free);
}
