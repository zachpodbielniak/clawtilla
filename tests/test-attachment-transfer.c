/*
 * test-attachment-transfer.c - A file of any allowed size over the socket
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every client accepted a 32 MB file and one frame carries about 6 MB of
 * one, so the file was accepted and then not sent, and an agent's larger
 * file could be listed and never opened (VENTURE #976).  These run a real
 * daemon and a real client over a real unix socket, because the limit is
 * the socket's: a request handed to the daemon in-process never meets it.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <utime.h>
#include <string.h>
#include <unistd.h>

#include "clawt-test-util.h"

/* For attachment_uploads: what the daemon still holds is the question. */
#include "core/clawt-daemon-private.h"

/* The web client is a binary, not a library; see test-web-app.c. */
#include "../clients/web/web-app.c"
#include "../clients/web/web-files.c"

#define MIB (1024 * 1024)

typedef struct {
    gchar        *dir;
    gchar        *socket;
    GMainContext *context;
    ClawtDaemon  *daemon;
    ClawtClient  *client;
} Fixture;

static ClawtClient *
connect_client(const gchar *socket)
{
    ClawtClient *client = clawt_client_new(socket);
    g_autoptr(GError) error = NULL;

    clawt_client_connect(client, &error);
    g_assert_no_error(error);

    return client;
}

static void
fixture_setup(Fixture *f, gconstpointer data)
{
    g_autofree gchar *config = NULL;
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    (void)data;

    /* Nothing here may hang; the largest case takes seconds, more under ASan. */
    alarm(300);

    f->dir = g_dir_make_tmp("clawt-transfer-XXXXXX", &error);
    g_assert_no_error(error);
    f->socket = g_build_filename(f->dir, "d.sock", NULL);
    config = g_build_filename(f->dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
        "  socket: \"%s\"\n  automation_dir: \"%s/pods\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "  exchange_dir: \"%s/exchange\"\n"
        "agents:\n  - id: alpha\n  - id: beta\n",
        f->dir, f->socket, f->dir, f->dir, f->dir, f->dir);
    g_assert_true(g_file_set_contents(config, yaml, -1, NULL));

    f->context = g_main_context_new();
    g_main_context_push_thread_default(f->context);
    f->daemon = clawt_daemon_new(config, f->context);
    clawt_daemon_start(f->daemon, &error);
    g_assert_no_error(error);
    f->client = connect_client(f->socket);
}

static void
fixture_teardown(Fixture *f, gconstpointer data)
{
    (void)data;

    clawt_client_disconnect(f->client);
    g_clear_object(&f->client);
    clawt_daemon_stop(f->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&f->daemon);

    while (g_main_context_iteration(f->context, FALSE))
        ;

    g_main_context_pop_thread_default(f->context);
    g_clear_pointer(&f->context, g_main_context_unref);
    clawt_test_remove_tree(f->dir);
    g_clear_pointer(&f->dir, g_free);
    g_clear_pointer(&f->socket, g_free);
    alarm(0);
}

/* A file whose every part differs, so a piece out of place shows. */
static GBytes *
make_file(gsize size, guint32 seed)
{
    guint8 *data = g_malloc(size);
    guint32 x = seed | 1;
    gsize i;

    for (i = 0; i < size; i++) {
        x = x * 1664525 + 1013904223;
        data[i] = (guint8)(x >> 24);
    }

    return g_bytes_new_take(data, size);
}

static guint
held_uploads(Fixture *f)
{
    return f->daemon->attachment_uploads != NULL
        ? g_hash_table_size(f->daemon->attachment_uploads) : 0;
}

static gboolean
on_too_long(gpointer user_data)
{
    *(gboolean *)user_data = TRUE;
    return G_SOURCE_REMOVE;
}

/* Runs both ends until the daemon holds @wanted uploads, or fails. */
static void
run_until_held(Fixture *f, guint wanted)
{
    g_autoptr(GSource) limit = g_timeout_source_new_seconds(30);
    gboolean late = FALSE;

    g_source_set_callback(limit, on_too_long, &late, NULL);
    g_source_attach(limit, f->context);

    while (held_uploads(f) != wanted && !late)
        g_main_context_iteration(f->context, TRUE);

    g_source_destroy(limit);
    g_assert_cmpuint(held_uploads(f), ==, wanted);
}

