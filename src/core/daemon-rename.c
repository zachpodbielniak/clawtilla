/*
 * daemon-rename.c - agent.rename: one agent, a new id, its history kept
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Changing an agent's id used to mean editing it in clawtilla.yaml, which
 * is a removal and an addition: the new agent started with an empty
 * workspace and none of its rooms, tasks or sessions, the old one's
 * notices stayed unread, and `agent import --from` -- the other way round
 * -- copied a 24 GB workspace on the daemon's main loop until the
 * watchdog killed it (VENTURE #440, #441).  A rename moves the agent
 * instead.
 *
 * In stages, so the daemon's context never waits on the disk or on
 * podman, and the files never disagree with the configuration:
 *
 *  1. On the context, the refusals: the agent must be stopped, with
 *     nothing in its mailbox and no machine of its own, and the new id
 *     must be free.
 *  2. On a thread of its own, its container is committed and set aside
 *     (container_stage()).  Not on the store writer: a commit takes as
 *     long as the container is big, and every message, task and event
 *     the daemon stores is written there (VENTURE #1002).
 *  3. On the store writer -- after every transcript line already queued
 *     for the old rooms -- its state directory and its workspace are
 *     renamed and its rooms' transcripts written out under their new
 *     ids, the old ones kept.
 *  4. Back on the context, the configuration (every value the schema
 *     marks as naming an agent) is changed and saved.  A save answers
 *     before it is written, and is refused if the file was edited by
 *     hand meanwhile, so nothing else follows until it has landed
 *     (VENTURE #998).
 *  5. Then every store that names the agent follows
 *     (rename_in_stores()), the reload drops the old id and starts the
 *     new one, and only now are the old transcripts deleted.
 *
 * All the while nothing is handed to anybody for a room whose id is
 * about to change (clawt_mailbox_router_set_renaming()).
 *
 * Any step up to the save failing undoes the ones before it
 * (rename_unwind()).
 *
 * And a daemon that ends in the middle -- killed, or stopped and out of
 * patience -- leaves the rename to the next one (VENTURE #1023).  What is
 * about to move is written to `<state_dir>/renames/<from>.yaml` before
 * the first of it does, a plain list of steps, and the record goes once
 * everything has followed.  At its start a daemon asks the configuration
 * which way: it names the new id, so the save landed and the rest is
 * done now; it names the old one, so what moved is moved back.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "chat/clawt-room-private.h"
#include "clawt-store-writer.h"

#include <errno.h>
#include <string.h>
#include <yaml-glib.h>
#include <glib/gstdio.h>

#define RECORD_SUFFIX ".yaml"

/* A worktree in the workspace, whose repository is told it moved. */
typedef struct {
    gchar *repository;
    gchar *from;
    gchar *to;
} RenameCheckout;

static void
rename_checkout_free(gpointer data)
{
    RenameCheckout *checkout = data;

    g_free(checkout->repository);
    g_free(checkout->from);
    g_free(checkout->to);
    g_free(checkout);
}

/* One file or directory to move, and the transcript rewrites. */
typedef struct {
    gchar    *from;
    gchar    *to;
    gboolean  transcript;   /* rewrite `room` and `sender` on the way */
    gchar    *old_room;
    gchar    *new_room;
    goffset   size;         /* of the transcript, as it was rewritten */
    gboolean  done;
} RenameMove;

typedef struct {
    ClawtDaemon     *daemon;
    GMainContext    *context;
    ClawtIpcPending *pending;      /* NULL in-process: every stage waits */
    JsonNode        *request;
    JsonNode        *reply;        /* in-process, and not settled into */
    gchar           *from;
    gchar           *to;
    gchar           *workspace;    /* where it is after, for the answer */
    gchar           *old_workspace;   /* where it was, or NULL: not moved */
    GPtrArray       *checkouts;    /* RenameCheckout, once it has moved */
    GPtrArray       *moves;        /* RenameMove, in order */

    /*
     * Its own container, when it has one (see container_stage()):
     * @container is the name it has now, @connection its podman
     * connection; @backup and @snapshot are set once the old one is
     * moved aside and committed, and @set_aside says the undo must
     * bring it back.
     */
    gchar           *container;
    gchar           *connection;
    gchar           *backup;
    gchar           *snapshot;
    gboolean         set_aside;

    /* An earlier daemon's, taken up at start; @forward: it is to be done. */
    gboolean         forward;
    gboolean         stuck;            /* something is not where it belongs:
                                        * the record stays */
    gchar           *record;           /* it, as last written or as read */

    gboolean         config_renamed;   /* in memory, whatever the file says */
    guint            references;
    guint            rooms;
    guint            tasks;
    guint            waits;
    ClawtTranscriptIndex *index;       /* owned: what recall reads */
    GError          *error;            /* why it is being undone */
} RenameJob;

static void
rename_move_free(gpointer data)
{
    RenameMove *move = data;

    g_free(move->from);
    g_free(move->to);
    g_free(move->old_room);
    g_free(move->new_room);
    g_free(move);
}

static void
rename_job_clear(gpointer data)
{
    RenameJob *job = data;

    g_clear_object(&job->daemon);
    g_clear_object(&job->index);
    g_clear_pointer(&job->context, g_main_context_unref);
    if (job->pending != NULL)
        clawt_ipc_pending_respond(
            job->pending,
            clawt_ipc_error_new(job->request, CLAWT_ERROR_FAILED,
                                "the daemon stopped before the rename was "
                                "done"));
    g_clear_pointer(&job->request, json_node_unref);
    g_clear_pointer(&job->reply, json_node_unref);
    g_free(job->from);
    g_free(job->to);
    g_free(job->workspace);
    g_free(job->old_workspace);
    g_clear_pointer(&job->checkouts, g_ptr_array_unref);
    g_clear_pointer(&job->moves, g_ptr_array_unref);
    g_free(job->container);
    g_free(job->connection);
    g_free(job->backup);
    g_free(job->record);
    g_free(job->snapshot);
    g_clear_error(&job->error);
}

/* Main context only, but for the last stage, whose cleanup is a writer's. */
static void
rename_job_release(gpointer data)
{
    g_atomic_rc_box_release_full(data, rename_job_clear);
}

/*
 * Whether @a and @b are one place, neither needing to exist: the same
 * name in the same directory, which two texts may spell differently
 * (/home is a link to /var/home on an ostree system).
 */
static gboolean
same_place(const gchar *a, const gchar *b)
{
    g_autofree gchar *a_name = NULL;
    g_autofree gchar *b_name = NULL;
    g_autofree gchar *a_parent = NULL;
    g_autofree gchar *b_parent = NULL;
    GStatBuf a_info;
    GStatBuf b_info;

    if (g_strcmp0(a, b) == 0)
        return TRUE;

    a_name = g_path_get_basename(a);
    b_name = g_path_get_basename(b);
    a_parent = g_path_get_dirname(a);
    b_parent = g_path_get_dirname(b);

    return g_strcmp0(a_name, b_name) == 0 &&
           g_stat(a_parent, &a_info) == 0 && g_stat(b_parent, &b_info) == 0 &&
           a_info.st_dev == b_info.st_dev && a_info.st_ino == b_info.st_ino;
}

/*
 * One more thing to move -- unless it is on the list already.  With
 * `defaults.workspace_root` left alone an agent's workspace *is* its
 * state directory, and the second move of the one directory found
 * nothing at the old place and failed the rename of every agent on a
 * default fleet (VENTURE #1020).
 */
static void
add_move(RenameJob *job, const gchar *from, const gchar *to,
         const gchar *old_room, const gchar *new_room)
{
    RenameMove *move;
    guint i;

    for (i = 0; old_room == NULL && i < job->moves->len; i++) {
        move = g_ptr_array_index(job->moves, i);

        if (!move->transcript && same_place(move->from, from))
            return;
    }

    move = g_new0(RenameMove, 1);
    move->from = g_strdup(from);
    move->to = g_strdup(to);
    move->transcript = old_room != NULL;
    move->old_room = g_strdup(old_room);
    move->new_room = g_strdup(new_room);
    g_ptr_array_add(job->moves, move);
}

/* ── The record of it ────────────────────────────────────────────── */

/* A test's look at each step, on whichever thread it is taken. */
static ClawtDaemonRenameStep rename_step = NULL;

void
clawt_daemon_rename_set_step(ClawtDaemonRenameStep func)
{
    rename_step = func;
}

static void
note_step(const gchar *step)
{
    if (rename_step != NULL)
        rename_step(step);
}

static gchar *
record_path(ClawtDaemon *self, const gchar *from)
{
    g_autofree gchar *name = g_strconcat(from, RECORD_SUFFIX, NULL);

    return g_build_filename(self->state_dir, "renames", name, NULL);
}

static void
set_string(YamlMapping *map, const gchar *key, const gchar *value)
{
    if (value != NULL)
        yaml_mapping_set_string_member(map, key, value);
}

/*
 * Every step on the list, as it stands, before the first is taken.  Off
 * the daemon's context: it is made durable, and that waits on the disk.
 */
