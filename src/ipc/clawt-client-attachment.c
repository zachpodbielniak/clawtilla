/*
 * clawt-client-attachment.c - A file of any allowed size over the daemon's socket
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every client promised files up to 32 MB and sent each as base64 in one
 * frame, and a frame holds 8 MiB: anything over about 6 MB was accepted
 * by the composer and then not sent, and an agent's larger file could be
 * listed and never opened (VENTURE #976).  The frame limit bounds what a
 * peer can make the daemon hold before it has said who it is, so it is
 * the file that is cut up.
 */

#include "ipc/clawt-client-attachment.h"
#include "chat/clawt-attachment.h"
#include "clawt-error.h"

#include <string.h>

/* How long one piece may take.  The file as a whole has no deadline. */
#define PIECE_TIMEOUT_SECONDS (120)

#define QUEUE_KEY "clawt-attachment-transfers"

/* One file on its way, in either direction. */
typedef struct {
    GTask        *task;       /* not owned: it owns this */
    GMainContext *context;    /* the caller's, for every request */

    /* sending */
    gchar        *agent;
    gchar        *name;       /* also the name a read reports */
    GBytes       *bytes;
    gchar        *upload;     /* attachment.begin's id, once it answered */
    gsize         offset;     /* how much has been acknowledged */
    gsize         in_flight;  /* the piece being acknowledged */

    /* reading */
    gchar        *id;
    GByteArray   *got;
    gint64        total;
} Transfer;

static void transfer_start(Transfer *t);

static void
transfer_free(gpointer data)
{
    Transfer *t = data;

    g_main_context_unref(t->context);
    g_free(t->agent);
    g_free(t->name);
    g_clear_pointer(&t->bytes, g_bytes_unref);
    g_free(t->upload);
    g_free(t->id);
    g_clear_pointer(&t->got, g_byte_array_unref);
    g_free(t);
}

/* ── One at a time ───────────────────────────────────────────────── */

/* The transfers of one client; the head is the one under way. */
static GQueue *
transfer_queue(ClawtClient *client)
{
    GQueue *queue = g_object_get_data(G_OBJECT(client), QUEUE_KEY);

    if (queue == NULL) {
        queue = g_queue_new();
        g_object_set_data_full(G_OBJECT(client), QUEUE_KEY, queue,
                               (GDestroyNotify)g_queue_free);
    }

    return queue;
}

/* Takes over @task: it is dropped by transfer_done(). */
static void
transfer_push(ClawtClient *client, GTask *task)
{
    GQueue *queue = transfer_queue(client);

    g_queue_push_tail(queue, task);

    if (g_queue_get_length(queue) == 1)
        transfer_start(g_task_get_task_data(task));
}

/*
 * Ends the head of the queue and starts the next.
 *
 * The next is started before this one's caller hears, and that caller
 * may be the last to hold the client, so both are kept for the length of
 * this function.  @result or @error, never both.
 */
static void
transfer_done(Transfer *t, gpointer result, GDestroyNotify free_result,
              GError *error)
{
    g_autoptr(GTask) task = t->task;
    g_autoptr(ClawtClient) client = g_object_ref(
        g_task_get_source_object(task));
    GQueue *queue = transfer_queue(client);
    GTask *next;

    g_queue_remove(queue, task);
    next = g_queue_peek_head(queue);

    if (next != NULL)
        transfer_start(g_task_get_task_data(next));

    if (error != NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, result, free_result);
}

/*
 * A transfer that failed after attachment.begin tells the daemon to
 * forget it, rather than leaving it held for as long as the connection
 * lasts.  Nobody waits for the answer: the daemon may be the one that
 * dropped it.
 */
static void
transfer_fail(Transfer *t, GError *error)
{
    ClawtClient *client = g_task_get_source_object(t->task);

    if (t->upload != NULL && clawt_client_is_connected(client)) {
        g_main_context_push_thread_default(t->context);
        clawt_client_request_async(client, "attachment.abort",
                                   clawt_ipc_payload_new("upload", t->upload,
                                                         NULL),
                                   NULL, NULL, NULL);
        g_main_context_pop_thread_default(t->context);
    }

    transfer_done(t, NULL, NULL, error);
}