/* @reply names a file saved for alpha, and both copies are @bytes. */
static void
assert_arrived(Fixture *f, JsonNode *reply, GBytes *bytes)
{
    JsonObject *object;
    g_autofree gchar *saved = NULL;
    g_autofree gchar *name = NULL;
    g_autoptr(GBytes) on_disk = NULL;
    g_autoptr(GBytes) back = NULL;
    g_autoptr(GError) error = NULL;
    gsize length = 0;

    g_assert_nonnull(reply);
    object = json_node_get_object(reply);
    g_assert_cmpint(clawt_ipc_payload_int(object, "bytes", -1), ==,
                    (gint64)g_bytes_get_size(bytes));

    g_file_get_contents(clawt_ipc_payload_string(object, "host_path"),
                        &saved, &length, &error);
    g_assert_no_error(error);
    on_disk = g_bytes_new_take(g_steal_pointer(&saved), length);
    g_assert_true(g_bytes_equal(on_disk, bytes));

    back = clawt_client_get_attachment(f->client,
                                       clawt_ipc_payload_string(object, "id"),
                                       &name, &error);
    g_assert_no_error(error);
    g_assert_true(g_bytes_equal(back, bytes));
    g_assert_cmpstr(name, ==, clawt_ipc_payload_string(object, "name"));
}

/*
 * There and back, on each side of what one frame holds and at the limit
 * every client promises.
 */
static void
test_every_allowed_size_arrives(Fixture *f, gconstpointer data)
{
    static const gsize sizes[] = {
        1,
        CLAWT_ATTACHMENT_FRAME_BYTES,
        CLAWT_ATTACHMENT_FRAME_BYTES + 1,
        CLAWT_ATTACHMENT_PIECE_BYTES * 5,       /* no short last piece */
        CLAWT_ATTACHMENT_MAX_BYTES
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(sizes); i++) {
        g_autoptr(GBytes) bytes = make_file(sizes[i], i);
        g_autofree gchar *name = g_strdup_printf("file_%u.bin", i);
        g_autoptr(JsonNode) reply = NULL;
        g_autoptr(GError) error = NULL;

        g_test_message("%" G_GSIZE_FORMAT " bytes", sizes[i]);
        reply = clawt_client_put_attachment(f->client, "alpha", name, bytes,
                                            &error);
        g_assert_no_error(error);
        assert_arrived(f, reply, bytes);
        g_assert_cmpuint(held_uploads(f), ==, 0);
    }
}

/* One byte over is refused before a frame is sent, naming the limit. */
static void
test_over_the_limit_is_refused(Fixture *f, gconstpointer data)
{
    g_autoptr(GBytes) bytes = make_file(CLAWT_ATTACHMENT_MAX_BYTES + 1, 1);
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonNode) begun = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *payload;

    reply = clawt_client_put_attachment(f->client, "alpha", "film.mkv", bytes,
                                        &error);
    g_assert_null(reply);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "film.mkv"));
    g_assert_nonnull(strstr(error->message, "32 MiB"));
    g_clear_error(&error);

    /* And by the daemon, for a client that does not ask itself. */
    payload = clawt_ipc_payload_new("agent", "alpha", "name", "film.mkv",
                                    NULL);
    json_object_set_int_member(json_node_get_object(payload), "bytes",
                               (gint64)CLAWT_ATTACHMENT_MAX_BYTES + 1);
    begun = clawt_client_request(f->client, "attachment.begin", payload,
                                 &error);
    g_assert_null(begun);
    g_assert_nonnull(strstr(error->message, "32 MiB"));
    g_assert_cmpuint(held_uploads(f), ==, 0);
}

static gchar *
put_small_for(Fixture *f, const gchar *agent, const gchar *name,
              const gchar *text, gchar **host_path)
{
    g_autoptr(GBytes) bytes = g_bytes_new(text, strlen(text));
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = clawt_client_put_attachment(
        f->client, agent, name, bytes, &error);

    g_assert_no_error(error);
    *host_path = g_strdup(clawt_ipc_payload_string(
        json_node_get_object(reply), "host_path"));
    return g_strdup(clawt_ipc_payload_string(json_node_get_object(reply),
                                             "id"));
}

static gchar *
put_small(Fixture *f, const gchar *name, const gchar *text, gchar **host_path)
{
    return put_small_for(f, "alpha", name, text, host_path);
}

static void
assert_holds(const gchar *path, const gchar *text)
{
    g_autofree gchar *held = NULL;

    g_assert_true(g_file_get_contents(path, &held, NULL, NULL));
    g_assert_cmpstr(held, ==, text);
}