static gboolean
record_write(RenameJob *job, GError **error)
{
    g_autoptr(YamlNode) root = yaml_node_new_mapping(NULL);
    g_autoptr(YamlNode) steps = yaml_node_new_sequence(NULL);
    g_autoptr(YamlGenerator) generator = yaml_generator_new();
    YamlMapping *map = yaml_node_get_mapping(root);
    g_autofree gchar *path = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *text = NULL;
    guint i;

    /* Never started: there is no next start to read it. */
    if (job->daemon->state_dir == NULL)
        return TRUE;

    /* No two alike: see record_unlink(). */
    yaml_mapping_set_int_member(map, "written", g_get_real_time());
    set_string(map, "from", job->from);
    set_string(map, "to", job->to);
    set_string(map, "workspace", job->workspace);
    set_string(map, "old_workspace", job->old_workspace);

    if (job->snapshot != NULL) {
        g_autoptr(YamlNode) box = yaml_node_new_mapping(NULL);
        YamlMapping *box_map = yaml_node_get_mapping(box);

        set_string(box_map, "name", job->container);
        set_string(box_map, "connection", job->connection);
        set_string(box_map, "set_aside", job->backup);
        set_string(box_map, "image", job->snapshot);
        yaml_mapping_set_member(map, "container", box);
    }

    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);
        g_autoptr(YamlNode) step = yaml_node_new_mapping(NULL);
        YamlMapping *step_map = yaml_node_get_mapping(step);

        set_string(step_map, "step", move->transcript ? "transcript"
                                                      : "move");
        set_string(step_map, "from", move->from);
        set_string(step_map, "to", move->to);
        set_string(step_map, "room", move->old_room);
        set_string(step_map, "new_room", move->new_room);
        yaml_sequence_add_element(yaml_node_get_sequence(steps), step);
    }
    yaml_mapping_set_member(map, "steps", steps);

    path = record_path(job->daemon, job->from);
    dir = g_path_get_dirname(path);
    yaml_generator_set_root(generator, root);
    text = yaml_generator_to_data(generator, NULL, error);

    if (text == NULL || !clawt_ensure_dir(dir, 0700, error) ||
        !g_file_set_contents_full(path, text, -1,
                                  G_FILE_SET_CONTENTS_CONSISTENT |
                                  G_FILE_SET_CONTENTS_DURABLE,
                                  0600, error)) {
        g_prefix_error(error, "what the rename moves could not be written "
                              "down first: ");
        return FALSE;
    }

    g_free(job->record);
    job->record = g_steal_pointer(&text);
    return TRUE;
}

/* A record to remove, and what it said. */
typedef struct {
    ClawtDaemon *daemon;    /* counts it in rename_records, or NULL */
    gchar *path;
    gchar *text;
} RecordEnd;

static void
record_end_free(gpointer data)
{
    RecordEnd *end = data;

    g_free(end->path);
    g_free(end->text);
    g_free(end);
}

/*
 * On the store writer.  Only the one this rename wrote: the stores may
 * have taken long enough that the id is given and renamed again since, and
 * that rename's record is not ours to remove.
 */
static void
record_unlink(gpointer data)
{
    RecordEnd *end = data;
    g_autofree gchar *now = NULL;

    if (!g_file_get_contents(end->path, &now, NULL, NULL) ||
        g_strcmp0(now, end->text) != 0)
        return;

    if (g_unlink(end->path) != 0 && errno != ENOENT)
        g_warning("%s could not be removed: %s", end->path,
                  g_strerror(errno));
}

static void
on_record_settled(GObject *source, GAsyncResult *result, gpointer data)
{
    RecordEnd *end = data;

    (void)source;
    (void)result;

    /* let go of here, on the loop: the writer must not drop the last one */
    end->daemon->rename_records--;
    g_clear_object(&end->daemon);

    clawt_store_writer_push(record_unlink, data, record_end_free);
}

/*
 * The rename is over: its record goes, behind every write the stores have
 * queued for it.  Gone before them, a daemon killed then would leave
 * tasks under an id nobody has and nothing to say so.
 */
static void
record_forget(RenameJob *job)
{
    ClawtDaemon *self = job->daemon;
    RecordEnd *end;

    if (job->stuck || self->state_dir == NULL || job->record == NULL)
        return;

    end = g_new0(RecordEnd, 1);
    end->path = record_path(self, job->from);
    end->text = g_strdup(job->record);

    if (self->task_store == NULL) {
        clawt_store_writer_push(record_unlink, end, record_end_free);
        return;
    }

    /*
     * The answer comes on this loop, so a stop goes on turning it until
     * then: one that did not left the record of a finished rename behind.
     */
    end->daemon = g_object_ref(self);
    self->rename_records++;

    g_main_context_push_thread_default(job->context);
    clawt_task_store_settle_async(self->task_store, NULL, on_record_settled,
                                  end);
    g_main_context_pop_thread_default(job->context);
}

/* What a record says, or %NULL with @error when it says nothing sure. */
static RenameJob *
record_read(ClawtDaemon *self, const gchar *from, GError **error)
{
    g_autofree gchar *path = record_path(self, from);
    g_autofree gchar *text = NULL;
    g_autoptr(YamlParser) parser = yaml_parser_new();
    YamlNode *root;
    YamlMapping *map;
    YamlMapping *box;
    YamlSequence *steps;
    const gchar *to;
    RenameJob *job;
    guint i;

    if (!g_file_get_contents(path, &text, NULL, error) ||
        !yaml_parser_load_from_data(parser, text, -1, error))
        return NULL;

    root = yaml_parser_get_root(parser);
    map = root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING
        ? yaml_node_get_mapping(root) : NULL;
    to = map != NULL ? yaml_mapping_get_string_member(map, "to") : NULL;

    if (to == NULL || !clawt_is_valid_id(to) ||
        g_strcmp0(yaml_mapping_get_string_member(map, "from"), from) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_PARSE,
                    "it is not a record of renaming '%s'", from);
        return NULL;
    }

    job = g_atomic_rc_box_new0(RenameJob);
    job->daemon = g_object_ref(self);
    job->context = g_main_context_ref(self->main_context != NULL
                                          ? self->main_context
                                          : g_main_context_default());
    job->from = g_strdup(from);
    job->to = g_strdup(to);
    job->workspace = g_strdup(yaml_mapping_get_string_member(map,
                                                             "workspace"));
    job->old_workspace = g_strdup(
        yaml_mapping_get_string_member(map, "old_workspace"));
    job->moves = g_ptr_array_new_with_free_func(rename_move_free);
    job->record = g_strdup(text);

    box = yaml_mapping_get_mapping_member(map, "container");
    if (box != NULL) {
        job->container = g_strdup(
            yaml_mapping_get_string_member(box, "name"));
        job->connection = g_strdup(
            yaml_mapping_get_string_member(box, "connection"));
        job->backup = g_strdup(
            yaml_mapping_get_string_member(box, "set_aside"));
        job->snapshot = g_strdup(
            yaml_mapping_get_string_member(box, "image"));
    }

    steps = yaml_mapping_get_sequence_member(map, "steps");
    for (i = 0; steps != NULL && i < yaml_sequence_get_length(steps); i++) {
        YamlMapping *step = yaml_sequence_get_mapping_element(steps, i);
        const gchar *old_path = step != NULL
            ? yaml_mapping_get_string_member(step, "from") : NULL;
        const gchar *new_path = step != NULL
            ? yaml_mapping_get_string_member(step, "to") : NULL;
        const gchar *what = step != NULL
            ? yaml_mapping_get_string_member(step, "step") : NULL;
        RenameMove *move;

        /* A kind of step a later daemon has: this one cannot judge it. */
        if (old_path == NULL || new_path == NULL ||
            (g_strcmp0(what, "move") != 0 &&
             g_strcmp0(what, "transcript") != 0)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_PARSE,
                        "its step %u could not be read", i + 1);
            rename_job_release(job);
            return NULL;
        }

        move = g_new0(RenameMove, 1);
        move->from = g_strdup(old_path);
        move->to = g_strdup(new_path);
        move->transcript = strcmp(what, "transcript") == 0;
        move->old_room = g_strdup(yaml_mapping_get_string_member(step,
                                                                 "room"));
        move->new_room = g_strdup(yaml_mapping_get_string_member(step,
                                                                 "new_room"));
        g_ptr_array_add(job->moves, move);
    }

    return job;
}

/* ── On the store writer ─────────────────────────────────────────── */

/*
 * A transcript under its new name: every line's `room` and a `sender`
 * that was the agent, rewritten, the rest as it was.  Written whole and
 * renamed into place; the old file is removed only by the caller, once
 * every move has succeeded.
 */
static gboolean
rewrite_transcript(RenameMove *move, const gchar *agent_from,
                   const gchar *agent_to, GError **error)
{
    g_autofree gchar *contents = NULL;
    gsize length = 0;
    g_auto(GStrv) lines = NULL;
    g_autoptr(GString) out = g_string_new(NULL);
    guint i;

    if (!g_file_get_contents(move->from, &contents, &length, error))
        return FALSE;

    move->size = (goffset)length;

    lines = g_strsplit(contents, "\n", -1);

    for (i = 0; lines[i] != NULL; i++) {
        g_autoptr(JsonParser) parser = json_parser_new();
        JsonNode *root;
        JsonObject *object;

        if (lines[i][0] == '\0')
            continue;

        /* A line that is not ours to read is carried across as it is. */
        if (!json_parser_load_from_data(parser, lines[i], -1, NULL) ||
            (root = json_parser_get_root(parser)) == NULL ||
            !JSON_NODE_HOLDS_OBJECT(root) ||
            (object = json_node_get_object(root)) == NULL) {
            g_string_append(out, lines[i]);
            g_string_append_c(out, '\n');
            continue;
        }

        if (json_object_has_member(object, "room"))
            json_object_set_string_member(object, "room", move->new_room);

        if (g_strcmp0(json_object_has_member(object, "sender")
                          ? json_object_get_string_member(object, "sender")
                          : NULL,
                      agent_from) == 0)
            json_object_set_string_member(object, "sender", agent_to);

        {
            g_autofree gchar *line = json_to_string(root, FALSE);

            g_string_append(out, line);
            g_string_append_c(out, '\n');
        }
    }

    return g_file_set_contents_full(move->to, out->str, (gssize)out->len,
                                    G_FILE_SET_CONTENTS_CONSISTENT, 0600,
                                    error);
}

