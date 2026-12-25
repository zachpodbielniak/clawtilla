/*
 * daemon-attachment.c - Files carried between a client and an agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A file up to CLAWT_ATTACHMENT_FRAME_BYTES goes in one attachment.put
 * and comes back in one attachment.get.  A larger one, up to
 * CLAWT_ATTACHMENT_MAX_BYTES, is begun, sent in pieces and saved when the
 * last piece is here; it is read back with an `offset` (VENTURE #976).
 *
 * What a client has half sent is held in memory, belongs to its
 * connection, and is bounded by what it said it would send before any of
 * it arrives.  Nothing is written until a file is whole, so a client that
 * goes away leaves nothing behind to clean up.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "chat/clawt-room-private.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

/* ── Saving a whole file ─────────────────────────────────────────── */

typedef struct {
    ClawtDaemon     *daemon;       /* owned */
    ClawtIpcPending *pending;      /* owned, until answered; or NULL */
    JsonNode        *request;
    ClawtExchange   *exchange;
    gchar           *agent_id;
    gchar           *safe;         /* a basename, checked */
    gchar           *store_dir;    /* the daemon's own copies, or NULL */
    gchar           *upload;       /* the upload this ends, or NULL */
    gboolean         in_guest;     /* the agent sees the mount point */
    GBytes          *bytes;

    /* what the worker found */
    gchar           *host_path;
    gchar           *id;
    GError          *error;
} SaveJob;

static void
save_job_free(gpointer data)
{
    SaveJob *job = data;

    g_clear_object(&job->daemon);
    g_clear_pointer(&job->request, json_node_unref);
    g_clear_object(&job->exchange);
    g_free(job->agent_id);
    g_free(job->safe);
    g_free(job->store_dir);
    g_free(job->upload);
    g_clear_pointer(&job->bytes, g_bytes_unref);
    g_free(job->host_path);
    g_free(job->id);
    g_clear_error(&job->error);
    g_free(job);
}

/*
 * How many files of one name are counted up; after that the number is a
 * random one.  Every pasted picture is image.png, so an agent whose
 * drop-box nobody tidies gets there, and was then sent no more.
 */
#define SAME_NAME_MAX (1000)
#define RANDOM_NAME_TRIES (8)

/* @name as it is, or its @nth: "shot.png", "shot-2.png", "shot-3.png". */
static gchar *
nth_name(const gchar *name, guint nth)
{
    g_autofree gchar *suffix = nth <= SAME_NAME_MAX
        ? g_strdup_printf("%u", nth) : g_uuid_string_random();
    const gchar *dot = strrchr(name, '.');

    if (nth <= 1)
        return g_strdup(name);

    /* ".bashrc" has no extension */
    if (dot == NULL || dot == name)
        return g_strdup_printf("%s-%s", name, suffix);

    return g_strdup_printf("%.*s-%s%s", (gint)(dot - name), name, suffix,
                           dot);
}

/*
 * The agent's copy, under a name nothing in its drop-box has: every
 * pasted picture is called image.png, and a second one written over the
 * first left the agent reading the wrong picture under both messages.
 * A file the agent left there itself is as safe.  The name is claimed by
 * the write, so two sent at once cannot both take it.
 */
static gboolean
save_job_place(SaveJob *job, const gchar *dir, const gchar *data,
               gsize length)
{
    const gchar *root = clawt_exchange_get_root(job->exchange);
    guint nth;

    for (nth = 1; nth <= SAME_NAME_MAX + RANDOM_NAME_TRIES; nth++) {
        g_autofree gchar *name = nth_name(job->safe, nth);
        g_autofree gchar *path = g_build_filename(dir, name, NULL);
        g_autoptr(GError) error = NULL;

        /* asked first, so a taken name does not cost writing the file */
        if (clawt_beneath_exists(root, path, FALSE))
            continue;

        if (clawt_beneath_write_new(root, path, FALSE, data, (gssize)length,
                                    0600, &error)) {
            job->host_path = g_steal_pointer(&path);
            g_free(job->safe);
            job->safe = g_steal_pointer(&name);
            return TRUE;
        }

        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_EXISTS)) {
            g_propagate_error(&job->error, g_steal_pointer(&error));
            return FALSE;
        }
    }

    g_set_error(&job->error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                "%s has no free name like %s; send it under another name",
                job->agent_id, job->safe);
    return FALSE;
}