/* A drop-box nobody tidies: past the numbers, a file still gets a name. */
static void
test_a_thousand_of_one_name(Fixture *f, gconstpointer data)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *next = NULL;
    g_autofree gchar *after = NULL;
    g_autofree gchar *folder = NULL;
    guint i;

    (void)data;

    g_free(put_small(f, "image.png", "FIRST", &first));
    folder = g_path_get_dirname(first);
    for (i = 2; i <= 1000; i++) {
        g_autofree gchar *name = g_strdup_printf("image-%u.png", i);
        g_autofree gchar *path = g_build_filename(folder, name, NULL);

        g_assert_true(g_file_set_contents(path, "", -1, NULL));
    }

    g_free(put_small(f, "image.png", "NEXT", &next));
    g_free(put_small(f, "image.png", "AFTER", &after));
    g_assert_cmpstr(next, !=, after);
    g_assert_true(g_str_has_suffix(next, ".png"));
    assert_holds(first, "FIRST");
    assert_holds(next, "NEXT");
    assert_holds(after, "AFTER");
}

/*
 * Files of one name do not replace each other, nor one the agent left in
 * its drop-box, nor what a link it left there leads to: each gets a name
 * of its own, which is the one the message carries.  Every pasted picture
 * is image.png, and the agent read the last one under every message.
 */
static void
test_files_of_one_name_are_kept_apart(Fixture *f, gconstpointer data)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *after = NULL;
    g_autofree gchar *bare = NULL;
    g_autofree gchar *bare_again = NULL;
    g_autofree gchar *folder = NULL;
    g_autofree gchar *own = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *leaf = NULL;
    gchar *ids[5] = { NULL };
    guint i;

    (void)data;

    ids[0] = put_small(f, "image.png", "FIRST", &first);
    ids[1] = put_small(f, "image.png", "SECOND", &second);
    g_assert_cmpstr(first, !=, second);
    assert_holds(first, "FIRST");
    assert_holds(second, "SECOND");
    g_assert_true(g_str_has_suffix(second, "/image-2.png"));

    /* the agent's own file, and a link of its */
    folder = g_path_get_dirname(first);
    own = g_build_filename(folder, "image-3.png", NULL);
    link = g_build_filename(folder, "image-4.png", NULL);
    g_assert_true(g_file_set_contents(own, "MINE", -1, NULL));
    g_assert_cmpint(symlink("image-3.png", link), ==, 0);

    ids[2] = put_small(f, "image.png", "THIRD", &after);
    leaf = g_path_get_basename(after);
    g_assert_cmpstr(leaf, ==, "image-5.png");
    assert_holds(after, "THIRD");
    assert_holds(own, "MINE");

    /* and a name with no extension */
    ids[3] = put_small(f, ".notes", "a", &bare);
    ids[4] = put_small(f, ".notes", "b", &bare_again);
    g_assert_true(g_str_has_suffix(bare, "/.notes"));
    g_assert_true(g_str_has_suffix(bare_again, "/.notes-2"));

    for (i = 0; i < G_N_ELEMENTS(ids); i++) {
        g_assert_nonnull(ids[i]);
        g_free(ids[i]);
    }
}

/*
 * "Delete permanently" deletes the daemon's copy as well as the agent's
 * file, whichever of the two the client named, and nothing else of that
 * name.
 */
static void
test_a_removed_file_is_removed_everywhere(Fixture *f, gconstpointer data)
{
    const gchar *store = f->daemon->attachment_dir;
    g_autofree gchar *path = NULL;
    g_autofree gchar *path_again = NULL;
    g_autofree gchar *path_other = NULL;
    g_autofree gchar *first = put_small(f, "my notes.txt", "one", &path);
    g_autofree gchar *second = put_small(f, "my notes.txt", "two",
                                         &path_again);
    g_autofree gchar *other = put_small(f, "other.txt", "two", &path_other);
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonNode) missing = NULL;
    g_autoptr(GError) error = NULL;

    (void)data;

    /* By name: that file, and the copy of it. */
    g_assert_cmpstr(path, !=, path_again);
    reply = clawt_client_request(
        f->client, "attachment.remove",
        clawt_ipc_payload_new("agent", "alpha", "name", "my notes.txt", NULL),
        &error);
    g_assert_no_error(error);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_assert_false(clawt_attachment_is_stored(store, first));
    g_assert_true(clawt_attachment_is_stored(store, second));
    g_assert_true(g_file_test(path_again, G_FILE_TEST_EXISTS));
    g_assert_true(clawt_attachment_is_stored(store, other));
    g_clear_pointer(&reply, json_node_unref);

    /* By id, which is what a client that fetched it has on screen. */
    reply = clawt_client_request(
        f->client, "attachment.remove",
        clawt_ipc_payload_new("agent", "alpha", "name", other, NULL), &error);
    g_assert_no_error(error);
    g_assert_false(g_file_test(path_other, G_FILE_TEST_EXISTS));
    g_assert_false(clawt_attachment_is_stored(store, other));

    /* One whose file the exchange lost already: the copy still goes. */
    g_clear_pointer(&reply, json_node_unref);
    g_assert_cmpint(g_unlink(path_again), ==, 0);
    reply = clawt_client_request(
        f->client, "attachment.remove",
        clawt_ipc_payload_new("agent", "alpha", "name", second, NULL), &error);
    g_assert_no_error(error);
    g_assert_false(clawt_attachment_is_stored(store, second));

    missing = clawt_client_request(
        f->client, "attachment.remove",
        clawt_ipc_payload_new("agent", "alpha", "name", second, NULL), &error);
    g_assert_null(missing);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
}