/* ── Its own container ───────────────────────────────────────────── */

/*
 * How long one podman call may take.  A commit copies every layer the
 * agent wrote, so it gets an hour; the rest are quick.
 */
#define RENAME_PODMAN_SECONDS        (120)
#define RENAME_PODMAN_COMMIT_SECONDS (3600)

/* A test's fake podman, used by the rename and by nothing else. */
static gchar *rename_podman = NULL;

void
clawt_daemon_rename_set_podman(const gchar *path)
{
    g_free(rename_podman);
    rename_podman = g_strdup(path);
}

/*
 * One podman call, through the same prefix the limits and the adoption
 * use (the machine's connection), bounded.  Answers whether it ran at
 * all; @status is its exit status.
 */
static gboolean
podman_call(RenameJob *job, const gchar *const *args, guint seconds,
            gint *status, gchar **output, gchar **errors, GError **error)
{
    g_autofree gchar *podman = NULL;
    g_auto(GStrv) prefix = NULL;
    g_autoptr(GPtrArray) argv = g_ptr_array_new();
    guint i;

    podman = rename_podman != NULL ? g_strdup(rename_podman)
                                   : clawt_container_limits_find_podman();

    if (podman == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                            "the podman command is not on PATH or in "
                            "/usr/bin (Fedora: podman), so the container "
                            "cannot be renamed");
        return FALSE;
    }

    prefix = clawt_container_limits_podman_prefix(podman, job->connection);

    for (i = 0; prefix[i] != NULL; i++)
        g_ptr_array_add(argv, prefix[i]);
    for (i = 0; args[i] != NULL; i++)
        g_ptr_array_add(argv, (gpointer)args[i]);
    g_ptr_array_add(argv, NULL);

    return clawt_run_argv_bounded((const gchar *const *)argv->pdata, seconds,
                                  status, output, errors, error);
}

/* A podman call that must exit 0, its own words as the error. */
static gboolean
podman_must(RenameJob *job, const gchar *const *args, guint seconds,
            GError **error)
{
    g_autofree gchar *errors = NULL;
    gint status = -1;

    if (!podman_call(job, args, seconds, &status, NULL, &errors, error))
        return FALSE;

    if (status == 0)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                "`podman %s %s` exited with status %d: %s", args[0],
                args[1] != NULL ? args[1] : "", status,
                (errors != NULL && *g_strstrip(errors) != '\0')
                ? errors : "it gave no reason");
    return FALSE;
}

/*
 * Whether a container called @name exists: TRUE or FALSE in @exists, or
 * an error when podman could not say.
 *
 * Asked as a listing filtered to the exact name, not `container exists`:
 * that answers 1 for "no such container" and also exits 1 when podman
 * itself fails (a HOME it cannot resolve did, measured), and a rename
 * that read the second as the first would move the files, leave the
 * container behind, and the next start would build a fresh one from the
 * base image -- everything the agent installed gone.  A listing exits 0
 * whether or not it found anything, so a failure is never a "no".
 */
static gboolean
container_exists(RenameJob *job, const gchar *name, gboolean *exists,
                 GError **error)
{
    g_autofree gchar *escaped = g_regex_escape_string(name, -1);
    g_autofree gchar *filter = g_strconcat("name=^", escaped, "$", NULL);
    const gchar *args[] = { "ps", "--all", "--filter", filter, "--format",
                            "{{.Names}}", NULL };
    g_autofree gchar *output = NULL;
    g_autofree gchar *errors = NULL;
    gint status = -1;

    if (!podman_call(job, args, RENAME_PODMAN_SECONDS, &status, &output,
                     &errors, error))
        return FALSE;

    if (status != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_PROVISION,
                    "podman could not say whether %s exists (status %d: %s)",
                    name, status,
                    (errors != NULL && *g_strstrip(errors) != '\0')
                    ? errors : "no reason");
        return FALSE;
    }

    *exists = output != NULL && g_strcmp0(g_strstrip(output), name) == 0;
    return TRUE;
}

/*
 * The agent's own container, kept across the rename.
 *
 * A container's mounts are fixed when it is made, and two of them are
 * the agent's id: its workspace's source and its exchange directory,
 * source and target both.  Under the new id the adoption at the next
 * start would find every one of them changed and recreate the container
 * from the configured image, and whatever the agent installed would be
 * gone.  So the old container is stopped and committed to an image the
 * new one is made from -- `localhost/clawtilla/<id>:renamed-<when>` --
 * and moved aside to `<name>.before-rename`, kept rather than removed: a
 * dot is never in an agent id, so nothing adopts it by mistake, and it
 * is there to go back to.  Bind mounts are not in a commit; they are the
 * workspace and the exchange, which move with the files.
 *
 * A container that was never made has nothing to keep: the next start
 * makes one, as it would have.
 */
static gboolean
container_stage(RenameJob *job)
{
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree gchar *stamp = g_date_time_format(now, "%Y%m%d%H%M%S");
    g_autofree gchar *repo = g_ascii_strdown(job->to, -1);
    gboolean exists = FALSE;

    if (job->container == NULL)
        return TRUE;

    if (!container_exists(job, job->container, &exists, &job->error))
        return FALSE;

    if (!exists)
        return TRUE;

    job->backup = g_strconcat(job->container, ".before-rename", NULL);

    if (!container_exists(job, job->backup, &exists, &job->error))
        return FALSE;

    if (exists) {
        g_set_error(&job->error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "%s is still there from an earlier rename; remove it "
                    "(podman rm %s) once you no longer need it",
                    job->backup, job->backup);
        return FALSE;
    }

    {
        const gchar *stop[] = { "stop", "--time", "10", job->container, NULL };

        if (!podman_must(job, stop, RENAME_PODMAN_SECONDS, &job->error))
            return FALSE;
    }

    job->snapshot = g_strdup_printf("localhost/clawtilla/%s:renamed-%s",
                                    repo, stamp);

    /* Before anything of podman's changes its name. */
    if (!record_write(job, &job->error)) {
        g_clear_pointer(&job->snapshot, g_free);
        return FALSE;
    }

    {
        const gchar *commit[] = { "commit", job->container, job->snapshot,
                                  NULL };

        if (!podman_must(job, commit, RENAME_PODMAN_COMMIT_SECONDS,
                         &job->error)) {
            g_clear_pointer(&job->snapshot, g_free);
            return FALSE;
        }
    }

    {
        const gchar *rename[] = { "rename", job->container, job->backup,
                                  NULL };

        if (!podman_must(job, rename, RENAME_PODMAN_SECONDS, &job->error)) {
            const gchar *rmi[] = { "rmi", job->snapshot, NULL };
            gint ignored = 0;

            podman_call(job, rmi, RENAME_PODMAN_SECONDS, &ignored, NULL,
                        NULL, NULL);
            g_clear_pointer(&job->snapshot, g_free);
            return FALSE;
        }
    }

    job->set_aside = TRUE;
    note_step("container");
    return TRUE;
}

/* The container back under its name, and the snapshot gone. */
static void
container_undo(RenameJob *job)
{
    const gchar *rename[] = { "rename", job->backup, job->container, NULL };
    const gchar *rmi[] = { "rmi", job->snapshot, NULL };
    g_autoptr(GError) error = NULL;
    gint ignored = 0;

    if (!job->set_aside)
        return;

    if (!podman_must(job, rename, RENAME_PODMAN_SECONDS, &error)) {
        g_warning("rename %s: could not give %s its name back (%s): %s",
                  job->from, job->backup, job->container, error->message);
        job->stuck = TRUE;
    }

    podman_call(job, rmi, RENAME_PODMAN_SECONDS, &ignored, NULL, NULL,
                NULL);
    job->set_aside = FALSE;
    g_clear_pointer(&job->snapshot, g_free);
}

/*
 * Undoes the moves already made, newest first.  On the store writer, and
 * only while the old transcripts are still there: rename_drop_old() is
 * after the last thing that can fail.
 */
static void
undo_moves(RenameJob *job)
{
    guint i;

    for (i = job->moves->len; i > 0; i--) {
        RenameMove *move = g_ptr_array_index(job->moves, i - 1);

        if (!move->done)
            continue;

        if (move->transcript) {
            /* The conversation is in the old file: drop the copy. */
            g_unlink(move->to);
        } else if (g_rename(move->to, move->from) != 0) {
            g_warning("rename %s: could not move %s back to %s: %s",
                      job->from, move->to, move->from, g_strerror(errno));
            job->stuck = TRUE;
        }

        move->done = FALSE;
    }
}

/*
 * Nothing already at any destination: a rename never merges into, or
 * replaces, something that is there.  Checked for all of them before the
 * first move, so a refusal changes nothing.
 */
static gboolean
destinations_free(RenameJob *job)
{
    guint i;

    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);

        if (g_file_test(move->to, G_FILE_TEST_EXISTS) ||
            g_file_test(move->to, G_FILE_TEST_IS_SYMLINK)) {
            g_set_error(&job->error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                        "%s already exists; move it aside first", move->to);
            return FALSE;
        }
    }

    return TRUE;
}

/* The container, before any file moves: a podman that refuses changes
 * nothing.  Waits on podman, on whichever thread it is called from. */
static void
rename_stage(RenameJob *job)
{
    if (destinations_free(job))
        container_stage(job);
}

/*
 * Every line said is in the file it was said in.  One that waits for room
 * on the disk is written there later, whatever it is called by then: the
 * copy would be without it and the old conversation would come back.
 */
static gboolean
transcripts_whole(RenameJob *job)
{
    guint i;

    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);

        if (!move->transcript || clawt_room_unwritten_settle(move->from))
            continue;

        g_set_error(&job->error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "there is no room to write the last lines of %s; free "
                    "some space and rename it then", move->from);
        return FALSE;
    }

    return TRUE;
}

