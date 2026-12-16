/*
 * clawt-view-desk.c - remote view: the daemon's leases and calls
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawt-view-desk.h"
#include "clawt-view-tools.h"
#include "../clawt-error.h"
#include "../clawt-util.h"
#include "../ipc/clawt-ipc-proto.h"

/*
 * One live lease and what belongs to it on this side: the connection
 * it came from and the timer that ends it.
 */
typedef struct {
    ClawtViewLease *lease;
    guint64         client;
    GSource        *expiry;
} Entry;

/*
 * One call in flight.  Held by the calls table alone; finishing it
 * removes it from there first, so nothing -- a late answer, a timer, a
 * withdrawal -- can finish it twice.
 */
typedef struct {
    ClawtViewDesk     *desk;      /* unowned: the desk owns this */
    gchar             *id;
    gchar             *lease_id;
    guint64            client;
    ClawtViewCallDone  done;
    gpointer           user_data;
    GSource           *timer;
} Call;

struct _ClawtViewDesk {
    GObject parent_instance;

    GMainContext *context;
    GHashTable   *rooms;   /* room -> Entry*, owned */
    GHashTable   *calls;   /* call id -> Call*, owned */
    guint64       next_call;

    ClawtViewPushFunc push;
    gpointer          push_data;
    GDestroyNotify    push_destroy;
};

enum {
    SIGNAL_OFFERED,
    SIGNAL_WITHDRAWN,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(ClawtViewDesk, clawt_view_desk, G_TYPE_OBJECT)

static void
entry_free(gpointer data)
{
    Entry *entry = data;

    if (entry->expiry != NULL) {
        g_source_destroy(entry->expiry);
        g_source_unref(entry->expiry);
    }
    clawt_view_lease_unref(entry->lease);
    g_free(entry);
}

static void
call_free(gpointer data)
{
    Call *call = data;

    if (call->timer != NULL) {
        g_source_destroy(call->timer);
        g_source_unref(call->timer);
    }
    g_free(call->id);
    g_free(call->lease_id);
    g_free(call);
}

/*
 * Ends a call: out of the table first, then its timer, then the
 * callback.  The table owns the Call, so it is stolen rather than
 * removed -- the callback runs with the Call still alive and is the
 * last thing to touch it.
 */
static void
finish_call(ClawtViewDesk *self, const gchar *call_id, JsonNode *response,
            const GError *error)
{
    gpointer key = NULL;
    gpointer value = NULL;
    Call *call;

    if (!g_hash_table_steal_extended(self->calls, call_id, &key, &value))
        return;

    call = value;
    g_free(key);

    if (call->timer != NULL) {
        g_source_destroy(call->timer);
        g_clear_pointer(&call->timer, g_source_unref);
    }

    if (call->done != NULL)
        call->done(response, error, call->user_data);

    call_free(call);
}

static void
fail_call(ClawtViewDesk *self, const gchar *call_id, gint code,
          const gchar *message)
{
    g_autoptr(GError) error = g_error_new_literal(CLAWT_ERROR, code, message);

    finish_call(self, call_id, NULL, error);
}

/* Every call routed under one lease, failed with the same reason. */
static void
fail_lease_calls(ClawtViewDesk *self, const gchar *lease_id, gint code,
                 const gchar *message)
{
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer value;
    guint i;

    /* Collected first: finishing a call changes the table. */
    g_hash_table_iter_init(&iter, self->calls);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Call *call = value;

        if (g_strcmp0(call->lease_id, lease_id) == 0)
            g_ptr_array_add(ids, g_strdup(call->id));
    }

    for (i = 0; i < ids->len; i++)
        fail_call(self, g_ptr_array_index(ids, i), code, message);
}

/*
 * Takes the room's entry out and ends everything under it.  The lease
 * is reffed across the signal, since the entry that held it is gone.
 */