/*
 * One file sent to two agents is stored twice under one name with the
 * same bytes.  Deleting the first agent's leaves what was said to the
 * second as it was.
 */
static void
test_another_agents_copy_stays(Fixture *f, gconstpointer data)
{
    const gchar *store = f->daemon->attachment_dir;
    g_autofree gchar *said = g_build_filename(f->dir, "state", "transcripts",
                                              NULL);
    g_autofree gchar *file = g_build_filename(said, "dm:beta:user.ndjson",
                                              NULL);
    g_autofree gchar *path = NULL;
    g_autofree gchar *path_again = NULL;
    g_autofree gchar *mine = put_small(f, "my \"plan\".txt", "one", &path);
    g_autofree gchar *theirs = put_small_for(f, "beta", "my \"plan\".txt",
                                             "one", &path_again);
    g_autofree gchar *folder = g_path_get_dirname(path);
    g_autofree gchar *root = g_path_get_dirname(folder);
    g_autofree gchar *leaf = g_path_get_basename(path);
    g_autofree gchar *other = g_build_filename(root, "beta", leaf, NULL);
    g_autoptr(GString) lines = g_string_new(NULL);
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    guint i;

    (void)data;

    for (i = 0; i < 2; i++) {
        g_autoptr(GString) block = clawt_attachment_block_new("look");
        g_autoptr(JsonNode) line = NULL;
        g_autofree gchar *text = NULL;

        clawt_attachment_block_add(block, leaf, i == 0 ? path : other, NULL,
                                   i == 0 ? mine : theirs);
        line = clawt_ipc_payload_new("body", block->str, NULL);
        text = json_to_string(line, FALSE);
        g_string_append_printf(lines, "%s\n", text);
    }
    g_assert_cmpint(g_mkdir_with_parents(said, 0700), ==, 0);
    g_assert_true(g_file_set_contents(file, lines->str, -1, NULL));

    reply = clawt_client_request(
        f->client, "attachment.remove",
        clawt_ipc_payload_new("agent", "alpha", "name", leaf, NULL), &error);
    g_assert_no_error(error);
    g_assert_false(clawt_attachment_is_stored(store, mine));
    g_assert_true(clawt_attachment_is_stored(store, theirs));
}

/* The daily sweep is reached, and only once a day. */
static void
test_unnamed_copies_are_swept(Fixture *f, gconstpointer data)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *id = put_small(f, "stray.txt", "one", &path);
    g_autofree gchar *copy = clawt_attachment_path(f->daemon->attachment_dir,
                                                   id);
    g_autofree gchar *said = g_build_filename(f->dir, "state", "transcripts",
                                              NULL);
    struct utimbuf old = { 1000, 1000 };
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    guint spun;

    (void)data;

    /* a fleet where something has been said */
    g_assert_cmpint(g_mkdir_with_parents(said, 0700), ==, 0);
    g_assert_cmpint(g_utime(copy, &old), ==, 0);
    clawt_daemon_attachments_sweep(f->daemon, now);
    g_usleep(100000);
    g_assert_true(g_file_test(copy, G_FILE_TEST_EXISTS));

    /* Through the hourly tick, as a running daemon gets there. */
    f->daemon->attachments_swept_at = now - 25 * 60 * 60;
    g_source_destroy(f->daemon->task_prune);
    g_clear_pointer(&f->daemon->task_prune, g_source_unref);
    clawt_daemon_tasks_start_pruning(f->daemon);
    for (spun = 0; spun < 5000 && g_file_test(copy, G_FILE_TEST_EXISTS);
         spun++)
        g_usleep(1000);
    g_assert_false(g_file_test(copy, G_FILE_TEST_EXISTS));
    /* the agent's own file is not the daemon's to sweep */
    g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
}

