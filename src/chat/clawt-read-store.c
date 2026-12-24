/*
 * clawt-read-store.c - How far the operator has read, per conversation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <sqlite3.h>

#include "clawtilla.h"
#include "chat/clawt-read-store.h"
#include "clawt-store-writer.h"

/*
 * One row per room.  `updated_at` is not read by anything yet; it is
 * there so a question like "when did I last open this" can be answered
 * later without a migration, and it costs one integer per conversation.
 */
static const gchar *SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS read_marks ("
    "  room TEXT PRIMARY KEY,"
    "  last_id TEXT,"
    "  last_ts INTEGER NOT NULL DEFAULT 0,"
    "  updated_at INTEGER NOT NULL DEFAULT 0"
    ");";

/* One room's mark, as the store holds it in memory. */
typedef struct {
    gchar  *last_id;
    gint64  last_ts;
} ReadMark;

static void
read_mark_free(gpointer data)
{
    ReadMark *mark = data;

    g_free(mark->last_id);
    g_free(mark);
}

struct _ClawtReadStore {
    GObject   parent_instance;
    sqlite3  *db;
    gchar    *path;
    gboolean  created;

    /*
     * Every mark, read once when the store opens (VENTURE #416).  A get
     * answers from here and a set changes it here, then writes the file
     * on the store writer: the rooms' badges are asked about every time
     * a client draws a list, and each was a SQLite read on the daemon's
     * context, each mark moved a write.  The connection is the writer's
     * after the open.
     */
    GHashTable *marks;   /* room id -> ReadMark * */
};

G_DEFINE_FINAL_TYPE(ClawtReadStore, clawt_read_store, G_TYPE_OBJECT)

static void
set_sqlite_error(GError **error, sqlite3 *db, const gchar *what)
{
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                "%s: %s", what, sqlite3_errmsg(db));
}

/* On the writer: the file's last job. */
static void
read_file_close(gpointer data)
{
    /* _v2: see the comment in the dispose below */
    sqlite3_close_v2(data);
}

static void
clawt_read_store_dispose(GObject *object)
{
    ClawtReadStore *self = CLAWT_READ_STORE(object);

    /*
     * _v2, as the handoff store does: the plain close refuses with
     * SQLITE_BUSY while a statement is outstanding and leaves the
     * connection allocated.
     */
    /*
     * Closed on the store writer, behind every mark still queued, and
     * waited for (VENTURE #416): a store opened again on the same file
     * then reads every mark this one set, as it did when each set was
     * written where it was made.
     */
    if (self->db != NULL) {
        clawt_store_writer_push(read_file_close, g_steal_pointer(&self->db),
                                NULL);
        if (!clawt_store_writer_is_current())
            clawt_store_writer_flush();
    }

    g_clear_pointer(&self->path, g_free);

    G_OBJECT_CLASS(clawt_read_store_parent_class)->dispose(object);
}

static void
clawt_read_store_finalize(GObject *object)
{
    ClawtReadStore *self = CLAWT_READ_STORE(object);

    g_clear_pointer(&self->marks, g_hash_table_unref);

    G_OBJECT_CLASS(clawt_read_store_parent_class)->finalize(object);
}

static void
clawt_read_store_class_init(ClawtReadStoreClass *klass)
{
    G_OBJECT_CLASS(klass)->dispose = clawt_read_store_dispose;
    G_OBJECT_CLASS(klass)->finalize = clawt_read_store_finalize;
}


static void
clawt_read_store_init(ClawtReadStore *self)
{
    self->marks = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        read_mark_free);
}