/* Disk only: the agent's copy in the exchange, then the daemon's own. */
static void
save_job_write(SaveJob *job)
{
    g_autoptr(GError) store_error = NULL;
    g_autofree gchar *dir = NULL;
    gsize length = 0;
    const gchar *data = g_bytes_get_data(job->bytes, &length);

    /*
     * The agent's own directory, made if this is the first thing ever
     * put in it: resolve() answers where a path *would* be, so without
     * this the very first attachment failed on a directory that had never
     * been created.  Here and not on the loop, because it applies the size
     * limit too, and that reads the whole exchange (VENTURE #1030).
     */
    if (!clawt_exchange_prepare(job->exchange, job->agent_id, &job->error))
        return;

    /*
     * Resolved here, next to the write, and not before the worker was
     * started: the answer is about links on disk at this moment.
     */
    dir = clawt_exchange_resolve(job->exchange, job->agent_id, job->agent_id,
                                 TRUE, &job->error);

    /* and written below the exchange, whose directories agents can change */
    if (dir == NULL || !save_job_place(job, dir, data, length))
        return;

    /*
     * And a copy in the daemon's own keeping, named by id, as an agent's
     * file is -- so the operator's message can carry `clawt:<id>` and
     * every client shows the picture by asking for it over IPC.  The
     * host path alone only drew a preview for a client that could open
     * that exact path itself: a remote or sandboxed one showed nothing,
     * and the exchange's size cap would have taken even a local one's
     * picture in time.  Best effort: the agent has its file either way.
     *
     * From the bytes, not from the path, which the agent can write; and
     * under the name the agent's copy got, so removing one finds both.
     */
    if (job->store_dir == NULL)
        return;

    job->id = clawt_attachment_store_bytes(job->store_dir, job->safe,
                                           job->bytes, &store_error);

    if (job->id == NULL)
        g_warning("attachment: %s was saved for %s but not kept for the "
                  "clients: %s", job->safe, job->agent_id,
                  store_error != NULL ? store_error->message : "?");
}

/* What attachment.put, and the last attachment.piece, answer. */
static JsonNode *
save_job_reply(SaveJob *job)
{
    g_autoptr(JsonBuilder) builder = NULL;

    if (job->error != NULL)
        return clawt_ipc_error_new(job->request, job->error->code,
                                   job->error->message);

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, job->safe);
    json_builder_set_member_name(builder, "host_path");
    json_builder_add_string_value(builder, job->host_path);

    /*
     * The path to *tell the agent*, which is not the host path when
     * it lives in a container: the exchange is mounted, so the
     * agent sees it somewhere else entirely and a host path would
     * send it looking for a file that is not there.
     */
    json_builder_set_member_name(builder, "path");

    if (job->in_guest) {
        g_autofree gchar *guest = g_build_filename(
            CLAWT_EXCHANGE_MOUNT_POINT, job->agent_id, job->safe, NULL);

        json_builder_add_string_value(builder, guest);
    } else {
        json_builder_add_string_value(builder, job->host_path);
    }

    json_builder_set_member_name(builder, "bytes");
    json_builder_add_int_value(builder,
                               (gint64)g_bytes_get_size(job->bytes));

    if (job->id != NULL) {
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, job->id);
    }

    json_builder_end_object(builder);

    return clawt_ipc_response_new(job->request,
                                  json_builder_get_root(builder));
}

static void
save_job_thread(GTask *task, gpointer source, gpointer data,
                GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    save_job_write(data);
    g_task_return_boolean(task, TRUE);
}