typedef struct {
    guint     waiting;
    JsonNode *replies[8];
    GError   *errors[8];
} Batch;

typedef struct {
    Batch *batch;
    guint  index;
} BatchSlot;

static void
on_batch_put(GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autofree BatchSlot *slot = user_data;

    slot->batch->replies[slot->index] = clawt_client_put_attachment_finish(
        CLAWT_CLIENT(source), result, &slot->batch->errors[slot->index]);
    slot->batch->waiting--;
}

/*
 * One message with several files, all handed over at once as the
 * libregnum client does: together they are past a frame, past what one
 * connection may have unfinished, and past the number it may have.  Two
 * share a name, and each id still names its own bytes.
 */
static void
test_several_files_at_once(Fixture *f, gconstpointer data)
{
    static const gsize sizes[] = {
        5 * MIB, 5 * MIB, 20 * MIB, 20 * MIB, 20 * MIB, 7 * MIB, 100
    };
    GBytes *files[G_N_ELEMENTS(sizes)];
    Batch batch = { 0 };
    guint i;

    batch.waiting = G_N_ELEMENTS(sizes);

    for (i = 0; i < G_N_ELEMENTS(sizes); i++) {
        g_autofree gchar *name = i < 2 ? g_strdup("image.png")
                                       : g_strdup_printf("part-%u", i);
        BatchSlot *slot = g_new0(BatchSlot, 1);

        slot->batch = &batch;
        slot->index = i;
        files[i] = make_file(sizes[i], i + 10);
        clawt_client_put_attachment_async(f->client, "alpha", name, files[i],
                                          NULL, on_batch_put, slot);
    }

    while (batch.waiting > 0)
        g_main_context_iteration(f->context, TRUE);

    for (i = 0; i < G_N_ELEMENTS(sizes); i++) {
        g_autoptr(GBytes) back = NULL;
        g_autoptr(GError) error = NULL;

        g_assert_no_error(batch.errors[i]);
        back = clawt_client_get_attachment(
            f->client,
            clawt_ipc_payload_string(json_node_get_object(batch.replies[i]),
                                     "id"),
            NULL, &error);
        g_assert_no_error(error);
        g_assert_true(g_bytes_equal(back, files[i]));
        g_bytes_unref(files[i]);
        json_node_unref(batch.replies[i]);
    }

    g_assert_cmpuint(held_uploads(f), ==, 0);
}

/*
 * The other direction: a file an agent sent, stored the way
 * clawtilla_message_user stores it.  A client from before 0.101.0 asks
 * with no offset and is told at once what is wrong, by size.
 */
static void
test_an_agents_large_file_is_read(Fixture *f, gconstpointer data)
{
    g_autofree gchar *workspace = g_build_filename(f->dir, "ws", NULL);
    g_autofree gchar *path = g_build_filename(workspace, "big.bin", NULL);
    g_autoptr(GBytes) bytes = make_file(20 * MIB, 3);
    g_autoptr(GBytes) back = NULL;
    g_autoptr(JsonNode) whole = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *id = NULL;
    g_autofree gchar *name = NULL;

    g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, g_bytes_get_data(bytes, NULL),
                                      20 * MIB, NULL));
    id = clawt_attachment_store_within(f->daemon->attachment_dir, workspace,
                                       "big.bin", CLAWT_ATTACHMENT_MAX_BYTES,
                                       &error);
    g_assert_no_error(error);

    back = clawt_client_get_attachment(f->client, id, &name, &error);
    g_assert_no_error(error);
    g_assert_true(g_bytes_equal(back, bytes));
    g_assert_cmpstr(name, ==, "big.bin");

    whole = clawt_client_request(f->client, "attachment.get",
                                 clawt_ipc_payload_new("id", id, NULL),
                                 &error);
    g_assert_null(whole);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "20.0 MiB"));
    g_assert_nonnull(strstr(error->message, "offset"));
    g_clear_error(&error);

    g_clear_pointer(&back, g_bytes_unref);
    back = clawt_client_get_attachment(f->client, "0a-nothing", NULL, &error);
    g_assert_null(back);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);
}

/* ── The web client's own path ───────────────────────────────────── */

/* What web-chat.c passes: put_through_daemon(). */
static JsonNode *
put_as_the_web_client(const gchar *agent_id, const gchar *name, GBytes *bytes,
                      gpointer user_data)
{
    return clawt_web_app_put_attachment(user_data, agent_id, name, bytes);
}