/* The moves.  On the store writer; job->error is set when undone. */
static void
rename_move_files(RenameJob *job)
{
    guint i;

    /* Again: a commit may have taken minutes. */
    if (!destinations_free(job) || !transcripts_whole(job) ||
        !record_write(job, &job->error))
        return;

    /*
     * The thread that carries tokens lets go of the agent's own login
     * before the directory moves, or it would write the old one back.
     */
    if (job->daemon->login_sync != NULL)
        clawt_login_sync_unwatch(job->daemon->login_sync, job->from);

    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);

        if (move->transcript) {
            if (!rewrite_transcript(move, job->from, job->to, &job->error)) {
                undo_moves(job);
                return;
            }
        } else if (g_rename(move->from, move->to) != 0) {
            gint saved = errno;

            g_set_error(&job->error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "could not move %s to %s: %s%s", move->from,
                        move->to, g_strerror(saved),
                        saved == EXDEV ? " (they are on different file "
                                         "systems)" : "");
            undo_moves(job);
            return;
        }

        move->done = TRUE;
        note_step(move->transcript ? "transcript" : "move");
    }
}

/*
 * The old transcripts, once the rename stands.  Queued in the same
 * breath as the rooms get their new ids, so every line meant for an old
 * file is in it by now and the new one holds only the copy: a line that
 * came after the copy was made is carried by making it again.
 */
static void
rename_drop_old(RenameJob *job)
{
    g_autoptr(GError) index_error = NULL;
    guint i;

    note_step("followed");

    /*
     * What recall searches is keyed on the room too: left under the old
     * id the agent recalled nothing it had said before, and those rows
     * went with the next agent to be given that id and purged.
     */
    if (job->index != NULL &&
        !clawt_transcript_index_rename_agent(job->index, job->from, job->to,
                                             &index_error))
        g_warning("rename %s: recall keeps its conversations under the old "
                  "id: %s", job->from, index_error->message);

    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);
        g_autoptr(GError) error = NULL;
        GStatBuf info;

        if (!move->transcript)
            continue;

        /* Room ran out since: its last lines are still on their way here. */
        if (!clawt_room_unwritten_settle(move->from)) {
            g_warning("rename %s: %s was kept: there is no room to write its "
                      "last lines", job->from, move->from);
            continue;
        }

        if (g_stat(move->from, &info) != 0)
            continue;

        /*
         * One listed late was never checked against what is at its
         * destination, and nothing there is written over.
         */
        if (!move->done && g_file_test(move->to, G_FILE_TEST_EXISTS)) {
            g_warning("rename %s: %s was kept: %s already exists", job->from,
                      move->from, move->to);
            continue;
        }

        if ((goffset)info.st_size != move->size &&
            !rewrite_transcript(move, job->from, job->to, &error)) {
            g_warning("rename %s: %s was kept, with lines %s does not have: "
                      "%s", job->from, move->from, move->to, error->message);
            continue;
        }

        if (g_unlink(move->from) != 0 && errno != ENOENT)
            g_warning("rename %s: could not remove %s: %s", job->from,
                      move->from, g_strerror(errno));
    }
}

/* ── Back on the daemon's context ────────────────────────────────── */

/* Over, whichever way: whoever asked is answered. */
static void
rename_answer(RenameJob *job, JsonNode *reply)
{
    if (job->daemon->renaming != NULL)
        g_hash_table_remove(job->daemon->renaming, job->from);
    if (job->daemon->router != NULL)
        clawt_mailbox_router_set_renaming(job->daemon->router, job->from,
                                          FALSE);

    if (job->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&job->pending), reply);
    else if (!clawt_daemon_settle_reply(job->daemon, reply))
        job->reply = reply;
}

/* A stage on a thread of its own, @then back on the daemon's context. */
static void
stage_thread(GTask *task, gpointer source, gpointer data,
             GCancellable *cancellable)
{
    (void)source;
    (void)data;
    (void)cancellable;

    ((void (*)(RenameJob *))g_object_get_data(G_OBJECT(task), "stage"))(
        g_task_get_task_data(task));
    g_task_return_boolean(task, TRUE);
}

static void
on_stage_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    void (*then)(RenameJob *) = (void (*)(RenameJob *))user_data;

    (void)source;

    then(g_task_get_task_data(G_TASK(result)));
}

static void
stage_start(RenameJob *job, void (*stage)(RenameJob *),
            void (*then)(RenameJob *))
{
    g_autoptr(GTask) task = NULL;

    /* The daemon's context named: a task takes the ambient one. */
    g_main_context_push_thread_default(job->context);
    task = g_task_new(NULL, NULL, on_stage_done, (gpointer)then);
    g_main_context_pop_thread_default(job->context);

    g_object_set_data(G_OBJECT(task), "stage", (gpointer)stage);
    g_task_set_task_data(task, g_atomic_rc_box_acquire(job),
                         rename_job_release);
    g_task_run_in_thread(task, stage_thread);
}

/* The same; done here when the request cannot be answered later. */
static void
stage_run(RenameJob *job, void (*stage)(RenameJob *),
          void (*then)(RenameJob *))
{
    if (job->pending == NULL) {
        stage(job);
        then(job);
        return;
    }

    stage_start(job, stage, then);
}

/* A stage on the store writer, behind everything queued before it. */
typedef struct {
    RenameJob *job;
    void     (*stage)(RenameJob *job);
    void     (*then)(RenameJob *job);
} WriterStage;

static void
writer_stage_free(gpointer data)
{
    WriterStage *on = data;

    rename_job_release(on->job);
    g_free(on);
}

static gboolean
writer_stage_returned(gpointer data)
{
    WriterStage *on = data;

    on->then(on->job);
    return G_SOURCE_REMOVE;
}

static void
writer_stage_run(gpointer data)
{
    WriterStage *on = data;

    on->stage(on->job);
    clawt_store_writer_return(on->job->context, writer_stage_returned, on,
                              writer_stage_free);
}

static void
writer_run(RenameJob *job, void (*stage)(RenameJob *),
           void (*then)(RenameJob *))
{
    WriterStage *on;

    /* In-process there is nobody to serve meanwhile: done here. */
    if (job->pending == NULL) {
        clawt_store_writer_flush();
        stage(job);
        then(job);
        return;
    }

    on = g_new0(WriterStage, 1);
    on->job = g_atomic_rc_box_acquire(job);
    on->stage = stage;
    on->then = then;
    clawt_store_writer_push(writer_stage_run, on, NULL);
}

/* ── Undoing it ──────────────────────────────────────────────────── */

/* The files and the container are back: memory follows, and the answer. */
static void
rename_unwound(RenameJob *job)
{
    ClawtDaemon *self = job->daemon;

    g_hash_table_remove(self->renaming, job->from);
    record_forget(job);

    /*
     * The file has the old id, or whatever somebody wrote there; memory
     * had the new one.
     */
    if (job->config_renamed) {
        g_autoptr(GError) error = NULL;

        if (!clawt_daemon_reload(self, &error))
            g_warning("rename %s: reload after it was undone failed: %s",
                      job->from, error->message);
    }

    rename_answer(job, clawt_ipc_error_new(
        job->request, job->error != NULL ? job->error->code
                                         : CLAWT_ERROR_FAILED,
        job->error != NULL ? job->error->message : "the rename failed"));
}

static void
rename_unwind_container(RenameJob *job)
{
    if (!job->set_aside) {
        rename_unwound(job);
        return;
    }

    stage_run(job, container_undo, rename_unwound);
}

/* Undone, newest first; job->error says why. */
static void
rename_unwind(RenameJob *job)
{
    writer_run(job, undo_moves, rename_unwind_container);
}

/* ── Going through with it ───────────────────────────────────────── */

/*
 * Tells the repositories.  A thread's: it runs git, and git may wait on
 * the disk.  The agent works in the checkout whatever comes of it; what
 * is lost is the record that keeps `git worktree prune` off it.
 */
static void
rename_checkouts(RenameJob *job)
{
    guint i;

    for (i = 0; job->checkouts != NULL && i < job->checkouts->len; i++) {
        RenameCheckout *checkout = g_ptr_array_index(job->checkouts, i);
        g_autoptr(GError) error = NULL;

        /* a task's record outlives its checkout */
        if (g_file_test(checkout->to, G_FILE_TEST_IS_DIR) &&
            !clawt_task_checkout_moved(checkout->repository, checkout->from,
                                       checkout->to, &error))
            g_warning("rename %s: %s was not told its worktree is now %s: "
                      "%s", job->from, checkout->repository, checkout->to,
                      error->message);
    }
}

/* What is in its own mailbox: what it was sent, and could not take. */
static void
rename_own_mailbox(ClawtMailbox *mailbox, gboolean ok, const gchar *reason,
                   gpointer data)
{
    const gchar *const *names = data;
    g_autoptr(GError) error = NULL;

    (void)reason;

    if (ok && !clawt_mailbox_rename_agent(mailbox, names[0], names[1],
                                          &error))
        g_warning("rename %s: its own mailbox keeps the old id: %s",
                  names[0], error->message);
}

static void
names_free(gpointer data, GClosure *closure)
{
    (void)closure;
    g_strfreev(data);
}