static void
on_saved(GObject *source, GAsyncResult *result, gpointer data)
{
    SaveJob *job = g_task_get_task_data(G_TASK(result));

    (void)source;
    (void)data;

    /* Counted against its connection until now: the bytes were held. */
    if (job->upload != NULL && job->daemon->attachment_uploads != NULL)
        g_hash_table_remove(job->daemon->attachment_uploads, job->upload);

    clawt_ipc_pending_respond(g_steal_pointer(&job->pending),
                              save_job_reply(job));

    /*
     * Here rather than with the task, whose last reference may be the
     * worker's: a daemon must not be finalized on a thread of its own.
     */
    g_clear_object(&job->daemon);
}

/*
 * Saves a whole file and answers @request, off the loop: 32 MiB written
 * twice on a slow disk is not something every other client waits for.
 *
 * Returns: (transfer full) (nullable): the reply when there was nobody to
 *   answer later (a call from inside the process) or it was refused
 *   outright, else %NULL
 */
static JsonNode *
save_start(ClawtDaemon *self, JsonNode *request, ClawtAgent *agent,
           const gchar *safe, GBytes *bytes, const gchar *upload)
{
    const gchar *agent_id = clawt_agent_get_id(agent);
    const gchar *computer = clawt_agent_config_get_string(
        clawt_agent_get_config(agent), "computer.type");
    g_autoptr(GError) error = NULL;
    g_autoptr(GTask) task = NULL;
    SaveJob *job;

    job = g_new0(SaveJob, 1);
    job->daemon = g_object_ref(self);
    job->request = json_node_ref(request);
    job->exchange = g_object_ref(self->exchange);
    job->agent_id = g_strdup(agent_id);
    job->safe = g_strdup(safe);
    job->store_dir = g_strdup(self->attachment_dir);
    job->upload = g_strdup(upload);
    job->in_guest = g_strcmp0(computer, "container") == 0 ||
                    g_strcmp0(computer, "vm") == 0;
    job->bytes = g_bytes_ref(bytes);

    if (!clawt_ipc_server_can_defer(self->ipc_server) ||
        (job->pending = clawt_ipc_server_defer(self->ipc_server,
                                               request)) == NULL) {
        JsonNode *reply;

        save_job_write(job);
        reply = save_job_reply(job);
        save_job_free(job);

        if (upload != NULL)
            g_hash_table_remove(self->attachment_uploads, upload);

        return reply;
    }

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);

    task = g_task_new(NULL, NULL, on_saved, NULL);

    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(task, job, save_job_free);
    g_task_run_in_thread(task, save_job_thread);

    return NULL;
}

/*
 * What a client named: an agent there is, and a file name that is one.
 *
 * The name is taken apart and rebuilt rather than trusted.  It comes
 * from a filename a person dragged in or a clipboard suggestion, and
 * "../../.ssh/authorized_keys" is a name.
 *
 * Returns: (transfer full) (nullable): the refusal, or %NULL with @agent
 *   and @safe set
 */
static JsonNode *
check_target(ClawtDaemon *self, JsonNode *request, JsonObject *payload,
             ClawtAgent **agent, gchar **safe)
{
    const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
    const gchar *name = clawt_ipc_payload_string(payload, "name");

    *agent = (agent_id != NULL)
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;

    if (*agent == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "no such agent");

    if (name == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "a name is required");

    if (self->exchange == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                   "there is no exchange directory");

    *safe = g_path_get_basename(name);

    if ((*safe)[0] == '\0' || g_strcmp0(*safe, ".") == 0 ||
        g_strcmp0(*safe, "..") == 0 ||
        g_strcmp0(*safe, G_DIR_SEPARATOR_S) == 0)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "that is not a usable file name");

    return NULL;
}

/* ── Files half sent ─────────────────────────────────────────────── */

typedef struct {
    guint64     client;      /* the connection it belongs to; 0 in-process */
    gchar      *agent_id;
    gchar      *safe;
    gsize       declared;    /* what attachment.begin said, and the bound */
    GByteArray *bytes;       /* what has arrived; %NULL once being saved */
} Upload;

static void
upload_free(gpointer data)
{
    Upload *upload = data;

    g_free(upload->agent_id);
    g_free(upload->safe);
    g_clear_pointer(&upload->bytes, g_byte_array_unref);
    g_free(upload);
}