/*
 * A composer post with three files -- one over a frame, one well over,
 * one over the limit -- becomes a message naming the first two by id and
 * the third as not saved, and /f/attachment serves both back.
 */
static void
test_the_web_composer_sends_large_files(Fixture *f, gconstpointer data)
{
    static const gsize sizes[] = {
        7 * MIB, 20 * MIB, CLAWT_ATTACHMENT_MAX_BYTES + 1
    };
    g_autoptr(ClawtWebApp) app = clawt_web_app_new(f->client);
    g_autoptr(GByteArray) post = g_byte_array_new();
    g_autoptr(GBytes) raw = NULL;
    g_autoptr(GPtrArray) sent = g_ptr_array_new_with_free_func(
        (GDestroyNotify)g_bytes_unref);
    g_autoptr(GPtrArray) files = NULL;
    g_autoptr(GPtrArray) refs = NULL;
    g_autoptr(GBytes) missing = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *typed = NULL;
    g_autofree gchar *message = NULL;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(sizes); i++) {
        g_autofree gchar *head = g_strdup_printf(
            "--XyZ\r\nContent-Disposition: form-data; name=\"file\"; "
            "filename=\"web_%u.bin\"\r\n"
            "Content-Type: application/octet-stream\r\n\r\n", i);
        GBytes *bytes = make_file(sizes[i], i + 20);

        g_ptr_array_add(sent, bytes);
        g_byte_array_append(post, (const guint8 *)head, (guint)strlen(head));
        g_byte_array_append(post, g_bytes_get_data(bytes, NULL),
                            (guint)sizes[i]);
        g_byte_array_append(post, (const guint8 *)"\r\n", 2);
    }

    g_byte_array_append(post, (const guint8 *)"--XyZ--\r\n", 9);
    raw = g_byte_array_free_to_bytes(g_steal_pointer(&post));

    files = clawt_web_composer_read("multipart/form-data; boundary=XyZ", raw,
                                    &typed, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(files->len, ==, G_N_ELEMENTS(sizes));

    message = clawt_web_body_with_files("alpha", "look", files,
                                        put_as_the_web_client, app);
    g_assert_nonnull(strstr(message, "- web_2.bin (could not be saved)"));

    refs = clawt_attachment_refs_parse(message);
    g_assert_cmpuint(refs->len, ==, 2);

    for (i = 0; i < refs->len; i++) {
        const ClawtAttachmentRef *ref = g_ptr_array_index(refs, i);
        g_autoptr(GBytes) back = NULL;

        g_assert_true(ref->daemon_copy);
        back = clawt_web_app_get_attachment(app, ref->value, NULL);
        g_assert_nonnull(back);
        g_assert_true(g_bytes_equal(back, g_ptr_array_index(sent, i)));
    }

    missing = clawt_web_app_get_attachment(app, "0a-nothing", NULL);
    g_assert_null(missing);
    g_assert_cmpstr(clawt_web_app_last_error(app), ==, "no such attachment");
}

/* ── What the daemon will hold ───────────────────────────────────── */

/* attachment.begin; the upload's id, or %NULL with @error. */
static gchar *
begin(ClawtClient *client, gint64 bytes, GError **error)
{
    JsonNode *payload = clawt_ipc_payload_new("agent", "alpha", "name", "x",
                                              NULL);
    g_autoptr(JsonNode) reply = NULL;

    json_object_set_int_member(json_node_get_object(payload), "bytes", bytes);
    reply = clawt_client_request(client, "attachment.begin", payload, error);

    return reply != NULL
        ? g_strdup(clawt_ipc_payload_string(json_node_get_object(reply),
                                            "upload"))
        : NULL;
}

/* attachment.piece with @text; whether it was taken. */
static gboolean
piece(ClawtClient *client, const gchar *upload, gint64 offset,
      const gchar *text)
{
    g_autofree gchar *encoded = g_base64_encode((const guchar *)text,
                                                strlen(text));
    JsonNode *payload = clawt_ipc_payload_new("upload", upload, "data",
                                              encoded, NULL);
    g_autoptr(JsonNode) reply = NULL;

    json_object_set_int_member(json_node_get_object(payload), "offset",
                               offset);
    reply = clawt_client_request(client, "attachment.piece", payload, NULL);

    return reply != NULL;
}