/*
 * The task is made on the caller's context, and so is every request of
 * it -- also one started by another transfer's end, which may belong to
 * a different context.
 */
static void
transfer_request(Transfer *t, const gchar *kind, JsonNode *payload,
                 GAsyncReadyCallback callback)
{
    g_main_context_push_thread_default(t->context);
    clawt_client_request_async_full(g_task_get_source_object(t->task), kind,
                                    payload, PIECE_TIMEOUT_SECONDS,
                                    g_task_get_cancellable(t->task),
                                    callback, t);
    g_main_context_pop_thread_default(t->context);
}

static Transfer *
transfer_new(ClawtClient *client, GCancellable *cancellable,
             GAsyncReadyCallback callback, gpointer user_data, gpointer tag)
{
    Transfer *t = g_new0(Transfer, 1);

    t->task = g_task_new(client, cancellable, callback, user_data);
    t->context = g_main_context_ref_thread_default();
    g_task_set_source_tag(t->task, tag);
    g_task_set_task_data(t->task, t, transfer_free);

    /* A cancelled request says so itself; see the request it ends. */
    g_task_set_check_cancellable(t->task, FALSE);

    return t;
}

/* The object in a reply's payload, or %NULL. */
static JsonObject *
reply_object(JsonNode *reply)
{
    return reply != NULL && JSON_NODE_HOLDS_OBJECT(reply)
        ? json_node_get_object(reply) : NULL;
}

/* ── Sending ─────────────────────────────────────────────────────── */

/* @length bytes of the file from @offset, as base64. */
static gchar *
encode_part(GBytes *bytes, gsize offset, gsize length)
{
    gsize size = 0;
    const guchar *data = g_bytes_get_data(bytes, &size);

    return g_base64_encode(data + offset, length);
}

static void send_piece(Transfer *t);

static void
on_piece_sent(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Transfer *t = user_data;
    JsonNode *reply;
    GError *error = NULL;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);

    if (reply == NULL) {
        transfer_fail(t, error);
        return;
    }

    t->offset += t->in_flight;

    if (t->offset < g_bytes_get_size(t->bytes)) {
        json_node_unref(reply);
        send_piece(t);
        return;
    }

    /* The last piece is answered as attachment.put is. */
    transfer_done(t, reply, (GDestroyNotify)json_node_unref, NULL);
}

static void
send_piece(Transfer *t)
{
    gsize left = g_bytes_get_size(t->bytes) - t->offset;
    g_autofree gchar *encoded = NULL;
    JsonNode *payload;

    t->in_flight = MIN(left, (gsize)CLAWT_ATTACHMENT_PIECE_BYTES);
    encoded = encode_part(t->bytes, t->offset, t->in_flight);

    payload = clawt_ipc_payload_new("upload", t->upload, "data", encoded,
                                    NULL);
    json_object_set_int_member(json_node_get_object(payload), "offset",
                               (gint64)t->offset);
    transfer_request(t, "attachment.piece", payload, on_piece_sent);
}

static void
on_begun(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Transfer *t = user_data;
    g_autoptr(JsonNode) reply = NULL;
    GError *error = NULL;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);

    /*
     * A daemon from before 0.101.0 answers any kind it lacks this way.
     * Its own sentence names a frame kind; the person sending a file
     * needs to know which size would have gone.
     */
    if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED) &&
        strstr(error->message, "does not understand") != NULL) {
        g_clear_error(&error);
        g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "%s is %.1f MiB, and this daemon is older than 0.101.0: "
                    "it takes files up to %.1f MiB. Update it, or put the "
                    "file in a shared folder", t->name,
                    g_bytes_get_size(t->bytes) / 1048576.0,
                    CLAWT_ATTACHMENT_FRAME_BYTES / 1048576.0);
    }

    if (reply == NULL) {
        transfer_fail(t, error);
        return;
    }

    t->upload = g_strdup(clawt_ipc_payload_string(reply_object(reply),
                                                  "upload"));

    if (t->upload == NULL) {
        transfer_fail(t, g_error_new(CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                                     "the daemon did not say how to send %s",
                                     t->name));
        return;
    }

    send_piece(t);
}