static void
end_entry(ClawtViewDesk *self, const gchar *room, const gchar *reason)
{
    gpointer key = NULL;
    gpointer value = NULL;
    g_autoptr(ClawtViewLease) lease = NULL;
    Entry *entry;

    if (!g_hash_table_steal_extended(self->rooms, room, &key, &value))
        return;

    entry = value;
    lease = clawt_view_lease_ref(entry->lease);
    g_free(key);
    entry_free(entry);

    fail_lease_calls(self, clawt_view_lease_get_id(lease),
                     CLAWT_ERROR_CANCELLED, CLAWT_VIEW_WITHDRAWN_MESSAGE);

    g_signal_emit(self, signals[SIGNAL_WITHDRAWN], 0, lease, reason);
}

typedef struct {
    ClawtViewDesk *desk;   /* unowned: dispose destroys every timer */
    gchar         *room;
    gchar         *lease_id;
} ExpiryData;

static void
expiry_data_free(gpointer data)
{
    ExpiryData *expiry = data;

    g_free(expiry->room);
    g_free(expiry->lease_id);
    g_free(expiry);
}

static gboolean
on_lease_expired(gpointer user_data)
{
    ExpiryData *expiry = user_data;
    Entry *entry = g_hash_table_lookup(expiry->desk->rooms, expiry->room);

    /*
     * The timer belongs to the entry, and end_entry() destroys it -- so
     * clear the entry's pointer first, or entry_free() would destroy the
     * source that is running this callback.  Checked against the lease
     * id in case the room was offered again in between.
     */
    if (entry != NULL &&
        g_strcmp0(clawt_view_lease_get_id(entry->lease),
                  expiry->lease_id) == 0) {
        g_clear_pointer(&entry->expiry, g_source_unref);
        end_entry(expiry->desk, expiry->room, "expired");
    }
    return G_SOURCE_REMOVE;
}

/*
 * A millisecond timer attached to the desk's own context, named here
 * where the source is attached: the ambient context is a loop nobody
 * runs for an embedded daemon, and second-granularity timers fire most
 * of a second early.
 */
static GSource *
attach_timer(ClawtViewDesk *self, guint ms, GSourceFunc func,
             gpointer data, GDestroyNotify notify)
{
    GSource *source = g_timeout_source_new(ms);

    g_source_set_callback(source, func, data, notify);
    g_source_attach(source, self->context);
    return source;
}

static void
arm_expiry(ClawtViewDesk *self, Entry *entry)
{
    ExpiryData *expiry;
    gint64 now = g_get_real_time();
    gint64 left = clawt_view_lease_get_expires_at(entry->lease) - now;
    guint ms;

    if (entry->expiry != NULL) {
        g_source_destroy(entry->expiry);
        g_clear_pointer(&entry->expiry, g_source_unref);
    }

    ms = left <= 0 ? 0 : (guint)MIN(left / 1000, (gint64)G_MAXUINT);

    expiry = g_new0(ExpiryData, 1);
    expiry->desk = self;
    expiry->room = g_strdup(clawt_view_lease_get_room(entry->lease));
    expiry->lease_id = g_strdup(clawt_view_lease_get_id(entry->lease));

    entry->expiry = attach_timer(self, ms, on_lease_expired, expiry,
                                 expiry_data_free);
}

static Entry *
find_entry_by_id(ClawtViewDesk *self, const gchar *lease_id)
{
    GHashTableIter iter;
    gpointer value;

    if (lease_id == NULL)
        return NULL;

    g_hash_table_iter_init(&iter, self->rooms);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Entry *entry = value;

        if (g_strcmp0(clawt_view_lease_get_id(entry->lease), lease_id) == 0)
            return entry;
    }
    return NULL;
}

/* ── Public API ──────────────────────────────────────────────────── */

ClawtViewDesk *
clawt_view_desk_new(GMainContext *context)
{
    ClawtViewDesk *self = g_object_new(CLAWT_TYPE_VIEW_DESK, NULL);

    self->context = context != NULL
                        ? g_main_context_ref(context)
                        : g_main_context_ref_thread_default();
    return self;
}