/* So many files, so many bytes, for each connection by itself. */
static void
test_unfinished_uploads_are_bounded(Fixture *f, gconstpointer data)
{
    g_autoptr(ClawtClient) other = connect_client(f->socket);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *refused = NULL;
    g_autofree gchar *theirs = NULL;
    guint i;

    for (i = 0; i < CLAWT_ATTACHMENT_MAX_UPLOADS; i++) {
        g_autofree gchar *id = begin(f->client, 10, &error);

        g_assert_no_error(error);
        g_assert_nonnull(id);
    }

    refused = begin(f->client, 10, &error);
    g_assert_null(refused);
    g_assert_nonnull(strstr(error->message, "unfinished uploads"));
    g_clear_error(&error);

    /* Somebody else is not refused for it; by size, two whole ones fit. */
    for (i = 0; i < 2; i++) {
        g_autofree gchar *id = begin(other, CLAWT_ATTACHMENT_MAX_BYTES,
                                     &error);

        g_assert_no_error(error);
        g_assert_nonnull(id);
    }

    theirs = begin(other, 1, &error);
    g_assert_null(theirs);
    g_assert_nonnull(strstr(error->message, "unfinished uploads"));
    g_assert_cmpuint(held_uploads(f), ==, CLAWT_ATTACHMENT_MAX_UPLOADS + 2);

    /* A connection that closes takes its own with it, and no others. */
    clawt_client_disconnect(other);
    run_until_held(f, CLAWT_ATTACHMENT_MAX_UPLOADS);
}

/* A piece is judged before it is kept, and by whose upload it is. */
static void
test_a_wrong_piece_drops_the_upload(Fixture *f, gconstpointer data)
{
    g_autoptr(ClawtClient) other = connect_client(f->socket);
    g_autofree gchar *gap = begin(f->client, 10, NULL);
    g_autofree gchar *over = NULL;
    g_autofree gchar *good = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    g_autoptr(JsonNode) gone = NULL;

    g_assert_true(piece(f->client, gap, 0, "01234"));
    g_assert_false(piece(f->client, gap, 6, "6789"));
    g_assert_cmpuint(held_uploads(f), ==, 0);
    g_assert_false(piece(f->client, gap, 5, "56789"));

    over = begin(f->client, 10, NULL);
    g_assert_true(piece(f->client, over, 0, "0123456"));
    g_assert_false(piece(f->client, over, 7, "789A"));
    g_assert_cmpuint(held_uploads(f), ==, 0);

    /* Another connection's is not there, and is not disturbed. */
    good = begin(f->client, 10, NULL);
    g_assert_true(piece(f->client, good, 0, "01234"));
    g_assert_false(piece(other, good, 5, "HACKD"));
    gone = clawt_client_request(other, "attachment.abort",
                                clawt_ipc_payload_new("upload", good, NULL),
                                NULL);
    g_assert_null(gone);
    g_assert_true(piece(f->client, good, 5, "56789"));
    g_assert_cmpuint(held_uploads(f), ==, 0);

    path = g_build_filename(f->dir, "exchange", "alpha", "x", NULL);
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "0123456789");

    clawt_client_disconnect(other);
}

typedef struct {
    gboolean done;
    GError  *error;
} Ended;

static void
on_ended(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Ended *ended = user_data;
    g_autoptr(JsonNode) reply = clawt_client_put_attachment_finish(
        CLAWT_CLIENT(source), result, &ended->error);

    g_assert_null(reply);
    ended->done = TRUE;
}

/* A send given up on half way leaves nothing held, and the next goes. */
static void
test_a_cancelled_send_is_forgotten(Fixture *f, gconstpointer data)
{
    g_autoptr(GBytes) large = make_file(CLAWT_ATTACHMENT_MAX_BYTES, 5);
    g_autoptr(GBytes) small = make_file(10, 6);
    g_autoptr(GCancellable) cancellable = g_cancellable_new();
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    Ended ended = { FALSE, NULL };

    clawt_client_put_attachment_async(f->client, "alpha", "large", large,
                                      cancellable, on_ended, &ended);
    run_until_held(f, 1);
    g_cancellable_cancel(cancellable);

    while (!ended.done)
        g_main_context_iteration(f->context, TRUE);

    g_assert_error(ended.error, CLAWT_ERROR, CLAWT_ERROR_CANCELLED);
    g_clear_error(&ended.error);
    run_until_held(f, 0);

    reply = clawt_client_put_attachment(f->client, "alpha", "small", small,
                                        &error);
    g_assert_no_error(error);
    assert_arrived(f, reply, small);
}

/* ── A daemon from before 0.101.0 ─────────────────────────────────── */