/* Every mark in the file, into memory.  At open, before any job runs. */
static void
load_marks(ClawtReadStore *self)
{
    sqlite3_stmt *stmt = NULL;

    if (sqlite3_prepare_v2(self->db,
                           "SELECT room, last_id, last_ts FROM read_marks",
                           -1, &stmt, NULL) != SQLITE_OK)
        return;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ReadMark *mark = g_new0(ReadMark, 1);

        if (sqlite3_column_type(stmt, 1) != SQLITE_NULL)
            mark->last_id = g_strdup(
                (const gchar *)sqlite3_column_text(stmt, 1));
        mark->last_ts = (gint64)sqlite3_column_int64(stmt, 2);
        g_hash_table_replace(self->marks,
                             g_strdup((const gchar *)sqlite3_column_text(stmt,
                                                                        0)),
                             mark);
    }

    sqlite3_finalize(stmt);
}

ClawtReadStore *
clawt_read_store_new(const gchar *path, GError **error)
{
    g_autoptr(ClawtReadStore) self = NULL;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(path != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_READ_STORE, NULL);
    self->path = g_strdup(path);

    dir = g_path_get_dirname(path);

    if (!clawt_ensure_dir(dir, 0700, error))
        return NULL;

    /*
     * Asked before sqlite3_open(), which creates the file -- afterwards
     * every open looks like one that found it.
     */
    self->created = !g_file_test(path, G_FILE_TEST_EXISTS);

    if (sqlite3_open(path, &self->db) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not open the read store: %s",
                    sqlite3_errmsg(self->db));

        /* sqlite3_open leaves a handle even on failure; dispose closes it. */
        return NULL;
    }

    /*
     * Written on the daemon's main loop, so a write must not wait on the
     * disk: WAL with synchronous=NORMAL appends a commit to the log and
     * syncs only at a checkpoint, as the task store and the mailbox
     * already do.  At SQLite's defaults every write fsync()ed a rollback
     * journal and the database, and on a saturated disk one fsync held
     * the loop -- and the control socket's accept -- for tens of seconds
     * (tests/test-store-sync.c).  A power cut can lose the last commits;
     * it cannot corrupt the file.
     */
    sqlite3_exec(self->db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
    sqlite3_exec(self->db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL);

    if (sqlite3_exec(self->db, SCHEMA_SQL, NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "creating the read schema");
        return NULL;
    }

    load_marks(self);

    return g_steal_pointer(&self);
}

gboolean
clawt_read_store_was_created(ClawtReadStore *self)
{
    g_return_val_if_fail(CLAWT_IS_READ_STORE(self), FALSE);

    return self->created;
}

gboolean
clawt_read_store_get(ClawtReadStore *self,
                     const gchar    *room_id,
                     gchar         **out_last_id,
                     gint64         *out_last_ts)
{
    ReadMark *mark;

    if (out_last_id != NULL)
        *out_last_id = NULL;

    if (out_last_ts != NULL)
        *out_last_ts = 0;

    g_return_val_if_fail(CLAWT_IS_READ_STORE(self), FALSE);

    if (room_id == NULL)
        return FALSE;

    mark = g_hash_table_lookup(self->marks, room_id);
    if (mark == NULL)
        return FALSE;

    if (out_last_id != NULL)
        *out_last_id = g_strdup(mark->last_id);

    if (out_last_ts != NULL)
        *out_last_ts = mark->last_ts;

    return TRUE;
}

/* One mark for the file, written on the store writer. */
typedef struct {
    sqlite3        *db;        /* closed by a job pushed after this one */
    gchar          *room_id;
    gchar          *last_id;
    gint64          last_ts;
    gint64          updated_at;
} MarkWrite;

static void
mark_write_free(gpointer data)
{
    MarkWrite *write = data;

    g_free(write->room_id);
    g_free(write->last_id);
    g_free(write);
}