void
clawt_view_desk_set_push_func(ClawtViewDesk     *self,
                              ClawtViewPushFunc  func,
                              gpointer           user_data,
                              GDestroyNotify     destroy)
{
    g_return_if_fail(CLAWT_IS_VIEW_DESK(self));

    if (self->push_destroy != NULL && self->push_data != NULL)
        self->push_destroy(self->push_data);

    self->push = func;
    self->push_data = user_data;
    self->push_destroy = destroy;
}

ClawtViewLease *
clawt_view_desk_offer(ClawtViewDesk  *self,
                      guint64         client,
                      const gchar    *room,
                      const gchar    *agent,
                      JsonArray      *endpoints,
                      gboolean        drive,
                      gint64          expires_at,
                      GError        **error)
{
    g_autofree gchar *token = NULL;
    g_autofree gchar *id = NULL;
    Entry *entry;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), NULL);

    if (room == NULL || *room == '\0' || agent == NULL || *agent == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "remote view needs a room and its agent");
        return NULL;
    }

    if (expires_at <= g_get_real_time()) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "a remote-view lease must end in the future");
        return NULL;
    }

    /*
     * Not guessable: a lease id is what renew and withdraw name, and
     * though both check the connection too, an id is never the place to
     * save sixteen bytes of the kernel's randomness.
     */
    token = clawt_generate_token(error);
    if (token == NULL)
        return NULL;
    id = g_strndup(token, 24);

    /* One lease per room: the old one ends before the new one exists. */
    end_entry(self, room, "replaced");

    entry = g_new0(Entry, 1);
    entry->client = client;
    entry->lease = clawt_view_lease_new(id, room, agent, endpoints, drive,
                                        expires_at);
    g_hash_table_insert(self->rooms, g_strdup(room), entry);
    arm_expiry(self, entry);

    g_signal_emit(self, signals[SIGNAL_OFFERED], 0, entry->lease);
    return entry->lease;
}

ClawtViewLease *
clawt_view_desk_renew(ClawtViewDesk  *self,
                      guint64         client,
                      const gchar    *lease_id,
                      gint64          expires_at,
                      GError        **error)
{
    Entry *entry;
    ClawtViewLease *renewed;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), NULL);

    entry = find_entry_by_id(self, lease_id);

    /*
     * Another connection's lease answers exactly as a missing one does:
     * a client learns nothing about leases it did not make.
     */
    if (entry == NULL || entry->client != client) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "there is no such remote-view lease; it may "
                            "have ended");
        return NULL;
    }

    if (expires_at <= g_get_real_time()) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "a remote-view lease must end in the future");
        return NULL;
    }

    /* Leases are immutable; a renewal is the same lease, later. */
    renewed = clawt_view_lease_new(clawt_view_lease_get_id(entry->lease),
                                   clawt_view_lease_get_room(entry->lease),
                                   clawt_view_lease_get_agent(entry->lease),
                                   clawt_view_lease_get_endpoints(entry->lease),
                                   clawt_view_lease_get_drive(entry->lease),
                                   expires_at);
    clawt_view_lease_unref(entry->lease);
    entry->lease = renewed;
    arm_expiry(self, entry);

    g_signal_emit(self, signals[SIGNAL_OFFERED], 0, entry->lease);
    return entry->lease;
}

gboolean
clawt_view_desk_withdraw(ClawtViewDesk *self,
                         guint64        client,
                         const gchar   *lease_id,
                         const gchar   *room,
                         const gchar   *reason)
{
    Entry *entry;
    g_autofree gchar *found_room = NULL;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), FALSE);

    entry = lease_id != NULL ? find_entry_by_id(self, lease_id)
                             : (room != NULL ? g_hash_table_lookup(self->rooms, room)
                                             : NULL);
    if (entry == NULL)
        return FALSE;

    /* A client ends its own; 0 is the operator, who may end any. */
    if (client != 0 && entry->client != client)
        return FALSE;

    found_room = g_strdup(clawt_view_lease_get_room(entry->lease));
    end_entry(self, found_room, reason != NULL ? reason : "off");
    return TRUE;
}