static gboolean
upload_is_of(gpointer key, gpointer value, gpointer user_data)
{
    (void)key;

    return ((Upload *)value)->client == *(guint64 *)user_data;
}

static void
on_uploader_closed(ClawtIpcServer *server, guint64 client, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    (void)server;

    if (self->attachment_uploads != NULL)
        g_hash_table_foreach_remove(self->attachment_uploads, upload_is_of,
                                    &client);
}

void
clawt_daemon_attachments_stop(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->ipc_server != NULL && self->attachment_closed_handler != 0)
        g_signal_handler_disconnect(self->ipc_server,
                                    self->attachment_closed_handler);

    self->attachment_closed_handler = 0;
    g_clear_pointer(&self->attachment_uploads, g_hash_table_unref);
}

static JsonNode *
handle_begin(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    gint64 declared = clawt_ipc_payload_int(payload, "bytes", 0);
    guint64 client = self->ipc_server != NULL
        ? clawt_ipc_server_get_current_client(self->ipc_server) : 0;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *safe = NULL;
    ClawtAgent *agent = NULL;
    GHashTableIter iter;
    gpointer value;
    Upload *upload;
    JsonNode *refusal;
    gchar *id;
    guint held = 0;
    gsize held_bytes = 0;

    refusal = check_target(self, request, payload, &agent, &safe);
    if (refusal != NULL)
        return refusal;

    if (declared <= 0)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "bytes, the size of the file, is "
                                   "required");

    if (!clawt_attachment_check_size(safe, (guint64)declared, &error))
        return clawt_ipc_error_new(request, error->code, error->message);

    if (self->attachment_uploads == NULL) {
        self->attachment_uploads = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, upload_free);

        if (self->ipc_server != NULL)
            self->attachment_closed_handler = g_signal_connect(
                self->ipc_server, "client-closed",
                G_CALLBACK(on_uploader_closed), self);
    }

    /*
     * Judged by what was promised rather than by what is here, so the
     * answer comes before the bytes do.
     */
    g_hash_table_iter_init(&iter, self->attachment_uploads);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const Upload *other = value;

        if (other->client != client)
            continue;

        held++;
        held_bytes += other->declared;
    }

    if (held >= CLAWT_ATTACHMENT_MAX_UPLOADS ||
        held_bytes + (gsize)declared > CLAWT_ATTACHMENT_MAX_UPLOAD_BYTES) {
        g_autofree gchar *message = g_strdup_printf(
            "this connection has %u unfinished uploads of %" G_GSIZE_FORMAT
            " MiB together; %d of %d MiB is the most. Finish one, or drop "
            "it with attachment.abort", held, held_bytes >> 20,
            CLAWT_ATTACHMENT_MAX_UPLOADS,
            CLAWT_ATTACHMENT_MAX_UPLOAD_BYTES >> 20);

        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT, message);
    }

    upload = g_new0(Upload, 1);
    upload->client = client;
    upload->agent_id = g_strdup(clawt_agent_get_id(agent));
    upload->safe = g_steal_pointer(&safe);
    upload->declared = (gsize)declared;
    upload->bytes = g_byte_array_new();

    id = clawt_generate_id(NULL);
    g_hash_table_insert(self->attachment_uploads, id, upload);

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "upload");
    json_builder_add_string_value(builder, id);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * The upload a request names, if it is this connection's.
 *
 * Somebody else's is "no such upload", in the same words as one that was
 * never begun.
 */
static Upload *
find_upload(ClawtDaemon *self, JsonObject *payload, const gchar **id)
{
    guint64 client = self->ipc_server != NULL
        ? clawt_ipc_server_get_current_client(self->ipc_server) : 0;
    Upload *upload;

    *id = clawt_ipc_payload_string(payload, "upload");

    if (*id == NULL || self->attachment_uploads == NULL)
        return NULL;

    upload = g_hash_table_lookup(self->attachment_uploads, *id);

    return upload != NULL && upload->client == client ? upload : NULL;
}

/* Refuses a piece and forgets the file: what is held is not the file. */
static JsonNode *
refuse_piece(ClawtDaemon *self, JsonNode *request, const gchar *id,
             const gchar *why)
{
    g_hash_table_remove(self->attachment_uploads, id);

    return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT, why);
}