static JsonNode *
answer_as_an_older_daemon(JsonNode *request, gpointer user_data)
{
    const gchar *kind = clawt_ipc_frame_get_kind(request);
    JsonNode *payload;

    (void)user_data;

    if (g_strcmp0(kind, "attachment.put") == 0)
        return clawt_ipc_response_new(
            request, clawt_ipc_payload_new("host_path", "/there", NULL));

    /* It knows no `offset`, and sends the whole file whatever is asked. */
    if (g_strcmp0(kind, "attachment.get") == 0) {
        gsize size = g_str_has_prefix(
            clawt_ipc_payload_string(clawt_ipc_frame_get_payload(request),
                                     "id"), "large") ? 7 * MIB : 3 * MIB;
        g_autoptr(GBytes) bytes = make_file(size, 9);
        g_autofree gchar *encoded = g_base64_encode(
            g_bytes_get_data(bytes, NULL), size);

        payload = clawt_ipc_payload_new("name", "old", "base64", encoded,
                                        NULL);
        json_object_set_int_member(json_node_get_object(payload), "bytes",
                                   (gint64)size);
        return clawt_ipc_response_new(request, payload);
    }

    if (g_str_has_prefix(kind, "attachment.")) {
        g_autofree gchar *message = g_strdup_printf(
            "this daemon does not understand '%s'", kind);

        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                   message);
    }

    return clawt_ipc_response_new(request, NULL);
}

/*
 * A new client on an old daemon: what used to go still goes, and what
 * never did is refused at once, saying what would.
 */
static void
test_an_older_daemon_is_told_apart(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-older-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "d.sock", NULL);
    g_autoptr(ClawtIpcServer) server = clawt_ipc_server_new(path);
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GBytes) fits = make_file(CLAWT_ATTACHMENT_FRAME_BYTES, 1);
    g_autoptr(GBytes) large = make_file(CLAWT_ATTACHMENT_FRAME_BYTES + 1, 1);
    g_autoptr(GBytes) sent = make_file(3 * MIB, 9);
    g_autoptr(GBytes) back = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;

    alarm(60);
    clawt_ipc_server_set_handler(server, answer_as_an_older_daemon, NULL,
                                 NULL);
    g_assert_true(clawt_ipc_server_start(server, NULL));
    client = connect_client(path);

    reply = clawt_client_put_attachment(client, "alpha", "fits", fits,
                                        &error);
    g_assert_no_error(error);
    g_clear_pointer(&reply, json_node_unref);

    reply = clawt_client_put_attachment(client, "alpha", "large", large,
                                        &error);
    g_assert_null(reply);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
    g_assert_nonnull(strstr(error->message, "older than 0.101.0"));
    g_clear_error(&error);

    back = clawt_client_get_attachment(client, "small", NULL, &error);
    g_assert_no_error(error);
    g_assert_true(g_bytes_equal(back, sent));
    g_clear_pointer(&back, g_bytes_unref);

    back = clawt_client_get_attachment(client, "large", NULL, &error);
    g_assert_null(back);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);
    g_assert_nonnull(strstr(error->message, "older than 0.101.0"));

    clawt_client_disconnect(client);
    clawt_ipc_server_stop(server);

    while (g_main_context_iteration(NULL, FALSE))
        ;

    clawt_test_remove_tree(dir);
    alarm(0);
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);

#define ADD(path, func)                                                     \
    g_test_add("/attachment-transfer/" path, Fixture, NULL, fixture_setup, \
               func, fixture_teardown)

    ADD("every-allowed-size-arrives", test_every_allowed_size_arrives);
    ADD("over-the-limit-is-refused", test_over_the_limit_is_refused);
    ADD("several-files-at-once", test_several_files_at_once);
    ADD("an-agents-large-file-is-read", test_an_agents_large_file_is_read);
    ADD("web-composer", test_the_web_composer_sends_large_files);
    ADD("unfinished-uploads-are-bounded",
        test_unfinished_uploads_are_bounded);
    ADD("a-wrong-piece-drops-the-upload",
        test_a_wrong_piece_drops_the_upload);
    ADD("a-cancelled-send-is-forgotten", test_a_cancelled_send_is_forgotten);
    ADD("a-thousand-of-one-name", test_a_thousand_of_one_name);
    ADD("files-of-one-name-are-kept-apart",
        test_files_of_one_name_are_kept_apart);
    ADD("a-removed-file-is-removed-everywhere",
        test_a_removed_file_is_removed_everywhere);
    ADD("another-agents-copy-stays", test_another_agents_copy_stays);
    ADD("unnamed-copies-are-swept", test_unnamed_copies_are_swept);
    g_test_add_func("/attachment-transfer/an-older-daemon-is-told-apart",
                    test_an_older_daemon_is_told_apart);

    return g_test_run();
}