guint
clawt_view_desk_withdraw_all(ClawtViewDesk *self, const gchar *reason)
{
    g_autoptr(GPtrArray) rooms = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), 0);

    rooms = g_hash_table_get_keys_as_ptr_array(self->rooms);
    g_ptr_array_set_free_func(rooms, NULL);

    /* Copied: ending an entry frees its key. */
    for (i = 0; i < rooms->len; i++)
        rooms->pdata[i] = g_strdup(rooms->pdata[i]);
    g_ptr_array_set_free_func(rooms, g_free);

    for (i = 0; i < rooms->len; i++)
        end_entry(self, g_ptr_array_index(rooms, i), reason);

    return rooms->len;
}

void
clawt_view_desk_client_closed(ClawtViewDesk *self, guint64 client)
{
    g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    guint i;

    g_return_if_fail(CLAWT_IS_VIEW_DESK(self));

    if (client == 0)
        return;

    g_hash_table_iter_init(&iter, self->rooms);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        Entry *entry = value;

        if (entry->client == client)
            g_ptr_array_add(rooms, g_strdup(key));
    }

    for (i = 0; i < rooms->len; i++)
        end_entry(self, g_ptr_array_index(rooms, i), "closed");
}

ClawtViewLease *
clawt_view_desk_find(ClawtViewDesk *self, const gchar *agent,
                     const gchar *room)
{
    Entry *entry;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), NULL);

    if (agent == NULL || room == NULL)
        return NULL;

    entry = g_hash_table_lookup(self->rooms, room);
    if (entry == NULL)
        return NULL;

    /*
     * The room's lease is for the room's agent.  Another agent that is
     * also a member of the room -- a group room -- gets "off": the
     * operator turned the screen on for one agent, by name.
     */
    if (g_strcmp0(clawt_view_lease_get_agent(entry->lease), agent) != 0)
        return NULL;

    return entry->lease;
}

ClawtViewLease *
clawt_view_desk_get_room_lease(ClawtViewDesk *self, const gchar *room)
{
    Entry *entry;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), NULL);

    if (room == NULL)
        return NULL;
    entry = g_hash_table_lookup(self->rooms, room);
    return entry != NULL ? entry->lease : NULL;
}

guint64
clawt_view_desk_get_lease_client(ClawtViewDesk *self, const gchar *lease_id)
{
    Entry *entry;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), 0);

    entry = find_entry_by_id(self, lease_id);
    return entry != NULL ? entry->client : 0;
}

GPtrArray *
clawt_view_desk_dup_leases(ClawtViewDesk *self)
{
    GPtrArray *out;
    GHashTableIter iter;
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), NULL);

    out = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_view_lease_unref);
    g_hash_table_iter_init(&iter, self->rooms);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Entry *entry = value;

        g_ptr_array_add(out, clawt_view_lease_ref(entry->lease));
    }
    return out;
}

/*
 * What a call's timer does when it fires: fail the call with this code.
 * The ordinary timer says the client was too slow; a call that could not
 * be sent at all gets a zero-length timer saying so, which is how its
 * failure arrives from the context rather than inside
 * clawt_view_desk_call() -- a caller is never re-entered before it has
 * finished arranging for the answer.
 *
 * The desk is not reffed: a timer belongs to its call, the call to the
 * desk's table, and the table destroys the timer when the call goes.  A
 * ref here would be a cycle that kept a desk with calls in flight alive
 * for ever.
 */
typedef struct {
    ClawtViewDesk *desk;
    gchar         *call_id;
    gint           code;
    const gchar   *message;
} CallTimer;

static void
call_timer_free(gpointer data)
{
    CallTimer *timer = data;

    g_free(timer->call_id);
    g_free(timer);
}

static gboolean
on_call_timer(gpointer user_data)
{
    CallTimer *timer = user_data;
    Call *call = g_hash_table_lookup(timer->desk->calls, timer->call_id);

    /*
     * This source is the call's timer: drop the call's pointer to it so
     * finish_call() does not destroy the source running this callback.
     */
    if (call != NULL) {
        g_clear_pointer(&call->timer, g_source_unref);
        fail_call(timer->desk, timer->call_id, timer->code, timer->message);
    }
    return G_SOURCE_REMOVE;
}