/* Everything has followed: the fleet is read again, and the answer. */
static void
rename_finish(RenameJob *job)
{
    ClawtDaemon *self = job->daemon;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;
    guint references = job->references;
    guint rooms = job->rooms;
    guint tasks = job->tasks;
    guint waits = job->waits;

    /* Renders for both ids are wanted again: the reload makes them. */
    g_hash_table_remove(self->renaming, job->from);
    record_forget(job);

    /*
     * The reload drops the old id -- agent.removed, its notices dismissed
     * -- and builds the agent under the new one from the moved files.
     */
    if (!(clawt_config_has_unapplied_saves(self->config)
              ? clawt_daemon_reload(self, &error)
              : clawt_daemon_reload_from_saved(self, &error))) {
        rename_answer(job, clawt_ipc_error_new(
            job->request, error != NULL ? error->code : CLAWT_ERROR_FAILED,
            error != NULL ? error->message
                          : "the reload after the rename failed"));
        return;
    }

    /*
     * Its own mailbox moved with the files and is opened by the reload,
     * on the writer.  Nothing in it waits to be delivered, so a moment
     * later is soon enough.
     */
    {
        ClawtAgent *agent = clawt_agent_manager_get(self->agents, job->to);
        ClawtMailbox *mailbox = agent != NULL
            ? clawt_agent_get_mailbox(agent) : NULL;
        const gchar *names[] = { job->from, job->to, NULL };

        if (mailbox != NULL && clawt_mailbox_is_loading(mailbox))
            g_signal_connect_data(mailbox, "opened",
                                  G_CALLBACK(rename_own_mailbox),
                                  g_strdupv((gchar **)names), names_free, 0);
        else if (mailbox != NULL)
            rename_own_mailbox(mailbox, TRUE, NULL, names);
    }

    clawt_event_bus_emit(self->bus, "agent.created", job->to);

    g_message("rename: %s is now %s (%u reference%s, %u room%s, %u task%s, "
              "%u wait%s)",
              job->from, job->to, references, references == 1 ? "" : "s",
              rooms, rooms == 1 ? "" : "s", tasks, tasks == 1 ? "" : "s",
              waits, waits == 1 ? "" : "s");

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "from");
    json_builder_add_string_value(builder, job->from);
    json_builder_set_member_name(builder, "to");
    json_builder_add_string_value(builder, job->to);
    json_builder_set_member_name(builder, "workspace");
    json_builder_add_string_value(builder, job->workspace);
    json_builder_set_member_name(builder, "references");
    json_builder_add_int_value(builder, references);
    json_builder_set_member_name(builder, "rooms");
    json_builder_add_int_value(builder, rooms);
    json_builder_set_member_name(builder, "tasks");
    json_builder_add_int_value(builder, tasks);
    json_builder_set_member_name(builder, "waits");
    json_builder_add_int_value(builder, waits);

    if (job->snapshot != NULL) {
        json_builder_set_member_name(builder, "image");
        json_builder_add_string_value(builder, job->snapshot);
        json_builder_set_member_name(builder, "set_aside");
        json_builder_add_string_value(builder, job->backup);
    }

    json_builder_end_object(builder);

    rename_answer(job, clawt_ipc_response_new(
        job->request, json_builder_get_root(builder)));
}

static void
rename_dropped(RenameJob *job)
{
    if (job->checkouts == NULL) {
        rename_finish(job);
        return;
    }

    stage_run(job, rename_checkouts, rename_finish);
}

/* Whether @room_id's transcript is one of the moves already. */
static gboolean
has_transcript(RenameJob *job, const gchar *room_id)
{
    guint i;

    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);

        if (g_strcmp0(move->old_room, room_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * The transcripts of the rooms whose id carries the agent.  Listed when
 * the files move and not when the rename was asked for: a commit takes
 * minutes, and a conversation may have begun meanwhile.
 *
 * @late: again once the save has landed, for a room that began -- or
 * whose first line was still queued -- while the files moved.  Its file
 * may not be there yet, so it is not looked for: rename_drop_old() runs
 * behind that line, and makes the copy.
 */
static void
add_transcripts(RenameJob *job, gboolean late)
{
    ClawtDaemon *self = job->daemon;
    g_autoptr(GPtrArray) rooms = NULL;
    guint i;

    rooms = self->rooms != NULL ? clawt_room_manager_list(self->rooms) : NULL;

    for (i = 0; rooms != NULL && i < rooms->len; i++) {
        const gchar *room_id = clawt_room_get_id(g_ptr_array_index(rooms, i));
        g_autofree gchar *renamed = clawt_room_id_rename_agent(
            room_id, job->from, job->to);
        g_autofree gchar *old_path = NULL;
        g_autofree gchar *new_path = NULL;

        if (renamed == NULL || (late && has_transcript(job, room_id)))
            continue;

        old_path = clawt_room_manager_get_transcript_path(self->rooms,
                                                          room_id);
        new_path = clawt_room_manager_get_transcript_path(self->rooms,
                                                          renamed);

        if (old_path != NULL && new_path != NULL &&
            (late || g_file_test(old_path, G_FILE_TEST_EXISTS)))
            add_move(job, old_path, new_path, room_id, renamed);
    }
}

/*
 * A peer with a turn open in a room whose id carries the agent, or %NULL.
 * The turn answers in the room it was asked in, and after the rename
 * there is none by that id: the answer was recorded nowhere and the
 * asker never had it (VENTURE #1020).  A stopped peer has none running --
 * what a restart cut goes back to its mailbox, which is renamed.
 */
static gchar *
busy_peer(ClawtDaemon *self, const gchar *id)
{
    GPtrArray *agents = clawt_agent_manager_list(self->agents);
    guint i;

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgent *peer = g_ptr_array_index(agents, i);
        ClawtMailbox *mailbox = clawt_agent_get_mailbox(peer);
        ClawtLink *link = clawt_agent_get_link(peer);
        g_autoptr(GPtrArray) turns = NULL;
        guint j;

        if (mailbox == NULL || link == NULL || !clawt_link_is_open(link) ||
            g_strcmp0(clawt_agent_get_id(peer), id) == 0)
            continue;

        turns = clawt_mailbox_turn_list_open(mailbox);

        for (j = 0; turns != NULL && j < turns->len; j++) {
            ClawtTurnRecord *turn = g_ptr_array_index(turns, j);

            if (clawt_room_id_is_of_agent(turn->room, id))
                return g_strdup(clawt_agent_get_id(peer));
        }
    }

    return NULL;
}

/*
 * The worktrees below the old workspace, before the tasks forget it.  With
 * one an earlier daemon began they may have already: then they are below
 * the new one, and git is told again, which changes nothing it knows.
 */
static void
list_checkouts(RenameJob *job)
{
    g_autoptr(GPtrArray) tasks = NULL;
    guint i;

    if (job->old_workspace == NULL || job->daemon->tasks == NULL)
        return;

    tasks = clawt_task_manager_list(job->daemon->tasks, NULL, TRUE);

    for (i = 0; tasks != NULL && i < tasks->len; i++) {
        ClawtTask *task = g_ptr_array_index(tasks, i);
        const gchar *path = clawt_task_get_checkout_path(task);
        g_autofree gchar *under = g_strconcat(job->old_workspace, "/", NULL);
        g_autofree gchar *moved = g_strconcat(job->workspace, "/", NULL);
        const gchar *rest = NULL;
        RenameCheckout *checkout;

        if (path != NULL && g_str_has_prefix(path, under))
            rest = path + strlen(under);
        else if (path != NULL && job->forward &&
                 g_str_has_prefix(path, moved))
            rest = path + strlen(moved);

        if (clawt_task_get_checkout_mode(task) != CLAWT_CHECKOUT_WORKTREE ||
            rest == NULL ||
            clawt_task_get_checkout_repo(task) == NULL)
            continue;

        checkout = g_new0(RenameCheckout, 1);
        checkout->repository = g_strdup(clawt_task_get_checkout_repo(task));
        checkout->from = g_build_filename(job->old_workspace, rest, NULL);
        checkout->to = g_build_filename(job->workspace, rest, NULL);

        if (job->checkouts == NULL)
            job->checkouts = g_ptr_array_new_with_free_func(
                rename_checkout_free);
        g_ptr_array_add(job->checkouts, checkout);
    }
}

/*
 * Every other store that names the agent.  One that is missed here keeps
 * a record for an agent there is no more, and says nothing: a store added
 * to the daemon that holds an agent's id, or a room's, belongs here, and
 * in the test that renames an agent known to all of them.
 *
 * Left alone on purpose, because they say what happened and not what is:
 * the event log, the usage ledger, provenance and the audit logs.
 */
static void
rename_in_stores(RenameJob *job)
{
    ClawtDaemon *self = job->daemon;
    GPtrArray *agents = clawt_agent_manager_list(self->agents);
    guint i;

    /*
     * What a peer has not taken yet: a question from this agent is
     * answered in the room the two share.  Its own is done once the
     * reload has opened it (rename_finish()).
     */
    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgent *peer = g_ptr_array_index(agents, i);
        ClawtMailbox *mailbox = clawt_agent_get_mailbox(peer);
        g_autoptr(GError) error = NULL;

        if (mailbox == NULL ||
            g_strcmp0(clawt_agent_get_id(peer), job->from) == 0)
            continue;

        if (!clawt_mailbox_rename_agent(mailbox, job->from, job->to, &error))
            g_warning("rename %s: the mailbox of %s keeps the old id: %s",
                      job->from, clawt_agent_get_id(peer), error->message);
    }

    if (self->incidents != NULL)
        clawt_incident_desk_rename_agent(self->incidents, job->from, job->to);

    if (self->reads != NULL)
        clawt_read_store_rename_agent(self->reads, job->from, job->to);

    if (self->inbox_store != NULL) {
        g_autoptr(GError) error = NULL;

        if (!clawt_inbox_store_rename_agent(self->inbox_store, job->from,
                                            job->to, &error))
            g_warning("rename %s: its inboxes keep the old id: %s",
                      job->from, error->message);
    }

    if (self->skill_proposals != NULL)
        clawt_skill_proposals_rename_agent(self->skill_proposals, job->from,
                                           job->to);

    if (self->revisions != NULL)
        clawt_revisions_rename_agent_later(self->revisions, job->from,
                                           job->to);

    clawt_daemon_notices_rename_agent(self, job->from, job->to);
    clawt_daemon_grok_rename_agent(self, job->from, job->to);
    clawt_daemon_media_rename_agent(self, job->from, job->to);
    clawt_daemon_federation_rename_agent(self, job->from, job->to);
    clawt_daemon_ephemeral_rename_parent(self, job->from, job->to);

    /* The file it is in moved; the next render reads it there. */
    clawt_daemon_forget_agent_token(self, job->from);
}

