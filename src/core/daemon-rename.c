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
 * Three stages, so the daemon's context never waits on the disk and the
 * files never disagree with the configuration:
 *
 *  1. On the context, the refusals: the agent must be stopped, with
 *     nothing in its mailbox and no machine of its own, and the new id
 *     must be free.
 *  2. On the store writer -- after every transcript line already queued
 *     for the old rooms -- its state directory and its workspace are
 *     renamed and its rooms' transcripts rewritten under their new ids.
 *     Any step failing undoes the ones before it.
 *  3. Back on the context, the configuration (every value the schema
 *     marks as naming an agent), the rooms, the tasks and the named
 *     sessions follow, and the reload that the save causes drops the old
 *     id and starts the new one.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"
#include "clawt-store-writer.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>

/* One file or directory to move, and the transcript rewrites. */
typedef struct {
    gchar    *from;
    gchar    *to;
    gboolean  transcript;   /* rewrite `room` and `sender` on the way */
    gchar    *old_room;
    gchar    *new_room;
    gboolean  done;
} RenameMove;

typedef struct {
    ClawtDaemon     *daemon;
    GMainContext    *context;
    ClawtIpcPending *pending;
    JsonNode        *request;
    gchar           *from;
    gchar           *to;
    gchar           *workspace;    /* where it is after, for the answer */
    GPtrArray       *moves;        /* RenameMove, in order */
    gboolean         ok;
    GError          *error;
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
rename_job_free(gpointer data)
{
    RenameJob *job = data;

    g_clear_object(&job->daemon);
    g_clear_pointer(&job->context, g_main_context_unref);
    g_clear_pointer(&job->request, json_node_unref);
    g_free(job->from);
    g_free(job->to);
    g_free(job->workspace);
    g_clear_pointer(&job->moves, g_ptr_array_unref);
    g_clear_error(&job->error);
    g_free(job);
}

static void
add_move(RenameJob *job, const gchar *from, const gchar *to,
         const gchar *old_room, const gchar *new_room)
{
    RenameMove *move = g_new0(RenameMove, 1);

    move->from = g_strdup(from);
    move->to = g_strdup(to);
    move->transcript = old_room != NULL;
    move->old_room = g_strdup(old_room);
    move->new_room = g_strdup(new_room);
    g_ptr_array_add(job->moves, move);
}

/* ── On the store writer ─────────────────────────────────────────── */

/*
 * A transcript under its new name: every line's `room` and a `sender`
 * that was the agent, rewritten, the rest as it was.  Written whole and
 * renamed into place; the old file is removed only by the caller, once
 * every move has succeeded.
 */
static gboolean
rewrite_transcript(const RenameMove *move, const gchar *agent_from,
                   const gchar *agent_to, GError **error)
{
    g_autofree gchar *contents = NULL;
    g_auto(GStrv) lines = NULL;
    g_autoptr(GString) out = g_string_new(NULL);
    guint i;

    if (!g_file_get_contents(move->from, &contents, NULL, error))
        return FALSE;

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

/* Undoes the moves already made, newest first. */
static void
undo_moves(RenameJob *job)
{
    guint i;

    for (i = job->moves->len; i > 0; i--) {
        RenameMove *move = g_ptr_array_index(job->moves, i - 1);

        if (!move->done)
            continue;

        if (move->transcript) {
            /* The old file is still there: drop the rewritten copy. */
            g_unlink(move->to);
        } else if (g_rename(move->to, move->from) != 0) {
            g_warning("rename %s: could not move %s back to %s: %s",
                      job->from, move->to, move->from, g_strerror(errno));
        }

        move->done = FALSE;
    }
}

static void
rename_run(gpointer data)
{
    RenameJob *job = data;
    guint i;

    /*
     * Nothing already at any destination: a rename never merges into,
     * or replaces, something that is there.  Checked for all of them
     * before the first move, so a refusal changes nothing.
     */
    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);

        if (g_file_test(move->to, G_FILE_TEST_EXISTS) ||
            g_file_test(move->to, G_FILE_TEST_IS_SYMLINK)) {
            g_set_error(&job->error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                        "%s already exists; move it aside first", move->to);
            return;
        }
    }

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
    }

    /* Every move made: the old transcripts can go. */
    for (i = 0; i < job->moves->len; i++) {
        RenameMove *move = g_ptr_array_index(job->moves, i);

        if (move->transcript && g_unlink(move->from) != 0 && errno != ENOENT)
            g_warning("rename %s: could not remove %s: %s", job->from,
                      move->from, g_strerror(errno));
    }

    job->ok = TRUE;
}