static void
arm_call_timer(ClawtViewDesk *self, Call *call, guint ms, gint code,
               const gchar *message)
{
    CallTimer *timer = g_new0(CallTimer, 1);

    if (call->timer != NULL) {
        g_source_destroy(call->timer);
        g_clear_pointer(&call->timer, g_source_unref);
    }

    timer->desk = self;
    timer->call_id = g_strdup(call->id);
    timer->code = code;
    timer->message = message;
    call->timer = attach_timer(self, ms, on_call_timer, timer,
                               call_timer_free);
}

static JsonNode *
build_call_frame(ClawtViewLease *lease, const gchar *call_id,
                 const gchar *endpoint, const gchar *tool,
                 JsonObject *arguments)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    JsonNode *frame = clawt_ipc_request_new("view.call", NULL);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "lease");
    json_builder_add_string_value(builder, clawt_view_lease_get_id(lease));
    json_builder_set_member_name(builder, "call_id");
    json_builder_add_string_value(builder, call_id);
    json_builder_set_member_name(builder, "endpoint");
    json_builder_add_string_value(builder, endpoint);
    json_builder_set_member_name(builder, "request");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");
    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, call_id);
    json_builder_set_member_name(builder, "method");
    json_builder_add_string_value(builder, "tools/call");
    json_builder_set_member_name(builder, "params");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, tool);
    json_builder_set_member_name(builder, "arguments");
    if (arguments != NULL) {
        JsonNode *copy = json_node_new(JSON_NODE_OBJECT);

        json_node_set_object(copy, arguments);
        json_builder_add_value(builder, copy);
    } else {
        json_builder_begin_object(builder);
        json_builder_end_object(builder);
    }
    json_builder_end_object(builder);
    json_builder_end_object(builder);
    json_builder_end_object(builder);

    json_object_set_member(json_node_get_object(frame), "payload",
                           json_builder_get_root(builder));
    return frame;
}

void
clawt_view_desk_call(ClawtViewDesk     *self,
                     ClawtViewLease    *lease,
                     const gchar       *endpoint,
                     const gchar       *tool,
                     JsonObject        *arguments,
                     guint              timeout_ms,
                     ClawtViewCallDone  done,
                     gpointer           user_data)
{
    g_autoptr(JsonNode) frame = NULL;
    Call *call;
    Entry *entry;
    gboolean sent = FALSE;

    g_return_if_fail(CLAWT_IS_VIEW_DESK(self));
    g_return_if_fail(lease != NULL);
    g_return_if_fail(endpoint != NULL && tool != NULL);

    entry = find_entry_by_id(self, clawt_view_lease_get_id(lease));

    call = g_new0(Call, 1);
    call->desk = self;
    call->id = g_strdup_printf("vc%" G_GUINT64_FORMAT, ++self->next_call);
    call->lease_id = g_strdup(clawt_view_lease_get_id(lease));
    call->client = entry != NULL ? entry->client : 0;
    call->done = done;
    call->user_data = user_data;
    g_hash_table_insert(self->calls, g_strdup(call->id), call);

    /*
     * The bound is armed before the frame goes, so there is no moment
     * at which a call exists without one.
     */
    arm_call_timer(self, call, MAX(timeout_ms, 1), CLAWT_ERROR_TIMEOUT,
                   "The operator's machine did not answer in time. Remote "
                   "view may be slow or stuck there; say so rather than "
                   "retrying in a loop.");

    if (entry != NULL && self->push != NULL) {
        frame = build_call_frame(lease, call->id, endpoint, tool, arguments);
        sent = self->push(entry->client, frame, self->push_data);
    }

    if (!sent)
        arm_call_timer(self, call, 0, CLAWT_ERROR_NOT_CONNECTED,
                       "The operator's client could not be reached; remote "
                       "view has ended.");
}