/*
 * The rooms, the tasks and every other store.  Asked again of a store that
 * has followed already it finds nothing under the old id, which is how the
 * next daemon can finish what this one began.
 */
static void
rename_follow(RenameJob *job)
{
    ClawtDaemon *self = job->daemon;
    g_autoptr(GError) error = NULL;

    if (self->rooms != NULL)
        job->rooms = clawt_room_manager_rename_agent(self->rooms, job->from,
                                                     job->to);

    list_checkouts(job);

    if (self->tasks != NULL)
        job->tasks = clawt_task_manager_rename_agent_moved(
            self->tasks, job->from, job->to, job->old_workspace,
            job->old_workspace != NULL ? job->workspace : NULL);

    /*
     * Its waits too: left under the old id they were dropped at their
     * next look as an agent that no longer exists, and the agent was
     * never told (VENTURE #785).
     */
    if (self->waits != NULL)
        job->waits = clawt_wait_manager_rename_agent(self->waits, job->from,
                                                     job->to);

    /*
     * And its handoffs, on either side.  One it had been given, or had
     * asked for in a turn that never settled, still named an agent that
     * no longer exists -- and one whose task had just moved to the new id
     * no longer matched its owner -- so it was dropped when it came up to
     * run (VENTURE #1014).
     */
    if (self->handoffs != NULL &&
        clawt_handoff_store_rename_agent(self->handoffs, job->from, job->to,
                                         &error) < 0) {
        g_warning("rename %s: its handoffs keep the old id: %s",
                  job->from, error->message);
        g_clear_error(&error);
    }

    /* Its questions, or one still open names an agent there is no more. */
    if (self->decisions != NULL &&
        clawt_decision_store_rename_agent(self->decisions, job->from, job->to,
                                          &error) < 0) {
        g_warning("rename %s: its decisions keep the old id: %s",
                  job->from, error->message);
        g_clear_error(&error);
    }

    if (self->sessions != NULL &&
        !clawt_session_store_rename_agent(self->sessions, job->from, job->to,
                                          &error)) {
        g_warning("rename %s: its named sessions keep the old id: %s",
                  job->from, error->message);
        g_clear_error(&error);
    }

    /*
     * A hold is a person's no, and it names the agent: under the old id
     * it held nobody, and the renamed agent came up at the next start
     * (VENTURE #1001).
     */
    if (self->hold != NULL &&
        clawt_hold_rename_agent(self->hold, job->from, job->to) &&
        !clawt_hold_save(self->hold, &error)) {
        g_warning("rename %s: its hold was not saved under the new id: %s",
                  job->from, error->message);
        g_clear_error(&error);
    }

    /* Asleep until a message comes, as it was. */
    if (self->idle_stopped != NULL &&
        g_hash_table_remove(self->idle_stopped, job->from))
        g_hash_table_add(self->idle_stopped, g_strdup(job->to));

    rename_in_stores(job);
}

/* The save has landed, or was refused: the rest follows, or is undone. */
static void
rename_settled(ClawtDaemon *self, const GError *refused, gpointer data)
{
    RenameJob *job = data;

    if (refused != NULL) {
        job->error = g_error_copy(refused);
        rename_unwind(job);
        return;
    }

    add_transcripts(job, TRUE);
    if (self->transcripts != NULL)
        job->index = g_object_ref(self->transcripts);

    rename_follow(job);

    /*
     * Queued behind every line for the old files and, the rooms having
     * just been renamed, before any for the new.  The reload waits for
     * it: it makes a room of every transcript it finds, and an old one
     * still there brought the old conversation back.
     */
    writer_run(job, rename_drop_old, rename_dropped);
}

/* The files are under the new id: the configuration, and its save. */
static void
rename_moved(RenameJob *job)
{
    ClawtDaemon *self = job->daemon;
    ClawtDaemonSaving *saving;
    g_autoptr(GError) error = NULL;

    if (job->error != NULL) {
        rename_unwind(job);
        return;
    }

    /*
     * Asked again: what the router holds back is only what comes out of a
     * mailbox, and a commit takes minutes.
     */
    {
        g_autofree gchar *peer = busy_peer(self, job->from);

        if (peer != NULL) {
            g_set_error(&job->error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                        "%s began a turn in its conversation with %s "
                        "meanwhile; rename it once that has ended", peer,
                        job->from);
            rename_unwind(job);
            return;
        }
    }

    /*
     * The configuration was checked before they moved, so this refusing
     * means something changed it in between.
     */
    if (!clawt_config_rename_agent(self->config, job->from, job->to,
                                   &job->references, &job->error)) {
        rename_unwind(job);
        return;
    }
    job->config_renamed = TRUE;

    /*
     * The container the agent had is the image its next one is made
     * from (container_stage()).  Its name, when the configuration set
     * one, is kept: the old container no longer holds it.
     */
    if (job->snapshot != NULL)
        clawt_agent_config_set_string(clawt_config_get_agent(self->config,
                                                             job->to),
                                      "computer.container.image",
                                      job->snapshot);

    saving = clawt_daemon_saving_begin(self);

    if (!clawt_config_save(self->config, &error)) {
        clawt_daemon_saving_end(self, saving, NULL, NULL, NULL);
        job->error = g_steal_pointer(&error);
        rename_unwind(job);
        return;
    }

    clawt_daemon_saving_end(self, saving, rename_settled,
                            g_atomic_rc_box_acquire(job),
                            rename_job_release);
}

static void
rename_staged(RenameJob *job)
{
    if (job->error != NULL) {
        rename_unwind(job);
        return;
    }

    add_transcripts(job, FALSE);
    writer_run(job, rename_move_files, rename_moved);
}

/*
 * Every render queued before the rename has landed -- a write of the
 * agent's files to its old workspace -- so the move can go: no render
 * is queued for it from here on (clawt_daemon_render_enqueue() skips an
 * agent being renamed).
 */
static void
rename_after_renders(ClawtDaemon *self, gpointer data)
{
    (void)self;

    stage_run(data, rename_stage, rename_staged);
}

/* ── One an earlier daemon did not finish ────────────────────────── */

/* The temporary files of a write of @path that was cut short. */
static void
sweep_temporaries(const gchar *path)
{
    g_autofree gchar *parent = g_path_get_dirname(path);
    g_autofree gchar *name = g_path_get_basename(path);
    g_autoptr(GDir) dir = g_dir_open(parent, 0, NULL);
    gsize length = strlen(name);
    const gchar *entry;

    /* g_file_set_contents()'s: the name, a dot and six letters */
    while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *stray = NULL;

        if (strncmp(entry, name, length) != 0 || entry[length] != '.' ||
            strlen(entry) != length + 7 || strchr(entry + length + 1, '.'))
            continue;

        stray = g_build_filename(parent, entry, NULL);
        g_unlink(stray);
    }
}

/* Whether anything at all is at @path, a link to nowhere included. */
static gboolean
is_there(const gchar *path)
{
    GStatBuf info;

    return g_lstat(path, &info) == 0;
}

/* The save never landed: what moved goes back, the newest first. */
static void
resume_undo(RenameJob *job)
{
    guint i;

    for (i = job->moves->len; i > 0; i--) {
        RenameMove *move = g_ptr_array_index(job->moves, i - 1);

        if (move->transcript) {
            sweep_temporaries(move->to);

            /* A copy, and only while there is what it is a copy of. */
            if (is_there(move->from))
                g_unlink(move->to);
            continue;
        }

        if (!is_there(move->to))
            continue;

        if (is_there(move->from)) {
            g_warning("rename %s: both %s and %s are there, so neither was "
                      "moved; put the right one at %s", job->from,
                      move->from, move->to, move->from);
            job->stuck = TRUE;
        } else if (g_rename(move->to, move->from) != 0) {
            g_warning("rename %s: could not move %s back to %s: %s",
                      job->from, move->to, move->from, g_strerror(errno));
            job->stuck = TRUE;
        }
    }
}

/* Whether the copy at @path is one the record says was being made. */
static RenameMove *
move_to(RenameJob *job, const gchar *path)
{
    guint i;

    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);

        if (move->transcript && g_strcmp0(move->to, path) == 0)
            return move;
    }

    return NULL;
}

/*
 * The save landed, so every file had moved; what is left is the old
 * transcripts, whose rooms would come back.  Found by looking rather than
 * by the record: a conversation begun while the files moved is not in it.
 *
 * One still there holds everything said -- nothing is written to the new
 * file before the old one is gone (rename_drop_old()) -- so the copy is
 * made again and never merged.
 */