/* ── Back on the daemon's context ────────────────────────────────── */

static JsonNode *
rename_finish(RenameJob *job)
{
    ClawtDaemon *self = job->daemon;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GError) error = NULL;
    guint references = 0;
    guint rooms = 0;
    guint tasks = 0;

    if (self->renaming != NULL)
        g_hash_table_remove(self->renaming, job->from);

    if (!job->ok)
        return clawt_ipc_error_new(job->request,
                                   job->error != NULL ? job->error->code
                                                      : CLAWT_ERROR_FAILED,
                                   job->error != NULL ? job->error->message
                                                      : "the rename failed");

    /*
     * The files are under the new id now.  The configuration was checked
     * before they moved, so this refusing means something changed it in
     * between: the files are moved back rather than left naming an agent
     * the configuration does not have.
     */
    if (!clawt_config_rename_agent(self->config, job->from, job->to,
                                   &references, &error)) {
        undo_moves(job);
        return clawt_ipc_error_new(job->request, error->code, error->message);
    }

    if (self->rooms != NULL)
        rooms = clawt_room_manager_rename_agent(self->rooms, job->from,
                                                job->to);

    if (self->tasks != NULL)
        tasks = clawt_task_manager_rename_agent(self->tasks, job->from,
                                                job->to);

    if (self->sessions != NULL &&
        !clawt_session_store_rename_agent(self->sessions, job->from, job->to,
                                          &error)) {
        g_warning("rename %s: its named sessions keep the old id: %s",
                  job->from, error->message);
        g_clear_error(&error);
    }

    if (!clawt_config_save(self->config, &error))
        return clawt_ipc_error_new(job->request, error->code, error->message);

    /*
     * The reload drops the old id -- agent.removed, its notices dismissed
     * -- and builds the agent under the new one from the moved files.
     */
    if (!clawt_daemon_reload_after_save_emit(self, "agent.created", job->to,
                                             &error))
        return clawt_ipc_error_new(job->request, error->code, error->message);

    g_message("rename: %s is now %s (%u reference%s, %u room%s, %u task%s)",
              job->from, job->to, references, references == 1 ? "" : "s",
              rooms, rooms == 1 ? "" : "s", tasks, tasks == 1 ? "" : "s");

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
    json_builder_end_object(builder);

    return clawt_ipc_response_new(job->request, json_builder_get_root(builder));
}

static gboolean
rename_returned(gpointer data)
{
    RenameJob *job = data;
    JsonNode *reply = rename_finish(job);

    if (job->pending != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&job->pending), reply);
    else if (reply != NULL)
        json_node_unref(reply);

    return G_SOURCE_REMOVE;
}