static void
start_put(Transfer *t)
{
    gsize size = g_bytes_get_size(t->bytes);
    JsonNode *payload;

    if (size <= CLAWT_ATTACHMENT_FRAME_BYTES) {
        g_autofree gchar *encoded = encode_part(t->bytes, 0, size);

        t->in_flight = size;
        transfer_request(t, "attachment.put",
                         clawt_ipc_payload_new("agent", t->agent,
                                               "name", t->name,
                                               "data", encoded, NULL),
                         on_piece_sent);
        return;
    }

    payload = clawt_ipc_payload_new("agent", t->agent, "name", t->name, NULL);
    json_object_set_int_member(json_node_get_object(payload), "bytes",
                               (gint64)size);
    transfer_request(t, "attachment.begin", payload, on_begun);
}

/* ── Reading ─────────────────────────────────────────────────────── */

static void ask_piece(Transfer *t);

static void
on_piece_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Transfer *t = user_data;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree guchar *raw = NULL;
    GError *error = NULL;
    JsonObject *object;
    const gchar *encoded;
    gboolean whole;
    gint64 total;
    gsize length = 0;

    reply = clawt_client_request_finish(CLAWT_CLIENT(source), result, &error);

    /* What an older daemon says: the whole file in one reply is too much. */
    if (g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL)) {
        g_clear_error(&error);
        g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "this file is over %.1f MiB, which a daemon older than "
                    "0.101.0 cannot send; update the daemon",
                    CLAWT_ATTACHMENT_FRAME_BYTES / 1048576.0);
    }

    if (reply == NULL) {
        transfer_fail(t, error);
        return;
    }

    object = reply_object(reply);
    encoded = clawt_ipc_payload_string(object, "base64");
    total = clawt_ipc_payload_int(object, "bytes", -1);

    if (encoded == NULL || total < 0) {
        transfer_fail(t, g_error_new(CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                                     "the daemon sent no bytes"));
        return;
    }

    if (t->name == NULL)
        t->name = g_strdup(clawt_ipc_payload_string(object, "name"));

    /* An older daemon answers with no `offset`, and the whole file. */
    whole = !json_object_has_member(object, "offset");

    /* Refused by what it says it is, before any more is kept. */
    if (total > (gint64)CLAWT_ATTACHMENT_MAX_BYTES) {
        clawt_attachment_check_size(t->name, (guint64)total, &error);
        transfer_fail(t, error);
        return;
    }

    raw = g_base64_decode(encoded, &length);

    if ((t->got->len > 0 && total != t->total) ||
        t->got->len + length > (gsize)total ||
        (length == 0 && t->got->len < (gsize)total) ||
        (whole && length != (gsize)total)) {
        transfer_fail(t, g_error_new(CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                                     "the daemon sent a different number of "
                                     "bytes than the file has"));
        return;
    }

    t->total = total;
    g_byte_array_append(t->got, raw, (guint)length);

    if (t->got->len < (gsize)total) {
        ask_piece(t);
        return;
    }

    transfer_done(t, g_byte_array_free_to_bytes(g_steal_pointer(&t->got)),
                  (GDestroyNotify)g_bytes_unref, NULL);
}

static void
ask_piece(Transfer *t)
{
    JsonNode *payload = clawt_ipc_payload_new("id", t->id, NULL);

    /* An older daemon ignores this and sends everything. */
    json_object_set_int_member(json_node_get_object(payload), "offset",
                               (gint64)t->got->len);
    transfer_request(t, "attachment.get", payload, on_piece_read);
}

static void
transfer_start(Transfer *t)
{
    if (t->bytes != NULL)
        start_put(t);
    else
        ask_piece(t);
}

/* ── The calls ───────────────────────────────────────────────────── */