static void
mark_write_run(gpointer data)
{
    MarkWrite *write = data;
    sqlite3 *db = write->db;
    sqlite3_stmt *stmt = NULL;
    gint rc;

    if (db == NULL)
        return;

    if (sqlite3_prepare_v2(db,
                           "INSERT INTO read_marks"
                           " (room, last_id, last_ts, updated_at)"
                           " VALUES (?1, ?2, ?3, ?4)"
                           " ON CONFLICT(room) DO UPDATE SET"
                           "  last_id = excluded.last_id,"
                           "  last_ts = excluded.last_ts,"
                           "  updated_at = excluded.updated_at",
                           -1, &stmt, NULL) != SQLITE_OK) {
        g_warning("read marks: %s's mark was not written: %s",
                  write->room_id, sqlite3_errmsg(db));
        return;
    }

    sqlite3_bind_text(stmt, 1, write->room_id, -1, SQLITE_STATIC);

    if (write->last_id != NULL)
        sqlite3_bind_text(stmt, 2, write->last_id, -1, SQLITE_STATIC);
    else
        sqlite3_bind_null(stmt, 2);

    sqlite3_bind_int64(stmt, 3, (sqlite3_int64)write->last_ts);
    sqlite3_bind_int64(stmt, 4, (sqlite3_int64)write->updated_at);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE)
        g_warning("read marks: %s's mark was not written: %s",
                  write->room_id, sqlite3_errmsg(db));
}

gboolean
clawt_read_store_set(ClawtReadStore *self,
                     const gchar    *room_id,
                     const gchar    *last_id,
                     gint64          last_ts,
                     GError        **error)
{
    ReadMark *mark;
    MarkWrite *write;

    g_return_val_if_fail(CLAWT_IS_READ_STORE(self), FALSE);

    if (room_id == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "which room has been read?");
        return FALSE;
    }

    mark = g_new0(ReadMark, 1);
    mark->last_id = g_strdup(last_id);
    mark->last_ts = last_ts;
    g_hash_table_replace(self->marks, g_strdup(room_id), mark);

    /* the file after, in the order the marks moved */
    write = g_new0(MarkWrite, 1);
    write->db = self->db;
    write->room_id = g_strdup(room_id);
    write->last_id = g_strdup(last_id);
    write->last_ts = last_ts;
    write->updated_at = g_get_real_time() / G_USEC_PER_SEC;
    clawt_store_writer_push(mark_write_run, write, mark_write_free);

    return TRUE;
}

static void
mark_drop_run(gpointer data)
{
    MarkWrite *write = data;
    sqlite3_stmt *stmt = NULL;

    if (write->db == NULL ||
        sqlite3_prepare_v2(write->db, "DELETE FROM read_marks WHERE room = ?1",
                           -1, &stmt, NULL) != SQLITE_OK)
        return;

    sqlite3_bind_text(stmt, 1, write->room_id, -1, SQLITE_STATIC);

    if (sqlite3_step(stmt) != SQLITE_DONE)
        g_warning("read marks: %s's mark was not dropped: %s",
                  write->room_id, sqlite3_errmsg(write->db));

    sqlite3_finalize(stmt);
}

guint
clawt_read_store_rename_agent(ClawtReadStore *self, const gchar *from,
                              const gchar *to)
{
    g_autoptr(GList) rooms = NULL;
    GList *l;
    guint renamed = 0;

    g_return_val_if_fail(CLAWT_IS_READ_STORE(self), 0);
    g_return_val_if_fail(from != NULL && to != NULL, 0);

    rooms = g_hash_table_get_keys(self->marks);

    for (l = rooms; l != NULL; l = l->next) {
        g_autofree gchar *room = clawt_room_id_rename_agent(l->data, from,
                                                            to);
        ReadMark *mark;
        MarkWrite *drop;

        if (room == NULL)
            continue;

        mark = g_hash_table_lookup(self->marks, l->data);
        clawt_read_store_set(self, room, mark->last_id, mark->last_ts, NULL);

        drop = g_new0(MarkWrite, 1);
        drop->db = self->db;
        drop->room_id = g_strdup(l->data);
        clawt_store_writer_push(mark_drop_run, drop, mark_write_free);

        g_hash_table_remove(self->marks, l->data);
        renamed++;
    }

    return renamed;
}

guint
clawt_read_store_count(ClawtReadStore *self)
{
    g_return_val_if_fail(CLAWT_IS_READ_STORE(self), 0);

    return g_hash_table_size(self->marks);
}