static JsonNode *
handle_piece(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    const gchar *id = NULL;
    const gchar *encoded = clawt_ipc_payload_string(payload, "data");
    gint64 offset = clawt_ipc_payload_int(payload, "offset", -1);
    Upload *upload = find_upload(self, payload, &id);
    g_autofree guchar *raw = NULL;
    g_autofree gchar *key = NULL;
    g_autoptr(GBytes) whole = NULL;
    ClawtAgent *agent;
    JsonNode *reply;
    gsize length = 0;

    if (upload == NULL || upload->bytes == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "no such upload; begin it again");

    if (encoded == NULL)
        return refuse_piece(self, request, id, "data is required; the "
                            "upload was dropped");

    if (offset != (gint64)upload->bytes->len)
        return refuse_piece(self, request, id, "that piece does not follow "
                            "the last one; the upload was dropped");

    raw = g_base64_decode(encoded, &length);

    /* Before it is kept, not after: what accumulates is what is bounded. */
    if (raw == NULL || length == 0 ||
        length > upload->declared - upload->bytes->len)
        return refuse_piece(self, request, id, "that piece is empty, or "
                            "longer than what is left of the file; the "
                            "upload was dropped");

    g_byte_array_append(upload->bytes, raw, (guint)length);

    if (upload->bytes->len < upload->declared) {
        g_autoptr(JsonBuilder) builder = json_builder_new();

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "received");
        json_builder_add_int_value(builder, (gint64)upload->bytes->len);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request,
                                      json_builder_get_root(builder));
    }

    /* Asked again: the agent may have been removed while this came in. */
    agent = clawt_agent_manager_get(self->agents, upload->agent_id);
    if (agent == NULL || self->exchange == NULL) {
        g_hash_table_remove(self->attachment_uploads, id);
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "no such agent");
    }

    whole = g_byte_array_free_to_bytes(g_steal_pointer(&upload->bytes));
    key = g_strdup(id);
    reply = save_start(self, request, agent, upload->safe, whole, key);

    /* An answer already means the file is not being saved any more. */
    if (reply != NULL)
        g_hash_table_remove(self->attachment_uploads, key);

    return reply;
}

static JsonNode *
handle_abort(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    const gchar *id = NULL;
    Upload *upload = find_upload(self, payload, &id);

    /* One being saved is whole already: it is not half of anything. */
    if (upload == NULL || upload->bytes == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "no such upload");

    g_hash_table_remove(self->attachment_uploads, id);

    return clawt_ipc_response_new(request, NULL);
}

static JsonNode *
handle_put(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    const gchar *encoded = clawt_ipc_payload_string(payload, "data");
    g_autofree gchar *safe = NULL;
    g_autofree guchar *raw = NULL;
    g_autoptr(GBytes) bytes = NULL;
    ClawtAgent *agent = NULL;
    JsonNode *refusal;
    gsize length = 0;

    refusal = check_target(self, request, payload, &agent, &safe);
    if (refusal != NULL)
        return refusal;

    if (encoded == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "name and data are both required");

    raw = g_base64_decode(encoded, &length);

    if (raw == NULL || length == 0)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "the attachment is empty");

    bytes = g_bytes_new_take(g_steal_pointer(&raw), length);

    return save_start(self, request, agent, safe, bytes, NULL);
}

/* ── Reading one back ────────────────────────────────────────────── */

/*
 * @length bytes of @fd from @offset; short only where the file ends.
 *
 * Returns: (transfer full) (nullable): the bytes, or %NULL if unreadable
 */
static guchar *
read_part(gint fd, gint64 offset, gsize length, gsize *got)
{
    g_autofree guchar *part = g_malloc(length + 1);

    *got = 0;

    while (*got < length) {
        gssize n = pread(fd, part + *got, length - *got,
                         (off_t)(offset + (gint64)*got));

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return NULL;
        if (n == 0)
            break;

        *got += (gsize)n;
    }

    return g_steal_pointer(&part);
}