static void
resume_files(RenameJob *job)
{
    g_autofree gchar *where = g_build_filename(job->daemon->state_dir,
                                               "transcripts", NULL);
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GDir) dir = NULL;
    const gchar *entry;
    guint i;

    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);

        if (move->transcript) {
            sweep_temporaries(move->to);
        } else if (!is_there(move->to) && is_there(move->from) &&
                   g_rename(move->from, move->to) != 0) {
            g_warning("rename %s: could not move %s to %s: %s", job->from,
                      move->from, move->to, g_strerror(errno));
            job->stuck = TRUE;
        }
    }

    dir = g_dir_open(where, 0, NULL);
    while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL)
        if (g_str_has_suffix(entry, ".ndjson"))
            g_ptr_array_add(names, g_strdup(entry));

    for (i = 0; i < names->len; i++) {
        const gchar *name = g_ptr_array_index(names, i);
        g_autofree gchar *room = g_strndup(name, strlen(name) -
                                                     strlen(".ndjson"));
        g_autofree gchar *renamed = clawt_room_id_rename_agent(
            room, job->from, job->to);
        g_autofree gchar *new_name = NULL;
        g_autoptr(GError) error = NULL;
        RenameMove move = { 0 };

        if (renamed == NULL)
            continue;

        new_name = g_strconcat(renamed, ".ndjson", NULL);
        move.from = g_build_filename(where, name, NULL);
        move.to = g_build_filename(where, new_name, NULL);
        move.new_room = renamed;

        if (is_there(move.to) && move_to(job, move.to) == NULL)
            g_warning("rename %s: %s was kept: %s already exists",
                      job->from, move.from, move.to);
        else if (!rewrite_transcript(&move, job->from, job->to, &error))
            g_warning("rename %s: %s was kept: %s", job->from, move.from,
                      error->message);
        else
            g_unlink(move.from);

        g_free(move.from);
        g_free(move.to);
    }
}

void
clawt_daemon_renames_resume_files(ClawtDaemon *self)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GDir) dir = NULL;
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    const gchar *name;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    path = g_build_filename(self->state_dir, "renames", NULL);
    dir = g_dir_open(path, 0, NULL);

    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *id = NULL;

        /* the temporary file of a write cut short */
        if (!g_str_has_suffix(name, RECORD_SUFFIX))
            continue;

        id = g_strndup(name, strlen(name) - strlen(RECORD_SUFFIX));
        if (clawt_is_valid_id(id))
            g_ptr_array_add(ids, g_steal_pointer(&id));
    }

    for (i = 0; i < ids->len; i++) {
        const gchar *from = g_ptr_array_index(ids, i);
        g_autofree gchar *record = record_path(self, from);
        g_autoptr(GError) error = NULL;
        RenameJob *job = record_read(self, from, &error);
        gboolean has_old;
        gboolean has_new;

        if (job == NULL) {
            g_warning("%s: %s; nothing was moved", record, error->message);
            continue;
        }

        has_old = clawt_config_get_agent(self->config, job->from) != NULL;
        has_new = clawt_config_get_agent(self->config, job->to) != NULL;

        /* The file was edited since: whose the directories are is not ours
         * to say. */
        if (has_old == has_new) {
            g_warning("%s: renaming %s to %s was cut short, and the "
                      "configuration has %s of them now; nothing was moved. "
                      "Delete the record once their files are as they "
                      "should be", record, job->from, job->to,
                      has_old ? "both" : "neither");
            rename_job_release(job);
            continue;
        }

        job->forward = has_new;
        if (has_new) {
            g_message("renaming %s to %s was cut short after it was saved: "
                      "finishing it now", job->from, job->to);
            resume_files(job);
        } else {
            g_message("renaming %s to %s was cut short: undoing it now",
                      job->from, job->to);
            resume_undo(job);
        }

        if (self->renames_unfinished == NULL)
            self->renames_unfinished = g_ptr_array_new_with_free_func(
                rename_job_release);
        g_ptr_array_add(self->renames_unfinished, job);
    }
}

/*
 * Its container back under its name.  Which of the three podman steps was
 * the last taken is podman's to say: with the container under its own name
 * there is only the copy to remove, if it was made at all.
 */
static void
resume_container(RenameJob *job)
{
    gboolean aside = FALSE;
    gboolean there = FALSE;
    g_autoptr(GError) error = NULL;

    if (!container_exists(job, job->backup, &aside, &error) ||
        !container_exists(job, job->container, &there, &error)) {
        g_warning("rename %s: its container may still be called %s: %s. The "
                  "next daemon start asks again", job->from, job->backup,
                  error->message);
        job->stuck = TRUE;
        return;
    }

    if (aside && there) {
        g_warning("rename %s: both %s and %s are there, so neither was "
                  "renamed; the first has what the agent installed",
                  job->from, job->backup, job->container);
        return;
    }

    job->set_aside = aside;
    if (aside) {
        container_undo(job);
    } else if (!there) {
        /* The copy may be all there is of it. */
        g_warning("rename %s: neither %s nor %s is there any more; what it "
                  "had installed is in %s, if that was made", job->from,
                  job->container, job->backup, job->snapshot);
    } else {
        const gchar *rmi[] = { "rmi", job->snapshot, NULL };
        gint ignored = 0;

        podman_call(job, rmi, RENAME_PODMAN_SECONDS, &ignored, NULL, NULL,
                    NULL);
    }
}

/* Nobody waits for an answer: what follows is only the record. */
static void
resume_container_done(RenameJob *job)
{
    ClawtDaemon *self = job->daemon;

    self->machines_down--;
    clawt_daemon_machine_release(self, job->from);
    record_forget(job);
    clawt_daemon_start_the_waiting(self);
}

static void
resume_container_run(gpointer data)
{
    stage_start(data, resume_container, resume_container_done);
    rename_job_release(data);
}

static void
resume_checkouts_done(RenameJob *job)
{
    record_forget(job);
}

void
clawt_daemon_renames_resume_stores(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) jobs = NULL;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    jobs = g_steal_pointer(&self->renames_unfinished);

    for (i = 0; jobs != NULL && i < jobs->len; i++) {
        RenameJob *job = g_ptr_array_index(jobs, i);
        g_autoptr(GError) error = NULL;

        if (!job->forward) {
            if (job->container == NULL || job->backup == NULL ||
                job->snapshot == NULL) {
                record_forget(job);
                continue;
            }

            /*
             * The machine is held until podman has answered, on a thread:
             * the agent started meanwhile would get a new container, made
             * from the image, under the name this one is to have back.
             */
            self->machines_down++;
            clawt_daemon_machine_queue(self, job->from, CLAWT_MACHINE_STOP,
                                       resume_container_run,
                                       g_atomic_rc_box_acquire(job));
            continue;
        }

        rename_follow(job);

        if (self->transcripts != NULL &&
            !clawt_transcript_index_rename_agent(self->transcripts,
                                                 job->from, job->to, &error))
            g_warning("rename %s: recall keeps its conversations under the "
                      "old id: %s", job->from, error->message);

        if (job->checkouts != NULL)
            stage_start(job, rename_checkouts, resume_checkouts_done);
        else
            record_forget(job);
    }

    /* Held back by clawt_daemon_handoff_setup() until they had the id. */
    if (jobs != NULL)
        clawt_daemon_handoff_pump(self);
}

/* ── The request ─────────────────────────────────────────────────── */

/*
 * Why @agent cannot be renamed as it stands, or %NULL.  Each reason names
 * what would change it.
 */
static gchar *
rename_refusal(ClawtDaemon *self, ClawtAgent *agent, ClawtAgentConfig *config)
{
    const gchar *id = clawt_agent_get_id(agent);
    ClawtAgentState state = clawt_agent_get_state(agent);
    ClawtMailbox *mailbox = clawt_agent_get_mailbox(agent);
    ClawtComputerType type;
    const gchar *use;
    g_autofree gchar *peer = NULL;

    /*
     * Not one that can be stopped: its configuration was not understood.
     * Under a reserved id -- a fleet edited by hand may have an agent
     * called `user` -- its rooms cannot be told from the operator's.
     */
    if (state == CLAWT_AGENT_STATE_SHADOW)
        return g_strdup_printf(
            "%s is not running because of its configuration (%s); put that "
            "right first%s", id,
            clawt_agent_get_status_detail(agent) != NULL
                ? clawt_agent_get_status_detail(agent) : "see its status",
            clawt_agent_id_is_reserved(id)
                ? " -- by editing its id in the file: under this one its "
                  "conversations cannot be told from others'" : "");

    if (state != CLAWT_AGENT_STATE_STOPPED && state != CLAWT_AGENT_STATE_ERROR)
        return g_strdup_printf("%s is %s; stop it first "
                               "(clawtilla agent stop %s)", id,
                               clawt_enum_to_nick(CLAWT_TYPE_AGENT_STATE,
                                                  state), id);

    if (clawt_agent_config_is_scratch(config) ||
        clawt_agent_config_is_ephemeral(config) ||
        clawt_agent_config_get_rehearsal_id(config) != NULL)
        return g_strdup_printf("%s is not written in the configuration "
                               "file (a helper, scratch or rehearsal "
                               "agent), so it has no id to change", id);

    /*
     * A delivery waiting in the mailbox names the agent and its rooms by
     * the old id, and would land in a room that no longer exists.
     */
    if (mailbox != NULL && (clawt_mailbox_depth(mailbox) > 0 ||
                            clawt_mailbox_turn_count_open(mailbox) > 0))
        return g_strdup_printf("%s still has work waiting in its mailbox; "
                               "start it so the work lands, and stop it "
                               "again once it is done", id);

    /* Not known to be empty until it is open. */
    if (mailbox != NULL && clawt_mailbox_is_loading(mailbox))
        return g_strdup_printf("%s's mailbox is still being opened; try "
                               "again in a moment", id);

    peer = busy_peer(self, id);
    if (peer != NULL)
        return g_strdup_printf("%s is still answering in its conversation "
                               "with %s, and the answer would have nowhere "
                               "to go; rename %s once that turn has ended",
                               peer, id, id);

    if (self->browsers != NULL) {
        g_autofree gchar *key = clawt_browser_manager_session_key(
            CLAWT_BROWSER_OWN, id, NULL);
        g_autoptr(ClawtBrowser) browser = clawt_browser_manager_lookup(
            self->browsers, key);

        if (browser != NULL && clawt_browser_is_running(browser))
            return g_strdup_printf("%s's browser is still closing; try "
                                   "again in a moment", id);
    }

    /*
     * A box or a VM of its own is built around the old id: its name, the
     * paths it binds and, for a VM, the disk the domain names.  Moving
     * the files under it would leave a machine that will not start, so
     * it is refused rather than half moved.  A container is kept across
     * the rename (container_stage()).
     */
    type = (ClawtComputerType)clawt_agent_config_get_enum(config,
                                                          "computer.type");
    use = clawt_agent_config_get_string(config, "computer.use");

    if (clawt_computer_type_has_machine(type) &&
        type != CLAWT_COMPUTER_CONTAINER && (use == NULL || *use == '\0'))
        return g_strdup_printf(
            "%s has a %s of its own, built for this id (its name, its "
            "mounts and its disk), so renaming would leave a machine that "
            "does not start; an agent on the host, in a container of its "
            "own, on a shared computer (computer.use) or with none can be "
            "renamed",
            id, clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_TYPE, type));

    if (self->renaming != NULL && g_hash_table_contains(self->renaming, id))
        return g_strdup_printf("%s is already being renamed", id);

    /* It would finish as a machine under the old id. */
    if (!clawt_daemon_computer_check_not_rebuilding(self, id, NULL))
        return g_strdup_printf("%s's computer is being rebuilt; rename it "
                               "once that has finished", id);

    return NULL;
}