void
clawt_client_put_attachment_async(ClawtClient         *self,
                                  const gchar         *agent,
                                  const gchar         *name,
                                  GBytes              *bytes,
                                  GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data)
{
    Transfer *t;
    GError *error = NULL;

    g_return_if_fail(CLAWT_IS_CLIENT(self));
    g_return_if_fail(name != NULL);
    g_return_if_fail(bytes != NULL);

    t = transfer_new(self, cancellable, callback, user_data,
                     clawt_client_put_attachment_async);

    if (!clawt_attachment_check_size(name, g_bytes_get_size(bytes), &error)) {
        g_autoptr(GTask) task = t->task;

        g_task_return_error(task, error);
        return;
    }

    /* A missing agent is the daemon's to refuse, as it always was. */
    t->agent = g_strdup(agent != NULL ? agent : "");
    t->name = g_strdup(name);
    t->bytes = g_bytes_ref(bytes);
    transfer_push(self, t->task);
}

JsonNode *
clawt_client_put_attachment_finish(ClawtClient   *self,
                                   GAsyncResult  *result,
                                   GError       **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

void
clawt_client_get_attachment_async(ClawtClient         *self,
                                  const gchar         *id,
                                  GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data)
{
    Transfer *t;

    g_return_if_fail(CLAWT_IS_CLIENT(self));
    g_return_if_fail(id != NULL);

    t = transfer_new(self, cancellable, callback, user_data,
                     clawt_client_get_attachment_async);
    t->id = g_strdup(id);
    t->got = g_byte_array_new();
    transfer_push(self, t->task);
}

GBytes *
clawt_client_get_attachment_finish(ClawtClient   *self,
                                   GAsyncResult  *result,
                                   gchar        **name,
                                   GError       **error)
{
    Transfer *t;
    GBytes *bytes;

    if (name != NULL)
        *name = NULL;

    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    t = g_task_get_task_data(G_TASK(result));
    bytes = g_task_propagate_pointer(G_TASK(result), error);

    if (bytes != NULL && name != NULL)
        *name = g_strdup(t->name);

    return bytes;
}

/* ── Waited for ──────────────────────────────────────────────────── */

static void
on_waited(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GAsyncResult **slot = user_data;

    (void)source;
    *slot = g_object_ref(result);
}

/*
 * Runs the client's context until @slot is filled.
 *
 * It always is: every request of a transfer has a deadline on that same
 * context, a lost connection fails them all, and a transfer waiting its
 * turn is behind ones for which the same holds.
 */
static void
wait_for(ClawtClient *self, GAsyncResult **slot)
{
    while (*slot == NULL)
        g_main_context_iteration(clawt_client_get_context(self), TRUE);
}

JsonNode *
clawt_client_put_attachment(ClawtClient  *self,
                            const gchar  *agent,
                            const gchar  *name,
                            GBytes       *bytes,
                            GError      **error)
{
    g_autoptr(ClawtClient) held = NULL;
    g_autoptr(GAsyncResult) result = NULL;

    g_return_val_if_fail(CLAWT_IS_CLIENT(self), NULL);
    g_return_val_if_fail(name != NULL && bytes != NULL, NULL);

    held = g_object_ref(self);
    g_main_context_push_thread_default(clawt_client_get_context(self));
    clawt_client_put_attachment_async(self, agent, name, bytes, NULL,
                                      on_waited, &result);
    wait_for(self, &result);
    g_main_context_pop_thread_default(clawt_client_get_context(self));

    return clawt_client_put_attachment_finish(self, result, error);
}

GBytes *
clawt_client_get_attachment(ClawtClient  *self,
                            const gchar  *id,
                            gchar       **name,
                            GError      **error)
{
    g_autoptr(ClawtClient) held = NULL;
    g_autoptr(GAsyncResult) result = NULL;

    if (name != NULL)
        *name = NULL;

    g_return_val_if_fail(CLAWT_IS_CLIENT(self), NULL);
    g_return_val_if_fail(id != NULL, NULL);

    held = g_object_ref(self);
    g_main_context_push_thread_default(clawt_client_get_context(self));
    clawt_client_get_attachment_async(self, id, NULL, on_waited, &result);
    wait_for(self, &result);
    g_main_context_pop_thread_default(clawt_client_get_context(self));

    return clawt_client_get_attachment_finish(self, result, name, error);
}