static JsonNode *
handle_get(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    const gchar *id = clawt_ipc_payload_string(payload, "id");
    gboolean in_pieces = payload != NULL &&
                         json_object_has_member(payload, "offset");
    gint64 offset = in_pieces
        ? clawt_ipc_payload_int(payload, "offset", -1) : 0;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *name = NULL;
    g_autofree guchar *part = NULL;
    g_autofree gchar *encoded = NULL;
    struct stat st;
    gsize length = 0;
    gint fd;

    /*
     * The bytes, not the path.
     *
     * A client may be on another machine entirely -- that is what
     * connection profiles are for -- so handing it a filename would
     * work on this host and show nothing anywhere else, which reads
     * as a broken image rather than as an unsupported setup.
     *
     * The id is checked rather than trusted: clawt_attachment_path()
     * refuses anything outside the character set an id is made of,
     * which is what stops a request for a path of somebody's
     * choosing reading a file this was never meant to serve.
     */
    if (id == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "which attachment?");

    if (self->attachment_dir == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "this daemon keeps no attachments");

    path = clawt_attachment_path(self->attachment_dir, id);
    fd = path != NULL ? g_open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK, 0)
                      : -1;

    if (fd < 0)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "no such attachment");

    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "no such attachment");
    }

    name = clawt_attachment_name(id);

    /*
     * Refused by its size, not read and then found too long to send: a
     * client from before 0.101.0 asks for the whole of it.
     */
    if (!in_pieces && st.st_size > CLAWT_ATTACHMENT_FRAME_BYTES) {
        g_autofree gchar *message = g_strdup_printf(
            "%s is %.1f MiB, and one reply holds %.1f MiB: ask for it in "
            "pieces, with `offset` (clients since 0.101.0 do; update this "
            "one)", name, (gdouble)st.st_size / 1048576.0,
            CLAWT_ATTACHMENT_FRAME_BYTES / 1048576.0);

        close(fd);
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   message);
    }

    if (offset < 0 || offset > (gint64)st.st_size) {
        close(fd);
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "that offset is not in the file");
    }

    length = (gsize)((gint64)st.st_size - offset);
    if (in_pieces)
        length = MIN(length, (gsize)CLAWT_ATTACHMENT_PIECE_BYTES);

    part = read_part(fd, offset, length, &length);
    close(fd);

    if (part == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "that attachment could not be read");

    encoded = g_base64_encode(part, length);

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, name);
    json_builder_set_member_name(builder, "bytes");
    json_builder_add_int_value(builder, (gint64)st.st_size);

    /* Only to one who asked: it is how a client tells a piece from all. */
    if (in_pieces) {
        json_builder_set_member_name(builder, "offset");
        json_builder_add_int_value(builder, offset);
    }

    json_builder_set_member_name(builder, "base64");
    json_builder_add_string_value(builder, encoded);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* ── Removing one, and the ones nobody names ─────────────────────── */

typedef struct {
    ClawtDaemon     *daemon;       /* owned */
    ClawtIpcPending *pending;      /* owned, until answered; or NULL */
    JsonNode        *request;
    gchar           *name;         /* a basename: a file's name, or an id */
    gchar           *host_path;    /* that name in the agent's exchange */
    gchar           *store_dir;    /* or NULL */
    gchar           *transcripts;

    /* what the worker found */
    gchar           *removed;      /* the exchange file, or NULL */
    guint            copies;
    gint             failed;       /* errno of an unlink that did not work */
} RemoveJob;

static void
remove_job_free(gpointer data)
{
    RemoveJob *job = data;

    g_clear_object(&job->daemon);
    g_clear_pointer(&job->request, json_node_unref);
    g_free(job->name);
    g_free(job->host_path);
    g_free(job->store_dir);
    g_free(job->transcripts);
    g_free(job->removed);
    g_free(job);
}

/*
 * The agent's file, and the daemon's own copies of it.
 *
 * A client names what it has on screen, and that is the file's name for
 * one the operator sent from this machine and the copy's id for anything
 * it fetched.  Either way both go: "delete permanently" left the copy
 * here, served to every client that asked, for as long as the state
 * directory lived.  The other half is matched on its bytes as well as its
 * name, so a later file of the same name is not taken with it; and a copy
 * another conversation gives for another agent's file stays.
 */