static void
rename_on_writer(gpointer data)
{
    RenameJob *job = data;

    rename_run(job);
    clawt_store_writer_return(job->context, rename_returned, job,
                              rename_job_free);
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

    /*
     * A container, a box or a VM of its own is built around the old id:
     * its name, the paths it binds and, for a VM, the disk the domain
     * names.  Moving the files under it would leave a machine that will
     * not start, so it is refused rather than half moved.
     */
    type = (ClawtComputerType)clawt_agent_config_get_enum(config,
                                                          "computer.type");
    use = clawt_agent_config_get_string(config, "computer.use");

    if (clawt_computer_type_has_machine(type) && (use == NULL || *use == '\0'))
        return g_strdup_printf(
            "%s has a %s of its own, built for this id (its name, its "
            "mounts and its disk), so renaming would leave a machine that "
            "does not start; an agent on the host, on a shared computer "
            "(computer.use) or with none can be renamed",
            id, clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_TYPE, type));

    if (self->renaming != NULL && g_hash_table_contains(self->renaming, id))
        return g_strdup_printf("%s is already being renamed", id);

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
    g_autoptr(GPtrArray) rooms = NULL;
    ClawtAgentConfig *config;
    ClawtAgent *agent;
    RenameJob *job;
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    if (from == NULL || to == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "from and to are both required");

    agent = clawt_agent_manager_get(self->agents, from);
    config = clawt_config_get_agent(self->config, from);

    if (agent == NULL || config == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                   "there is no agent by that id");

    if (!clawt_is_valid_id(to))
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "the new id may hold only letters, "
                                   "digits, '-' and '_'");

    if (g_strcmp0(from, to) == 0)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "that is already its id");

    if (clawt_config_get_agent(self->config, to) != NULL ||
        clawt_agent_manager_get(self->agents, to) != NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_ALREADY_EXISTS,
                                   "there is already an agent with the new "
                                   "id");

    refusal = rename_refusal(self, agent, config);

    if (refusal != NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE, refusal);

    job = g_new0(RenameJob, 1);
    job->from = g_strdup(from);
    job->to = g_strdup(to);
    job->moves = g_ptr_array_new_with_free_func(rename_move_free);

    /* Its state: mailbox, sessions, memories, its rendered config. */
    agents_root = g_build_filename(self->state_dir, "agents", NULL);
    {
        g_autofree gchar *old_state = g_build_filename(agents_root, from, NULL);
        g_autofree gchar *new_state = g_build_filename(agents_root, to, NULL);

        if (g_file_test(old_state, G_FILE_TEST_IS_DIR))
            add_move(job, old_state, new_state, NULL, NULL);
    }

    /*
     * Its workspace, when it is where clawtilla put it.  A workspace the
     * configuration names stays where it was named: somebody chose it.
     */
    old_workspace = clawt_agent_config_get_workspace(config);

    if (old_workspace != NULL &&
        !clawt_agent_config_has_key(config, "workspace")) {
        g_autofree gchar *parent = g_path_get_dirname(old_workspace);

        job->workspace = g_build_filename(parent, to, NULL);

        if (g_file_test(old_workspace, G_FILE_TEST_EXISTS) ||
            g_file_test(old_workspace, G_FILE_TEST_IS_SYMLINK))
            add_move(job, old_workspace, job->workspace, NULL, NULL);
    } else {
        job->workspace = g_strdup(old_workspace);
    }

    /* The transcripts of the rooms whose id carries the agent. */
    rooms = self->rooms != NULL ? clawt_room_manager_list(self->rooms) : NULL;

    for (i = 0; rooms != NULL && i < rooms->len; i++) {
        const gchar *room_id = clawt_room_get_id(g_ptr_array_index(rooms, i));
        g_autofree gchar *renamed = clawt_room_id_rename_agent(room_id, from,
                                                               to);
        g_autofree gchar *old_path = NULL;
        g_autofree gchar *new_path = NULL;

        if (renamed == NULL)
            continue;

        old_path = clawt_room_manager_get_transcript_path(self->rooms,
                                                          room_id);
        new_path = clawt_room_manager_get_transcript_path(self->rooms,
                                                          renamed);

        if (old_path != NULL && new_path != NULL &&
            g_file_test(old_path, G_FILE_TEST_EXISTS))
            add_move(job, old_path, new_path, room_id, renamed);
    }

    if (self->renaming == NULL)
        self->renaming = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    g_hash_table_add(self->renaming, g_strdup(from));

    job->daemon = g_object_ref(self);
    job->context = g_main_context_ref(self->main_context != NULL
                                          ? self->main_context
                                          : g_main_context_default());
    job->request = json_node_ref(request);

    /*
     * An in-process caller that cannot be answered later gets the work
     * done here: the writer is flushed first, so the transcripts are
     * complete, and the rest is the same code.
     */
    if (self->ipc_server == NULL ||
        !clawt_ipc_server_can_defer(self->ipc_server)) {
        JsonNode *reply;

        clawt_store_writer_flush();
        rename_run(job);
        reply = rename_finish(job);
        rename_job_free(job);
        return reply;
    }

    job->pending = clawt_ipc_server_defer(self->ipc_server, request);
    clawt_store_writer_push(rename_on_writer, job, NULL);

    return NULL;
}