gboolean
clawt_view_desk_result(ClawtViewDesk *self,
                       guint64        client,
                       const gchar   *call_id,
                       JsonNode      *response)
{
    Call *call;

    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), FALSE);

    if (call_id == NULL || response == NULL)
        return FALSE;

    call = g_hash_table_lookup(self->calls, call_id);
    if (call == NULL) {
        g_info("view: an answer to call %s arrived after it ended; "
               "dropped", call_id);
        return FALSE;
    }

    if (call->client != client) {
        g_message("view: connection %" G_GUINT64_FORMAT " answered call %s, "
                  "which was sent to another connection; dropped",
                  client, call_id);
        return FALSE;
    }

    finish_call(self, call_id, response, NULL);
    return TRUE;
}

guint
clawt_view_desk_count_calls(ClawtViewDesk *self)
{
    g_return_val_if_fail(CLAWT_IS_VIEW_DESK(self), 0);
    return g_hash_table_size(self->calls);
}

/* ── GObject ─────────────────────────────────────────────────────── */

static void
clawt_view_desk_dispose(GObject *object)
{
    ClawtViewDesk *self = CLAWT_VIEW_DESK(object);

    /*
     * Every call is answered before the desk goes: a deferred reply that
     * nobody finished would leave an agent's tool call waiting for its
     * whole timeout on a daemon that has stopped.
     */
    if (self->rooms != NULL)
        clawt_view_desk_withdraw_all(self, "stopped");

    /* A call whose lease was already gone when it was made. */
    if (self->calls != NULL) {
        g_autoptr(GPtrArray) ids = g_hash_table_get_keys_as_ptr_array(self->calls);
        guint i;

        g_ptr_array_set_free_func(ids, NULL);
        for (i = 0; i < ids->len; i++)
            ids->pdata[i] = g_strdup(ids->pdata[i]);
        g_ptr_array_set_free_func(ids, g_free);
        for (i = 0; i < ids->len; i++)
            fail_call(self, g_ptr_array_index(ids, i), CLAWT_ERROR_CANCELLED,
                      CLAWT_VIEW_WITHDRAWN_MESSAGE);
    }

    if (self->push_destroy != NULL && self->push_data != NULL)
        self->push_destroy(self->push_data);
    self->push = NULL;
    self->push_data = NULL;
    self->push_destroy = NULL;

    G_OBJECT_CLASS(clawt_view_desk_parent_class)->dispose(object);
}

static void
clawt_view_desk_finalize(GObject *object)
{
    ClawtViewDesk *self = CLAWT_VIEW_DESK(object);

    g_clear_pointer(&self->rooms, g_hash_table_unref);
    g_clear_pointer(&self->calls, g_hash_table_unref);
    g_clear_pointer(&self->context, g_main_context_unref);

    G_OBJECT_CLASS(clawt_view_desk_parent_class)->finalize(object);
}

static void
clawt_view_desk_class_init(ClawtViewDeskClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_view_desk_dispose;
    object_class->finalize = clawt_view_desk_finalize;

    /**
     * ClawtViewDesk::offered:
     * @self: the desk
     * @lease: the lease, new or renewed
     *
     * A room's remote view started, or was renewed.
     */
    signals[SIGNAL_OFFERED] =
        g_signal_new("offered", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 1,
                     CLAWT_TYPE_VIEW_LEASE);

    /**
     * ClawtViewDesk::withdrawn:
     * @self: the desk
     * @lease: the lease that ended
     * @reason: why: `off`, `closed`, `expired`, `replaced`, `stopped`
     *
     * A room's remote view ended.  Its calls have already failed.
     */
    signals[SIGNAL_WITHDRAWN] =
        g_signal_new("withdrawn", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 2,
                     CLAWT_TYPE_VIEW_LEASE, G_TYPE_STRING);
}

static void
clawt_view_desk_init(ClawtViewDesk *self)
{
    self->rooms = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        entry_free);
    self->calls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        call_free);
}