static void
remove_job_run(RemoveJob *job)
{
    g_autoptr(GPtrArray) ids = NULL;
    g_autofree gchar *file = NULL;
    guint i;

    if (job->store_dir != NULL &&
        clawt_attachment_is_stored(job->store_dir, job->name)) {
        g_autofree gchar *copy = g_build_filename(job->store_dir, job->name,
                                                  NULL);
        g_autofree gchar *folder = g_path_get_dirname(job->host_path);
        g_autoptr(GDir) exchange = g_dir_open(folder, 0, NULL);
        const gchar *leaf;

        while (file == NULL && exchange != NULL &&
               (leaf = g_dir_read_name(exchange)) != NULL) {
            g_autofree gchar *path = g_build_filename(folder, leaf, NULL);

            if (clawt_attachment_names_match(job->name, leaf) &&
                clawt_attachment_same_file(copy, path))
                file = g_steal_pointer(&path);
        }

        ids = g_ptr_array_new_with_free_func(g_free);
        g_ptr_array_add(ids, g_strdup(job->name));
    } else {
        file = g_strdup(job->host_path);
        if (job->store_dir != NULL) {
            ids = clawt_attachment_ids_of(job->store_dir, file);
            clawt_attachment_keep_others(ids, job->transcripts, file);
        }
    }

    if (file != NULL) {
        if (g_unlink(file) == 0)
            job->removed = g_strdup(file);
        else if (errno != ENOENT)
            job->failed = errno;
    }

    /* A file still there keeps its copies: nothing was deleted. */
    for (i = 0; job->failed == 0 && ids != NULL && i < ids->len; i++)
        if (clawt_attachment_delete(job->store_dir,
                                    g_ptr_array_index(ids, i)))
            job->copies++;
}

static JsonNode *
remove_job_reply(RemoveJob *job)
{
    g_autoptr(JsonBuilder) builder = NULL;

    if (job->failed != 0)
        return clawt_ipc_error_new(job->request, CLAWT_ERROR_FAILED,
                                   g_strerror(job->failed));

    if (job->removed == NULL && job->copies == 0)
        return clawt_ipc_error_new(job->request, CLAWT_ERROR_NOT_FOUND,
                                   "that file is not there any more");

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "removed");
    json_builder_add_string_value(builder, job->removed != NULL
                                               ? job->removed : job->name);
    json_builder_set_member_name(builder, "copies");
    json_builder_add_int_value(builder, job->copies);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(job->request,
                                  json_builder_get_root(builder));
}

static void
remove_job_thread(GTask *task, gpointer source, gpointer data,
                  GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    remove_job_run(data);
    g_task_return_boolean(task, TRUE);
}

static void
on_removed(GObject *source, GAsyncResult *result, gpointer data)
{
    RemoveJob *job = g_task_get_task_data(G_TASK(result));

    (void)source;
    (void)data;

    clawt_ipc_pending_respond(g_steal_pointer(&job->pending),
                              remove_job_reply(job));

    /* On this thread; see on_saved(). */
    g_clear_object(&job->daemon);
}