JsonNode *
clawt_daemon_agent_rename(ClawtDaemon *self, JsonNode *request,
                          JsonObject *payload)
{
    const gchar *from = clawt_ipc_payload_string(payload, "from");
    const gchar *to = clawt_ipc_payload_string(payload, "to");
    g_autofree gchar *refusal = NULL;
    g_autofree gchar *agents_root = NULL;
    g_autofree gchar *old_workspace = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *chosen;
    ClawtAgentConfig *config;
    ClawtAgent *agent;
    RenameJob *job;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    if (from == NULL || to == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "from and to are both required");

    agent = clawt_agent_manager_get(self->agents, from);
    config = clawt_config_get_agent(self->config, from);

    if (agent == NULL || config == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "there is no agent by that id");

    if (g_strcmp0(from, to) == 0)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "that is already its id");

    /*
     * What a new agent is held to (VENTURE #1019): an agent renamed to
     * `user` or `clawtilla` saved, and at the next start was a shadow whose
     * messages would have been the operator's.
     */
    if (!clawt_config_check_new_agent_id(self->config, to, &error))
        return clawt_ipc_error_new(request, error->code, error->message);

    if (clawt_agent_manager_get(self->agents, to) != NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_ALREADY_EXISTS,
                                   "there is already an agent with the new "
                                   "id");

    if (self->rooms != NULL && clawt_room_manager_get(self->rooms, to) != NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_ALREADY_EXISTS,
                                   "there is already a room with the new id");

    refusal = rename_refusal(self, agent, config);

    if (refusal != NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE, refusal);

    if (clawt_daemon_agent_unsettled(self, from, &error) ||
        clawt_daemon_id_refusal(self, to, &error))
        return clawt_ipc_error_new(request, error->code, error->message);

    job = g_atomic_rc_box_new0(RenameJob);
    job->from = g_strdup(from);
    job->to = g_strdup(to);
    job->moves = g_ptr_array_new_with_free_func(rename_move_free);

    /* Its state: sessions, its rendered config, its link token. */
    agents_root = g_build_filename(self->state_dir, "agents", NULL);
    {
        g_autofree gchar *old_state = g_build_filename(agents_root, from, NULL);
        g_autofree gchar *new_state = g_build_filename(agents_root, to, NULL);

        if (g_file_test(old_state, G_FILE_TEST_IS_DIR))
            add_move(job, old_state, new_state, NULL, NULL);
    }

    /* Its own copy of its CLI's login, transcripts and all. */
    {
        g_autofree gchar *old_login = clawt_login_private_root(self->config,
                                                               from);
        g_autofree gchar *new_login = clawt_login_private_root(self->config,
                                                               to);

        if (g_file_test(old_login, G_FILE_TEST_IS_DIR))
            add_move(job, old_login, new_login, NULL, NULL);
    }

    /*
     * Its workspace, when it is where clawtilla put it.  A workspace the
     * configuration names stays where it was named: somebody chose it.
     * `workspace:` with nothing after it names none, here as where it is
     * read; taken for a name, the files stayed and the renamed agent
     * started in an empty directory (VENTURE #1020).
     */
    old_workspace = clawt_agent_config_get_workspace(config);
    chosen = clawt_agent_config_get_string(config, "workspace");

    if (old_workspace != NULL && (chosen == NULL || *chosen == '\0')) {
        g_autofree gchar *parent = g_path_get_dirname(old_workspace);

        job->workspace = g_build_filename(parent, to, NULL);
        job->old_workspace = g_strdup(old_workspace);

        if (g_file_test(old_workspace, G_FILE_TEST_EXISTS) ||
            g_file_test(old_workspace, G_FILE_TEST_IS_SYMLINK))
            add_move(job, old_workspace, job->workspace, NULL, NULL);
    } else {
        job->workspace = g_strdup(old_workspace);
    }

    /*
     * Its own exchange directory, `<exchange>/<id>`: what it hands its
     * peers and they hand it.  Missed by the first rename (0.92.0), so
     * the files an agent had been handed stayed under its old id.
     */
    if (self->exchange != NULL) {
        const gchar *root = clawt_exchange_get_root(self->exchange);
        g_autofree gchar *old_own = g_build_filename(root, from, NULL);
        g_autofree gchar *new_own = g_build_filename(root, to, NULL);

        if (g_file_test(old_own, G_FILE_TEST_IS_DIR))
            add_move(job, old_own, new_own, NULL, NULL);
    }

    /*
     * What else is kept under the state directory by its id: its own
     * browser's profile (clawt_browser_manager_obtain()), its box's own
     * CLI login (clawt_login_private_root()) -- left behind, the next
     * agent given the old id would have started signed in with it -- its
     * mailbox and memories (clawt_agent_store_dir()), its
     * virtual display's directory (clawt_config_display_dir()), the memory
     * changes proposed to it, the desktop steps it saved and the look it
     * was given in the office.
     */
    {
        static const struct {
            const gchar *directory;
            const gchar *format;
        } kept[] = {
            { "browsers", "agent.%s" },
            { "logins", "%s" },
            { "stores", "%s" },
            { "displays", "%s" },
            { "memory-review", "%s.json" },
            { "saved-steps", "%s.yaml" },
            { "office/characters", "%s" },
        };
        guint i;

        for (i = 0; i < G_N_ELEMENTS(kept); i++) {
            g_autoptr(GString) old_leaf = g_string_new(kept[i].format);
            g_autoptr(GString) new_leaf = g_string_new(kept[i].format);
            g_autofree gchar *old_path = NULL;
            g_autofree gchar *new_path = NULL;

            g_string_replace(old_leaf, "%s", from, 1);
            g_string_replace(new_leaf, "%s", to, 1);
            old_path = g_build_filename(self->state_dir, kept[i].directory,
                                        old_leaf->str, NULL);
            new_path = g_build_filename(self->state_dir, kept[i].directory,
                                        new_leaf->str, NULL);

            if (g_file_test(old_path, G_FILE_TEST_EXISTS))
                add_move(job, old_path, new_path, NULL, NULL);
        }
    }

    /* Its own container, kept across the rename (container_stage()). */
    {
        const gchar *use = clawt_agent_config_get_string(config,
                                                         "computer.use");

        if ((ClawtComputerType)clawt_agent_config_get_enum(
                config, "computer.type") == CLAWT_COMPUTER_CONTAINER &&
            (use == NULL || *use == '\0')) {
            const gchar *named = clawt_agent_config_get_string(
                config, "computer.container.name");

            job->container = (named != NULL && *named != '\0')
                ? g_strdup(named)
                : clawt_container_computer_default_name(from);
            const gchar *connection = clawt_agent_config_get_string(
                config, "computer.container.connection");

            /*
             * "unix" alone is the local podman, as the container computer
             * reads it (clawt_container_computer_set_connection()).
             */
            if (connection != NULL && *connection != '\0' &&
                g_strcmp0(connection, "unix") != 0)
                job->connection = g_strdup(connection);
            else
                job->connection =
                    clawt_container_computer_default_connection();
        }
    }

    /* The new id beside the old: neither is free until it is over. */
    if (self->renaming == NULL)
        self->renaming = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, g_free);
    g_hash_table_insert(self->renaming, g_strdup(from), g_strdup(to));
    if (self->router != NULL)
        clawt_mailbox_router_set_renaming(self->router, from, TRUE);

    job->daemon = g_object_ref(self);
    job->context = g_main_context_ref(self->main_context != NULL
                                          ? self->main_context
                                          : g_main_context_default());
    job->request = json_node_ref(request);

    /*
     * An in-process caller that cannot be answered later gets the work
     * done here: every stage waits instead of going elsewhere, and the
     * last is run as the request's saves settle, or has been already.
     */
    if (self->ipc_server == NULL ||
        !clawt_ipc_server_can_defer(self->ipc_server)) {
        JsonNode *reply;

        clawt_daemon_render_flush(self);
        stage_run(job, rename_stage, rename_staged);
        reply = g_steal_pointer(&job->reply);

        /* Replaced by rename_answer(), or by the refusal of the save. */
        if (reply == NULL)
            reply = clawt_ipc_response_new(request, NULL);

        rename_job_release(job);
        return reply;
    }

    job->pending = clawt_ipc_server_defer(self->ipc_server, request);
    clawt_daemon_render_after(self, clawt_daemon_render_stamp(self),
                              rename_after_renders, job, rename_job_release);

    return NULL;
}