static JsonNode *
handle_remove(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
    const gchar *name = clawt_ipc_payload_string(payload, "name");
    g_autoptr(GError) error = NULL;
    g_autoptr(GTask) task = NULL;
    g_autofree gchar *safe = NULL;
    g_autofree gchar *relative = NULL;
    g_autofree gchar *host_path = NULL;
    RemoveJob *job;

    if (agent_id == NULL || name == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "agent and name are both required");

    if (self->exchange == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                   "there is no exchange directory");

    /*
     * Rebuilt from its basename and resolved through the exchange,
     * exactly as attachment.put does. A client asking to delete
     * "../../../etc/passwd" gets a refusal about a file in its own
     * drop-box that does not exist.
     */
    safe = g_path_get_basename(name);
    relative = g_build_filename(agent_id, safe, NULL);
    host_path = clawt_exchange_resolve(self->exchange, agent_id, relative,
                                       TRUE, &error);

    if (host_path == NULL)
        return clawt_ipc_error_new(request, error->code, error->message);

    job = g_new0(RemoveJob, 1);
    job->daemon = g_object_ref(self);
    job->request = json_node_ref(request);
    job->name = g_steal_pointer(&safe);
    job->host_path = g_steal_pointer(&host_path);
    job->store_dir = g_strdup(self->attachment_dir);
    job->transcripts = g_build_filename(self->state_dir, "transcripts", NULL);

    if (!clawt_ipc_server_can_defer(self->ipc_server) ||
        (job->pending = clawt_ipc_server_defer(self->ipc_server,
                                               request)) == NULL) {
        JsonNode *reply;

        remove_job_run(job);
        reply = remove_job_reply(job);
        remove_job_free(job);

        return reply;
    }

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);

    task = g_task_new(NULL, NULL, on_removed, NULL);

    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(task, job, remove_job_free);
    g_task_run_in_thread(task, remove_job_thread);

    return NULL;
}

typedef struct {
    gchar  *dir;
    gchar  *transcripts;
    gint64  before;
} SweepJob;

static void
sweep_job_free(gpointer data)
{
    SweepJob *job = data;

    g_free(job->dir);
    g_free(job->transcripts);
    g_free(job);
}

/* Holds nothing of the daemon's, so a stop does not wait for it. */
static void
sweep_job_thread(GTask *task, gpointer source, gpointer data,
                 GCancellable *cancellable)
{
    SweepJob *job = data;
    g_autoptr(GError) error = NULL;
    guint removed;

    (void)source;
    (void)cancellable;

    removed = clawt_attachment_sweep(job->dir, job->transcripts, job->before,
                                     &error);

    if (error != NULL)
        g_warning("attachments: nothing removed: a transcript could not be "
                  "read: %s", error->message);
    else if (removed > 0)
        g_message("attachments: removed %u kept cop%s no conversation names",
                  removed, removed == 1 ? "y" : "ies");

    g_task_return_boolean(task, TRUE);
}

void
clawt_daemon_attachments_sweep(ClawtDaemon *self, gint64 now)
{
    g_autoptr(GTask) task = NULL;
    SweepJob *job;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /* Once a day, and not before the daemon has been up for an hour. */
    if (self->attachments_swept_at == 0)
        self->attachments_swept_at = now - 23 * 60 * 60;

    if (self->attachment_dir == NULL || self->state_dir == NULL ||
        now - self->attachments_swept_at < 24 * 60 * 60)
        return;

    /* A copy named only in a line that has no room yet is not unnamed. */
    if (clawt_room_unwritten_any())
        return;

    self->attachments_swept_at = now;

    job = g_new0(SweepJob, 1);
    job->dir = g_strdup(self->attachment_dir);
    job->transcripts = g_build_filename(self->state_dir, "transcripts", NULL);
    job->before = now - CLAWT_ATTACHMENT_ORPHAN_SECONDS;

    /* Its end goes to the loop that runs, or an embedded daemon keeps it. */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    task = g_task_new(NULL, NULL, NULL, NULL);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(task, job, sweep_job_free);
    g_task_run_in_thread(task, sweep_job_thread);
}

JsonNode *
clawt_daemon_handle_attachment(ClawtDaemon *self, const gchar *kind,
                               JsonNode *request, JsonObject *payload,
                               gboolean *handled)
{
    *handled = TRUE;

    if (g_strcmp0(kind, "attachment.get") == 0)
        return handle_get(self, request, payload);

    if (g_strcmp0(kind, "attachment.put") == 0)
        return handle_put(self, request, payload);

    if (g_strcmp0(kind, "attachment.begin") == 0)
        return handle_begin(self, request, payload);

    if (g_strcmp0(kind, "attachment.piece") == 0)
        return handle_piece(self, request, payload);

    if (g_strcmp0(kind, "attachment.abort") == 0)
        return handle_abort(self, request, payload);

    if (g_strcmp0(kind, "attachment.remove") == 0)
        return handle_remove(self, request, payload);

    *handled = FALSE;
    return NULL;
}
