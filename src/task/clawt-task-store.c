/*
 * clawt-task-store.c - Every task, and every problem report, on disk
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <sqlite3.h>

#include "clawtilla.h"
#include "task/clawt-task-store.h"

/*
 * The indexed columns are for finding rows; `data` is what is restored.
 * `finished_at` is 0 for a task that has not finished, which is what
 * "live" means to db_load_live() and why pruning can never
 * reach one.
 */
static const gchar *SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS tasks ("
    "  id TEXT PRIMARY KEY,"
    "  state INTEGER NOT NULL,"
    "  assignee TEXT,"
    "  origin TEXT,"
    "  parent_id TEXT,"
    "  title TEXT,"
    "  created_at INTEGER NOT NULL,"
    "  finished_at INTEGER NOT NULL DEFAULT 0,"
    "  data TEXT NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS tasks_created ON tasks(created_at);"
    "CREATE INDEX IF NOT EXISTS tasks_finished ON tasks(finished_at);"
    "CREATE INDEX IF NOT EXISTS tasks_assignee ON tasks(assignee, created_at);"
    "CREATE INDEX IF NOT EXISTS tasks_origin ON tasks(origin, created_at);"
    "CREATE INDEX IF NOT EXISTS tasks_parent ON tasks(parent_id);"
    "CREATE TABLE IF NOT EXISTS task_journal ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  task_id TEXT NOT NULL,"
    "  at INTEGER NOT NULL,"
    "  state INTEGER NOT NULL,"
    "  what TEXT"
    ");"
    "CREATE INDEX IF NOT EXISTS task_journal_task ON task_journal(task_id, id);"
    "CREATE TABLE IF NOT EXISTS task_notes ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  task_id TEXT NOT NULL,"
    "  at INTEGER NOT NULL,"
    "  author TEXT,"
    "  kind TEXT NOT NULL,"
    "  body TEXT NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS task_notes_task ON task_notes(task_id, id);"
    "CREATE TABLE IF NOT EXISTS task_links ("
    "  blocker TEXT NOT NULL,"
    "  blocked TEXT NOT NULL,"
    "  created_at INTEGER NOT NULL,"
    "  PRIMARY KEY (blocker, blocked)"
    ");"
    "CREATE INDEX IF NOT EXISTS task_links_blocked ON task_links(blocked);"
    "CREATE TABLE IF NOT EXISTS held_deliveries ("
    "  task_id TEXT PRIMARY KEY,"
    "  data TEXT NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS incidents ("
    "  id TEXT PRIMARY KEY,"
    "  opened_at INTEGER NOT NULL,"
    "  data TEXT NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS incidents_opened ON incidents(opened_at);"
    /*
     * The VENTURE mirror's side (0.44.0).  The outbox is written in the
     * same transaction as the change it reports, so a crash between
     * "the task moved" and "VENTURE must hear of it" cannot happen; the
     * mirror only ever reads it.  `state` 0 is queued, 2 is dead.  A
     * task's `sync` row is coalesced -- one queued row per task, its
     * `gen` bumped by every later change -- while each note is its own
     * row, in order.
     */
    "CREATE TABLE IF NOT EXISTS venture_outbox ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  task_id TEXT NOT NULL,"
    "  kind TEXT NOT NULL,"
    "  note_id INTEGER NOT NULL DEFAULT 0,"
    "  created_at INTEGER NOT NULL,"
    "  next_at INTEGER NOT NULL,"
    "  attempts INTEGER NOT NULL DEFAULT 0,"
    "  gen INTEGER NOT NULL DEFAULT 1,"
    "  state INTEGER NOT NULL DEFAULT 0,"
    "  error TEXT"
    ");"
    "CREATE UNIQUE INDEX IF NOT EXISTS venture_outbox_queued "
    "  ON venture_outbox(task_id, kind, note_id) WHERE state = 0;"
    "CREATE INDEX IF NOT EXISTS venture_outbox_task "
    "  ON venture_outbox(task_id, id);"
    "CREATE TABLE IF NOT EXISTS venture_refs ("
    "  task_id TEXT PRIMARY KEY,"
    "  instance TEXT,"
    "  ticket_id INTEGER NOT NULL DEFAULT 0,"
    "  organization_id INTEGER NOT NULL DEFAULT 0,"
    "  version INTEGER NOT NULL DEFAULT 0,"
    "  snapshot TEXT,"
    "  state TEXT NOT NULL,"
    "  reason TEXT,"
    "  url TEXT,"
    "  updated_at INTEGER NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS venture_note_refs ("
    "  note_id INTEGER PRIMARY KEY,"
    "  task_id TEXT NOT NULL,"
    "  comment_id INTEGER NOT NULL"
    ");"
    /* Where the reverse poll got to, per account (0.45.0). */
    "CREATE TABLE IF NOT EXISTS venture_cursors ("
    "  key TEXT PRIMARY KEY,"
    "  value TEXT NOT NULL"
    ");"
    /*
     * Each team's SELinux MCS level (0.78.0): picked once, the first time
     * one of the team's containers is created, and kept for good so the
     * team's containers can always read what each of them writes into a
     * shared folder.  UNIQUE on the level, so two teams can never be
     * handed one pair however the allocation is raced.
     */
    "CREATE TABLE IF NOT EXISTS team_selinux_levels ("
    "  team TEXT PRIMARY KEY,"
    "  level TEXT NOT NULL UNIQUE,"
    "  created_at INTEGER NOT NULL"
    ");"
    /*
     * Conditional-routine state (0.78.0).  A check's edge, its for-N
     * counters and its daily cap live here rather than in routines.yaml,
     * so a restart does not wake the agent again for a condition that
     * was already true.  The log is one row per check, pruned to the
     * newest 200 per routine.
     */
    "CREATE TABLE IF NOT EXISTS condition_state ("
    "  owner TEXT PRIMARY KEY,"
    "  was_true INTEGER NOT NULL DEFAULT 0,"
    "  consecutive_errors INTEGER NOT NULL DEFAULT 0,"
    "  incident_open INTEGER NOT NULL DEFAULT 0,"
    "  fires_day TEXT,"
    "  fires_count INTEGER NOT NULL DEFAULT 0,"
    "  last_fire_us INTEGER NOT NULL DEFAULT 0,"
    "  once_fired INTEGER NOT NULL DEFAULT 0,"
    "  last_check_us INTEGER NOT NULL DEFAULT 0,"
    "  leaf_json TEXT NOT NULL DEFAULT '{}',"
    "  updated_us INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE TABLE IF NOT EXISTS condition_log ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  owner TEXT NOT NULL,"
    "  at_us INTEGER NOT NULL,"
    "  result TEXT NOT NULL,"
    "  fired INTEGER NOT NULL,"
    "  suppress TEXT,"
    "  detail TEXT NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS condition_log_owner "
    "  ON condition_log(owner, id);";

/*
 * The store's thread (VENTURE #242).
 *
 * Every statement runs on one thread of the store's own, never on the
 * caller's: the daemon calls in from its main loop, and a write that
 * waits on the disk there -- an fsync, a checkpoint, a lock another
 * process holds -- stops every client, every link and every timer for as
 * long.  One thread, so the jobs run in the order they were queued: a
 * read queued after a write sees it, and two writes to one row land in
 * the order they were made.
 *
 * What a caller needs answered at once is kept in memory instead, on the
 * caller's thread, loaded once when the store opens: the links between
 * tasks, held deliveries, the VENTURE mirror's refs, cursors and comment
 * ids, the teams' SELinux levels and the conditional routines' state and
 * recent log.  A write updates that copy first and queues the row, so
 * the next question sees the change.  Everything else -- a task that has
 * left memory, a history page, a journal, the notes -- is read with an
 * _async() call that answers on the store's main context.
 *
 * The blocking forms of those reads remain for the two callers that may
 * wait: opening (before the daemon serves anything) and tests and
 * in-process callers that have no loop to come back on.  They wait for
 * the store's thread to answer; they never touch the database from the
 * calling thread.
 */
struct _ClawtTaskStore {
    GObject  parent_instance;
    sqlite3 *db;         /* the store thread's alone once opened */
    gchar   *path;
    gboolean mirror;     /* write outbox rows (the VENTURE mirror is on) */

    /* nullable: the tasks that never get a row (rehearsals, #148) */
    ClawtTaskStoreMirrorSkipFunc mirror_skip;
    gpointer                     mirror_skip_data;
    GDestroyNotify               mirror_skip_destroy;

    GThreadPool  *pool;      /* one thread, jobs in order */
    GMainContext *context;   /* nullable: where async answers arrive */
    GMutex        lock;      /* guards pending, the sync jobs' done */
    GCond         changed;
    guint         pending;   /* jobs queued and not yet finished */
    guint         delay_ms;  /* tests: every job waits this long first */
    guint         failures;  /* queued writes that failed */

    /*
     * Writes the disk would not take, oldest first (VENTURE #1023).  The
     * queue and the time of the write being made are the store thread's
     * alone; the count and the reason are what others read, under lock.
     */
    GQueue        backlog;       /* StoreJob, owned */
    gint64        writing_at;    /* when the running write was asked for */
    guint         unsaved;       /* the backlog's length */
    gchar        *unsaved_why;   /* nullable: why the oldest is refused */
    GSource      *retry;         /* nullable: the next attempt's timer */
    GSource      *announce;      /* nullable: ::unsaved-changed, queued */

    /* The caller's copies (caller's thread only). */
    GHashTable *open_tasks;      /* id -> TRUE: rows with finished_at 0 */
    GHashTable *blockers;        /* blocked -> GPtrArray of blocker ids */
    GHashTable *dependents;      /* blocker -> GPtrArray of blocked ids */
    GHashTable *deliveries;      /* task id -> delivery JSON text */
    GHashTable *refs;            /* task id -> ClawtVentureRef */
    GHashTable *note_refs;       /* note id (gint64 *) -> comment id */
    GHashTable *cursors;         /* key -> value */
    GHashTable *selinux;         /* team -> level */
    GHashTable *conditions;      /* owner -> JsonObject */
    GHashTable *condition_logs;  /* owner -> GPtrArray of rows, oldest first */
    gint64      next_note_id;
};

static void store_start_thread(ClawtTaskStore *self);

enum {
    SIGNAL_UNSAVED_CHANGED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

/* How long the store waits between two attempts at a refused write. */
#define RETRY_SECONDS (15)

/*
 * SQLite's code for the last error set_sqlite_error() reported on this
 * thread.  What decides whether a refused write is kept is the reason,
 * and by the time the job has returned a ROLLBACK has replaced it on the
 * connection and the message is only words.
 */
static GPrivate last_code;

static void set_sqlite_error(GError **error, sqlite3 *db, const gchar *what);

/*
 * When the write now running was asked for, in seconds.  A write that
 * waited out a full disk is stamped with the time of the change, not of
 * the attempt that landed.
 */
static gint64
write_time(ClawtTaskStore *self)
{
    return (self->writing_at > 0 ? self->writing_at : g_get_real_time())
           / G_USEC_PER_SEC;
}

/* Whether a row is queued for @task_id: the mirror is on and wants it. */
static gboolean
mirrors(ClawtTaskStore *self, const gchar *task_id)
{
    if (!self->mirror)
        return FALSE;

    return self->mirror_skip == NULL ||
           !self->mirror_skip(task_id, self->mirror_skip_data);
}

/*
 * One outbox row for @task_id: a coalesced `sync` (@note_id 0) or one
 * note.  Inside the caller's transaction.  A queued row already there
 * has its generation bumped and is made due now, so a change made while
 * the mirror is sending the previous one is not lost.
 */
static gboolean
outbox_add(ClawtTaskStore *self, const gchar *task_id, const gchar *kind,
           gint64 note_id, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    gboolean ok;

    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO venture_outbox "
            "  (task_id, kind, note_id, created_at, next_at) "
            "VALUES (?, ?, ?, ?, ?) "
            "ON CONFLICT(task_id, kind, note_id) WHERE state = 0 "
            "DO UPDATE SET gen = gen + 1, next_at = MIN(next_at, excluded.next_at)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing an outbox row");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, kind, -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 3, note_id);
    sqlite3_bind_int64(stmt, 4, now);
    sqlite3_bind_int64(stmt, 5, now);

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "adding an outbox row");

    sqlite3_finalize(stmt);
    return ok;
}

G_DEFINE_FINAL_TYPE(ClawtTaskStore, clawt_task_store, G_TYPE_OBJECT)

static void
set_sqlite_error(GError **error, sqlite3 *db, const gchar *what)
{
    g_private_set(&last_code, GINT_TO_POINTER(sqlite3_errcode(db) & 0xff));
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                "%s: %s", what, sqlite3_errmsg(db));
}

static gint64
now_seconds(void)
{
    return g_get_real_time() / G_USEC_PER_SEC;
}

/* Whether @table has @column, from its own description. */
static gboolean
has_column(ClawtTaskStore *self, const gchar *table, const gchar *column)
{
    g_autofree gchar *sql = g_strdup_printf("PRAGMA table_info(%s)", table);
    sqlite3_stmt *stmt = NULL;
    gboolean found = FALSE;

    if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (g_strcmp0((const gchar *)sqlite3_column_text(stmt, 1),
                      column) == 0)
            found = TRUE;
    }

    sqlite3_finalize(stmt);

    return found;
}

ClawtTaskStore *
clawt_task_store_new(const gchar *path, GError **error)
{
    g_autoptr(ClawtTaskStore) self = NULL;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(path != NULL, NULL);

    dir = g_path_get_dirname(path);

    if (!clawt_ensure_dir(dir, 0700, error))
        return NULL;

    self = g_object_new(CLAWT_TYPE_TASK_STORE, NULL);
    self->path = g_strdup(path);

    if (sqlite3_open(path, &self->db) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "opening the task store");
        return NULL;
    }

    /*
     * WAL, because the daemon writes on every task transition while a
     * client's history page reads: a reader must not wait on a writer,
     * and a writer must not wait on a long list.
     */
    sqlite3_busy_timeout(self->db, 2000);
    sqlite3_exec(self->db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
    sqlite3_exec(self->db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL);

    if (sqlite3_exec(self->db, SCHEMA_SQL, NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "creating the task store's tables");
        return NULL;
    }

    /*
     * Columns added after the table first shipped: a store written by an
     * older daemon gets them now, empty, and is filled in as its tasks
     * are next saved.  `project` (0.40.0) is what a project's month of
     * spend is summed over.
     */
    if (!has_column(self, "tasks", "project") &&
        sqlite3_exec(self->db, "ALTER TABLE tasks ADD COLUMN project TEXT;",
                     NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "adding tasks.project");
        return NULL;
    }

    /*
     * venture_refs.organization_id: which VENTURE organization a ticket
     * is in, so its link can switch the browser to it.  Old rows get 0
     * (not known).
     */
    if (!has_column(self, "venture_refs", "organization_id") &&
        sqlite3_exec(self->db,
                     "ALTER TABLE venture_refs ADD COLUMN organization_id "
                     "INTEGER NOT NULL DEFAULT 0;",
                     NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "adding venture_refs.organization_id");
        return NULL;
    }

    /*
     * Links stored before VENTURE's record pages were known point at the
     * board, <base>/tickets/<id>; the record is <base>/e/ticket/<id>.
     * Rewritten in place, keeping whatever base the row held.  Idempotent:
     * a rewritten url no longer ends in /tickets/<id>.  The organization
     * of an old row is not known, so it gets the bare page.
     */
    sqlite3_exec(self->db,
                 "UPDATE venture_refs SET url = "
                 "  substr(url, 1, length(url) - length('/tickets/' || ticket_id)) "
                 "  || '/e/ticket/' || ticket_id "
                 "WHERE ticket_id > 0 AND url IS NOT NULL "
                 "  AND length(url) > length('/tickets/' || ticket_id) "
                 "  AND substr(url, -length('/tickets/' || ticket_id)) "
                 "      = '/tickets/' || ticket_id;",
                 NULL, NULL, NULL);

    sqlite3_exec(self->db,
                 "CREATE INDEX IF NOT EXISTS tasks_project "
                 "ON tasks(project, created_at);", NULL, NULL, NULL);

    /*
     * From here on the connection is the store thread's alone, and the
     * caller's copies are read from it once, before anything is served.
     */
    store_start_thread(self);

    return (ClawtTaskStore *)g_steal_pointer(&self);
}

const gchar *
clawt_task_store_get_path(ClawtTaskStore *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return self->path;
}

/*
 * The state the row says the task is in, or -1 when there is no row.
 * Read inside the save's transaction, which is what decides whether this
 * save is an event in the task's history.
 */
static gint
stored_state(ClawtTaskStore *self, const gchar *task_id)
{
    sqlite3_stmt *stmt = NULL;
    gint state = -1;

    if (sqlite3_prepare_v2(self->db, "SELECT state FROM tasks WHERE id = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return -1;

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        state = sqlite3_column_int(stmt, 0);

    sqlite3_finalize(stmt);
    return state;
}

static gboolean
exec(ClawtTaskStore *self, const gchar *sql, GError **error)
{
    if (sqlite3_exec(self->db, sql, NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, sql);
        return FALSE;
    }

    return TRUE;
}

static gboolean
db_save(ClawtTaskStore  *self,
        ClawtTask       *task,
        const gchar     *what,
        gboolean         mirror,
        GError         **error)
{
    g_autoptr(JsonNode) node = NULL;
    g_autofree gchar *data = NULL;
    sqlite3_stmt *stmt = NULL;
    const gchar *task_id;
    gint before;
    gint state;
    gboolean ok = FALSE;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(task != NULL, FALSE);

    task_id = clawt_task_get_id(task);
    state = (gint)clawt_task_get_state(task);
    node = clawt_task_to_json(task);
    data = json_to_string(node, FALSE);

    /*
     * One transaction for the row and its journal entry: a history that
     * says a task moved and a row that says it did not, or the other way
     * round, is worse than either alone.
     */
    if (!exec(self, "BEGIN IMMEDIATE", error))
        return FALSE;

    before = stored_state(self, task_id);

    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO tasks (id, state, assignee, origin, parent_id, "
            "  title, created_at, finished_at, data, project) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(id) DO UPDATE SET state = excluded.state, "
            "  assignee = excluded.assignee, origin = excluded.origin, "
            "  parent_id = excluded.parent_id, title = excluded.title, "
            "  finished_at = excluded.finished_at, data = excluded.data, "
            "  project = excluded.project",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing a task save");
        goto out;
    }

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, state);
    sqlite3_bind_text(stmt, 3, clawt_task_get_assignee(task), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, clawt_task_get_origin(task), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, clawt_task_get_parent_id(task), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, clawt_task_get_title(task), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 7, clawt_task_get_created_at(task));
    sqlite3_bind_int64(stmt, 8, clawt_task_get_finished_at(task));
    sqlite3_bind_text(stmt, 9, data, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 10, clawt_task_get_project(task), -1,
                      SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "saving a task");
        goto out;
    }

    g_clear_pointer(&stmt, sqlite3_finalize);

    if (before != state || what != NULL) {
        if (sqlite3_prepare_v2(self->db,
                "INSERT INTO task_journal (task_id, at, state, what) "
                "VALUES (?, ?, ?, ?)", -1, &stmt, NULL) != SQLITE_OK) {
            set_sqlite_error(error, self->db, "preparing a journal row");
            goto out;
        }

        sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, write_time(self));
        sqlite3_bind_int(stmt, 3, state);
        sqlite3_bind_text(stmt, 4, what, -1, SQLITE_TRANSIENT);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            set_sqlite_error(error, self->db, "adding a journal row");
            goto out;
        }
    }

    g_clear_pointer(&stmt, sqlite3_finalize);

    if (mirror && !outbox_add(self, task_id, "sync", 0, error))
        goto out;

    ok = TRUE;

out:
    g_clear_pointer(&stmt, sqlite3_finalize);

    if (ok)
        ok = exec(self, "COMMIT", error);
    else
        sqlite3_exec(self->db, "ROLLBACK", NULL, NULL, NULL);

    return ok;
}

/*
 * A row's `data`, back into a task.  NULL with a warning naming the row
 * when it cannot be read, so one damaged row costs that task and not the
 * list it was in.
 */
static gboolean
db_add_journal(ClawtTaskStore  *self,
                             const gchar     *task_id,
                             ClawtTaskState   state,
                             const gchar     *what,
                             GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(task_id != NULL, FALSE);

    /*
     * The journal row alone: no task row is rewritten and no mirror
     * outbox row queued, because nothing a mirror shows has changed.
     * One statement, so it needs no transaction of its own.
     */
    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO task_journal (task_id, at, state, what) "
            "VALUES (?, ?, ?, ?)", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing a journal row");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, write_time(self));
    sqlite3_bind_int(stmt, 3, (gint)state);
    sqlite3_bind_text(stmt, 4, what, -1, SQLITE_TRANSIENT);

    ok = sqlite3_step(stmt) == SQLITE_DONE;
    if (!ok)
        set_sqlite_error(error, self->db, "adding a journal row");

    sqlite3_finalize(stmt);
    return ok;
}

/* A stored task, or NULL with @error always set. */
static ClawtTask *
task_from_text(const gchar *data, GError **error)
{
    g_autoptr(JsonNode) node = NULL;
    g_autoptr(GError) local = NULL;

    node = json_from_string(data != NULL ? data : "", &local);

    if (node == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "not readable JSON: %s",
                    local != NULL ? local->message : "empty");
        return NULL;
    }

    return clawt_task_new_from_json(node, error);
}

/* The same, for a caller with nobody to tell: a warning and NULL. */
static ClawtTask *
task_from_text_or_warn(const gchar *task_id, const gchar *data)
{
    g_autoptr(GError) error = NULL;
    ClawtTask *task = task_from_text(data, &error);

    if (task == NULL)
        g_warning("task store: task %s cannot be restored (%s); skipping it",
                  task_id != NULL ? task_id : "(unnamed)", error->message);

    return task;
}

/* Every row a prepared statement yields, as tasks, in its order. */
static GPtrArray *
collect_tasks(sqlite3_stmt *stmt)
{
    GPtrArray *tasks = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_task_free);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ClawtTask *task = task_from_text_or_warn(
            (const gchar *)sqlite3_column_text(stmt, 0),
            (const gchar *)sqlite3_column_text(stmt, 1));

        if (task != NULL)
            g_ptr_array_add(tasks, task);
    }

    return tasks;
}

static ClawtTask *
db_get(ClawtTaskStore *self, const gchar *task_id)
{
    sqlite3_stmt *stmt = NULL;
    ClawtTask *task = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    if (task_id == NULL)
        return NULL;

    if (sqlite3_prepare_v2(self->db, "SELECT id, data FROM tasks WHERE id = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        task = task_from_text_or_warn(
            (const gchar *)sqlite3_column_text(stmt, 0),
            (const gchar *)sqlite3_column_text(stmt, 1));

    sqlite3_finalize(stmt);
    return task;
}

/*
 * The best-of groups nobody has decided.  Looked for in the stored object,
 * which has no column for it: a quote inside a prompt is stored escaped,
 * so this is the member and never somebody's words.
 */
#define UNDECIDED_GROUPS \
    "SELECT id FROM tasks WHERE finished_at = 0" \
    " AND instr(data, '\"best_of\":true') > 0"

static GPtrArray *
db_load_live(ClawtTaskStore  *self,
                           gint64           finished_since,
                           GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    GPtrArray *tasks;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    /*
     * rowid breaks ties, because timestamps are whole seconds and a
     * fan-out creates several tasks in one: the order they were made is
     * what "oldest first" means.
     */
    /*
     * And every ancestor of a task still open, however long ago it
     * finished.  Only the last day's finished tasks were read, so a live
     * child under a parent that finished before that came back with a
     * parent the manager did not have: the cancel cascade and the tree's
     * depth stopped at it, and its settle notice went nowhere (VENTURE
     * #829).
     *
     * And every task an open one waits for: a blocker that failed still
     * holds what is after it, and one the manager does not have reads as
     * one that holds nothing (VENTURE #998).
     *
     * And every attempt of a best-of group still undecided: the group is
     * ranked from its attempts, and one that finished two days before the
     * last was not among them after a restart (#1034).
     *
     * And every stalled one, which waits for somebody to retry or close
     * it (#1027).  The manager forgets those that are nobody's to decide,
     * such as an old routine run, on its first prune.
     */
    if (sqlite3_prepare_v2(self->db,
            "WITH RECURSIVE up(id) AS ("
            "  SELECT parent_id FROM tasks"
            "   WHERE finished_at = 0 AND parent_id IS NOT NULL"
            "  UNION"
            "  SELECT t.parent_id FROM tasks t JOIN up u ON t.id = u.id"
            "   WHERE t.parent_id IS NOT NULL) "
            "SELECT id, data FROM tasks "
            "WHERE finished_at = 0 OR finished_at >= ?1 "
            "   OR state = ?2 "
            "   OR id IN (SELECT id FROM up) "
            "   OR id IN (SELECT l.blocker FROM task_links l"
            "              JOIN tasks b ON b.id = l.blocked"
            "             WHERE b.finished_at = 0) "
            "   OR parent_id IN (" UNDECIDED_GROUPS ") "
            "ORDER BY created_at ASC, rowid ASC", -1, &stmt,
            NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "reading the live tasks");
        return NULL;
    }

    sqlite3_bind_int64(stmt, 1, finished_since);
    sqlite3_bind_int(stmt, 2, CLAWT_TASK_STALLED);
    tasks = collect_tasks(stmt);
    sqlite3_finalize(stmt);

    return tasks;
}

/* ── Pages and cursors ─────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(ClawtTaskPage, clawt_task_page, clawt_task_page_copy,
                    clawt_task_page_free)

ClawtTaskPage *
clawt_task_page_new(void)
{
    ClawtTaskPage *self = g_new0(ClawtTaskPage, 1);

    self->tasks = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_task_free);
    self->skipped = g_ptr_array_new_with_free_func(g_free);

    return self;
}

ClawtTaskPage *
clawt_task_page_copy(const ClawtTaskPage *self)
{
    ClawtTaskPage *copy;
    guint i;

    g_return_val_if_fail(self != NULL, NULL);

    copy = clawt_task_page_new();
    copy->next = g_strdup(self->next);

    for (i = 0; i < self->tasks->len; i++)
        g_ptr_array_add(copy->tasks,
                        clawt_task_copy(g_ptr_array_index(self->tasks, i)));

    for (i = 0; i < self->skipped->len; i++)
        g_ptr_array_add(copy->skipped,
                        g_strdup(g_ptr_array_index(self->skipped, i)));

    return copy;
}

void
clawt_task_page_free(ClawtTaskPage *self)
{
    if (self == NULL)
        return;

    g_ptr_array_unref(self->tasks);
    g_ptr_array_unref(self->skipped);
    g_free(self->next);
    g_free(self);
}

gchar *
clawt_task_cursor_new(gint64 created_at, const gchar *task_id)
{
    return g_strdup_printf("%" G_GINT64_FORMAT ":%s", created_at,
                           task_id != NULL ? task_id : "");
}

gboolean
clawt_task_cursor_parse(const gchar  *text,
                        gint64       *before,
                        const gchar **before_id)
{
    g_autofree gchar *number = NULL;
    const gchar *colon;
    gint64 value;

    g_return_val_if_fail(before != NULL && before_id != NULL, FALSE);

    if (text == NULL)
        return FALSE;

    colon = strchr(text, ':');
    number = colon != NULL ? g_strndup(text, (gsize)(colon - text))
                           : g_strdup(text);

    if (!g_ascii_string_to_signed(number, 10, 0, G_MAXINT64, &value, NULL))
        return FALSE;

    /* A cursor with half of it missing would quietly be a bare time. */
    if (colon != NULL && (colon[1] == '\0' || value == 0))
        return FALSE;

    *before = value;
    *before_id = colon != NULL ? colon + 1 : NULL;
    return TRUE;
}

/*
 * One page.
 *
 * Ordered by (created_at, id), which no two tasks share, and continued
 * from both: created_at is whole seconds, and a page that ended partway
 * through one left the rest of that second on no page at all (VENTURE
 * #922).  The id rather than the rowid, which VACUUM may renumber and
 * the in-memory list does not have; ids sort by the time they were made,
 * so within a second the order is still newest first.
 *
 * There is no LIMIT in the SQL.  It counted rows that then could not be
 * read, so a page came back short, which is how a caller knows it has
 * reached the end (VENTURE #923).  The rows are stepped until the page is
 * full of readable ones, and one more says whether there is a next.
 */
static ClawtTaskPage *
db_list(ClawtTaskStore        *self,
        const ClawtTaskQuery  *query,
        GError               **error)
{
    static const ClawtTaskQuery everything = { NULL, -1, 0, 0, NULL, NULL };
    g_autoptr(ClawtTaskPage) page = clawt_task_page_new();
    g_autoptr(GString) sql = NULL;
    g_autoptr(GError) first_damage = NULL;
    g_autofree gchar *last_id = NULL;
    gint64 last_created = 0;
    sqlite3_stmt *stmt = NULL;
    gint bind = 1;
    gint rc;
    guint limit;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    if (query == NULL)
        query = &everything;

    sql = g_string_new("SELECT id, data, created_at FROM tasks WHERE 1");

    if (query->assignee != NULL)
        g_string_append(sql, " AND assignee = ?");
    if (query->origin != NULL)
        g_string_append(sql, " AND origin = ?");
    if (query->state >= 0)
        g_string_append(sql, " AND state = ?");
    if (query->before > 0 && query->before_id != NULL)
        g_string_append(sql, " AND created_at <= ?"
                             " AND (created_at < ? OR id < ?)");
    else if (query->before > 0)
        g_string_append(sql, " AND created_at < ?");

    g_string_append(sql, " ORDER BY created_at DESC, id DESC");

    if (sqlite3_prepare_v2(self->db, sql->str, -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "listing tasks");
        return NULL;
    }

    if (query->assignee != NULL)
        sqlite3_bind_text(stmt, bind++, query->assignee, -1, SQLITE_TRANSIENT);
    if (query->origin != NULL)
        sqlite3_bind_text(stmt, bind++, query->origin, -1, SQLITE_TRANSIENT);
    if (query->state >= 0)
        sqlite3_bind_int(stmt, bind++, query->state);
    if (query->before > 0)
        sqlite3_bind_int64(stmt, bind++, query->before);
    if (query->before > 0 && query->before_id != NULL) {
        sqlite3_bind_int64(stmt, bind++, query->before);
        sqlite3_bind_text(stmt, bind++, query->before_id, -1,
                          SQLITE_TRANSIENT);
    }

    limit = query->limit > 0 ? query->limit : CLAWT_TASK_STORE_PAGE;

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const gchar *id;
        ClawtTask *task;
        g_autoptr(GError) damage = NULL;

        /* This row is the next page's. */
        if (page->tasks->len == limit) {
            page->next = clawt_task_cursor_new(last_created, last_id);
            break;
        }

        if (page->skipped->len == CLAWT_TASK_STORE_SKIP_MAX) {
            g_autofree gchar *cursor = clawt_task_cursor_new(last_created,
                                                             last_id);

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "%u tasks in the store could not be read, the first "
                        "%s (%s), with %u read among them; go on past them "
                        "with before %s", page->skipped->len,
                        (const gchar *)g_ptr_array_index(page->skipped, 0),
                        first_damage->message, page->tasks->len, cursor);
            sqlite3_finalize(stmt);
            return NULL;
        }

        id = (const gchar *)sqlite3_column_text(stmt, 0);
        task = task_from_text((const gchar *)sqlite3_column_text(stmt, 1),
                              &damage);
        last_created = sqlite3_column_int64(stmt, 2);
        g_free(last_id);
        last_id = g_strdup(id);

        if (task != NULL) {
            g_ptr_array_add(page->tasks, task);
        } else {
            g_ptr_array_add(page->skipped,
                            g_strdup(id != NULL ? id : "(unnamed)"));
            if (first_damage == NULL)
                first_damage = g_steal_pointer(&damage);
        }
    }

    /* A read that failed is not the end of the history. */
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "listing tasks");
        sqlite3_finalize(stmt);
        return NULL;
    }

    sqlite3_finalize(stmt);

    /* Once a page rather than once a row, and named in the page itself. */
    if (page->skipped->len > 0)
        g_warning("task store: %u of a page's tasks could not be read, the "
                  "first %s (%s)", page->skipped->len,
                  (const gchar *)g_ptr_array_index(page->skipped, 0),
                  first_damage->message);

    return g_steal_pointer(&page);
}

static GPtrArray *
db_project_tasks(ClawtTaskStore  *self,
                               const gchar     *project,
                               gint64           since,
                               GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    GPtrArray *tasks;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(project != NULL, NULL);

    if (sqlite3_prepare_v2(self->db,
            "SELECT id, data FROM tasks WHERE project = ? AND created_at >= ? "
            "ORDER BY created_at",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "listing a project's tasks");
        return NULL;
    }

    sqlite3_bind_text(stmt, 1, project, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, since);

    tasks = collect_tasks(stmt);
    sqlite3_finalize(stmt);

    return tasks;
}

static JsonNode *
db_journal(ClawtTaskStore  *self,
                         const gchar     *task_id,
                         GError         **error)
{
    g_autoptr(JsonBuilder) builder = NULL;
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(task_id != NULL, NULL);

    if (sqlite3_prepare_v2(self->db,
            "SELECT at, state, what FROM task_journal WHERE task_id = ? "
            "ORDER BY id ASC", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "reading a task's journal");
        return NULL;
    }

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);

    builder = json_builder_new();
    json_builder_begin_array(builder);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const gchar *what = (const gchar *)sqlite3_column_text(stmt, 2);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "at");
        json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 0));
        json_builder_set_member_name(builder, "state");
        json_builder_add_string_value(builder,
            clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                               sqlite3_column_int(stmt, 1)));

        if (what != NULL) {
            json_builder_set_member_name(builder, "what");
            json_builder_add_string_value(builder, what);
        }

        json_builder_end_object(builder);
    }

    sqlite3_finalize(stmt);
    json_builder_end_array(builder);

    return json_builder_get_root(builder);
}

/*
 * The prune deletes these, in this order, for the tasks in temp.pruned:
 * everything that names a task before the task itself.  The mirror's
 * outbox, its note references and held deliveries were left behind
 * (VENTURE #829), and a held delivery or a comment reference for a task
 * that no longer exists is a row nothing will ever read.
 */
static const gchar *const PRUNE_DEPENDENTS[] = {
    "DELETE FROM task_journal WHERE task_id IN (SELECT id FROM temp.pruned)",
    "DELETE FROM task_notes WHERE task_id IN (SELECT id FROM temp.pruned)",
    "DELETE FROM task_links WHERE blocker IN (SELECT id FROM temp.pruned)"
    " OR blocked IN (SELECT id FROM temp.pruned)",
    "DELETE FROM held_deliveries WHERE task_id IN"
    " (SELECT id FROM temp.pruned)",
    "DELETE FROM venture_outbox WHERE task_id IN (SELECT id FROM temp.pruned)",
    "DELETE FROM venture_note_refs WHERE task_id IN"
    " (SELECT id FROM temp.pruned)",
    "DELETE FROM tasks WHERE id IN (SELECT id FROM temp.pruned)",
};

static guint
db_prune(ClawtTaskStore  *self,
                       gint64           finished_before,
                       GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    guint removed = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);

    if (!exec(self, "CREATE TEMP TABLE IF NOT EXISTS pruned "
                    "(id TEXT PRIMARY KEY)", error))
        return 0;

    if (!exec(self, "BEGIN IMMEDIATE", error))
        return 0;

    if (!exec(self, "DELETE FROM temp.pruned", error))
        goto fail;

    /*
     * Which tasks go: finished before the cutoff, and not an ancestor of
     * a task that stays.  A finished parent pruned under a live child
     * left the child naming a parent nobody could read, so the cancel
     * cascade, the tree's depth and the settle notice found nothing
     * above it (VENTURE #829).  A tree goes when all of it is old.
     *
     * Nor a task the mirror still has to send (VENTURE #906 item 2): its
     * queued outbox rows went with it, so a final state or a note was
     * dropped unsent whenever VENTURE had been unreachable for longer
     * than the retention.  It stays until they drain.  With the mirror
     * off nothing will drain them, so they go, and the log says how
     * many.
     *
     * Nor an attempt of a best-of group still undecided (#1034).
     */
    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO temp.pruned (id) "
            "SELECT id FROM tasks WHERE finished_at > 0 AND finished_at < ?1 "
            "AND (?2 = 0 OR id NOT IN ("
            "  SELECT task_id FROM venture_outbox WHERE state = 0)) "
            "AND id NOT IN ("
            "  WITH RECURSIVE kept(id) AS ("
            "    SELECT parent_id FROM tasks"
            "     WHERE (finished_at = 0 OR finished_at >= ?1)"
            "       AND parent_id IS NOT NULL"
            "    UNION"
            "    SELECT t.parent_id FROM tasks t JOIN kept k ON t.id = k.id"
            "     WHERE t.parent_id IS NOT NULL)"
            "  SELECT id FROM kept) "
            "AND (parent_id IS NULL OR parent_id NOT IN ("
            UNDECIDED_GROUPS "))",
            -1, &stmt, NULL) != SQLITE_OK ||
        (sqlite3_bind_int64(stmt, 1, finished_before),
         sqlite3_bind_int(stmt, 2, self->mirror ? 1 : 0),
         sqlite3_step(stmt) != SQLITE_DONE)) {
        set_sqlite_error(error, self->db, "choosing the tasks to prune");
        goto fail;
    }

    g_clear_pointer(&stmt, sqlite3_finalize);

    if (!self->mirror) {
        if (sqlite3_prepare_v2(self->db,
                "SELECT COUNT(*) FROM venture_outbox WHERE state = 0 AND "
                "task_id IN (SELECT id FROM temp.pruned)", -1, &stmt,
                NULL) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW &&
            sqlite3_column_int64(stmt, 0) > 0)
            g_message("task store: pruning drops %" G_GINT64_FORMAT
                      " VENTURE mirror row(s) never sent; the mirror is "
                      "off", (gint64)sqlite3_column_int64(stmt, 0));
        g_clear_pointer(&stmt, sqlite3_finalize);
    }

    for (i = 0; i < G_N_ELEMENTS(PRUNE_DEPENDENTS); i++) {
        if (!exec(self, PRUNE_DEPENDENTS[i], error))
            goto fail;
    }

    /* The last statement is the tasks themselves. */
    removed = (guint)sqlite3_changes(self->db);

    if (!exec(self, "DELETE FROM temp.pruned", error) ||
        !exec(self, "COMMIT", error))
        goto fail;

    return removed;

fail:
    g_clear_pointer(&stmt, sqlite3_finalize);
    sqlite3_exec(self->db, "ROLLBACK", NULL, NULL, NULL);
    return 0;
}

static gint64
db_add_note(ClawtTaskStore  *self,
            gint64           note_id,
            gint64           at,
            const gchar     *task_id,
            const gchar     *author,
            const gchar     *kind,
            const gchar     *body,
            gboolean         mirror,
            GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    gint64 id = 0;

    /*
     * The id was handed out on the caller's thread (VENTURE #242), so the
     * caller has it at once and the row is written here later with it.
     */
    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO task_notes (id, task_id, at, author, kind, body) "
            "VALUES (?, ?, ?, ?, ?, ?)", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing a task note");
        return 0;
    }

    sqlite3_bind_int64(stmt, 1, note_id);
    sqlite3_bind_text(stmt, 2, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, at);
    sqlite3_bind_text(stmt, 4, author, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, kind, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, body, -1, SQLITE_TRANSIENT);

    /* The note and the mirror's row for it, together or not at all. */
    if (mirror && !exec(self, "BEGIN IMMEDIATE", error)) {
        sqlite3_finalize(stmt);
        return 0;
    }

    if (sqlite3_step(stmt) == SQLITE_DONE)
        id = note_id;
    else
        set_sqlite_error(error, self->db, "adding a task note");

    sqlite3_finalize(stmt);

    if (mirror) {
        if (id > 0 && outbox_add(self, task_id, "note", id, error)) {
            if (!exec(self, "COMMIT", error))
                id = 0;
        } else {
            sqlite3_exec(self->db, "ROLLBACK", NULL, NULL, NULL);
            id = 0;
        }
    }

    return id;
}

static JsonNode *
db_notes(ClawtTaskStore  *self,
                       const gchar     *task_id,
                       GError         **error)
{
    g_autoptr(JsonBuilder) builder = NULL;
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(task_id != NULL, NULL);

    if (sqlite3_prepare_v2(self->db,
            "SELECT id, at, author, kind, body FROM task_notes "
            "WHERE task_id = ? ORDER BY id ASC", -1, &stmt,
            NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "reading a task's notes");
        return NULL;
    }

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);

    builder = json_builder_new();
    json_builder_begin_array(builder);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const gchar *author = (const gchar *)sqlite3_column_text(stmt, 2);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 0));
        json_builder_set_member_name(builder, "at");
        json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 1));

        if (author != NULL) {
            json_builder_set_member_name(builder, "author");
            json_builder_add_string_value(builder, author);
        }

        json_builder_set_member_name(builder, "kind");
        json_builder_add_string_value(builder,
            (const gchar *)sqlite3_column_text(stmt, 3));
        json_builder_set_member_name(builder, "body");
        json_builder_add_string_value(builder,
            (const gchar *)sqlite3_column_text(stmt, 4));
        json_builder_end_object(builder);
    }

    sqlite3_finalize(stmt);
    json_builder_end_array(builder);

    return json_builder_get_root(builder);
}

/* One statement with up to two text parameters and no rows wanted. */
static gboolean
run_text2(ClawtTaskStore *self, const gchar *sql, const gchar *a,
          const gchar *b, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, sql);
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, a, -1, SQLITE_TRANSIENT);

    if (b != NULL)
        sqlite3_bind_text(stmt, 2, b, -1, SQLITE_TRANSIENT);

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, sql);

    sqlite3_finalize(stmt);
    return ok;
}

static gboolean
db_add_link(ClawtTaskStore  *self,
                          const gchar     *blocker,
                          const gchar     *blocked,
                          GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(blocker != NULL && blocked != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db,
            "INSERT OR IGNORE INTO task_links (blocker, blocked, created_at) "
            "VALUES (?, ?, ?)", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing a task link");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, blocker, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, blocked, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, now_seconds());
    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "adding a task link");

    sqlite3_finalize(stmt);
    return ok;
}

static gboolean
db_remove_link(ClawtTaskStore  *self,
                             const gchar     *blocker,
                             const gchar     *blocked,
                             GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    return run_text2(self,
                     "DELETE FROM task_links WHERE blocker = ? AND blocked = ?",
                     blocker, blocked, error);
}

static gboolean
db_save_incident(ClawtTaskStore  *self,
                               const gchar     *incident_id,
                               gint64           opened_at,
                               JsonNode        *data,
                               GError         **error)
{
    g_autofree gchar *text = NULL;
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(incident_id != NULL, FALSE);
    g_return_val_if_fail(data != NULL, FALSE);

    text = json_to_string(data, FALSE);

    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO incidents (id, opened_at, data) VALUES (?, ?, ?) "
            "ON CONFLICT(id) DO UPDATE SET opened_at = excluded.opened_at, "
            "  data = excluded.data", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing an incident save");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, incident_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, opened_at);
    sqlite3_bind_text(stmt, 3, text, -1, SQLITE_TRANSIENT);

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "saving an incident");

    sqlite3_finalize(stmt);
    return ok;
}

static gboolean
db_delete_incident(ClawtTaskStore  *self,
                                 const gchar     *incident_id,
                                 GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(incident_id != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db, "DELETE FROM incidents WHERE id = ?",
                           -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing an incident delete");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, incident_id, -1, SQLITE_TRANSIENT);
    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "deleting an incident");

    sqlite3_finalize(stmt);
    return ok;
}

static GPtrArray *
db_load_incidents(ClawtTaskStore  *self,
                                GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    GPtrArray *out;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    if (sqlite3_prepare_v2(self->db,
            "SELECT id, data FROM incidents ORDER BY opened_at ASC, "
            "rowid ASC", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "reading incidents");
        return NULL;
    }

    out = g_ptr_array_new_with_free_func((GDestroyNotify)json_node_unref);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        g_autoptr(GError) parse_error = NULL;
        JsonNode *node = json_from_string(
            (const gchar *)sqlite3_column_text(stmt, 1), &parse_error);

        if (node == NULL) {
            g_warning("task store: incident %s is not readable JSON (%s); "
                      "skipping it",
                      (const gchar *)sqlite3_column_text(stmt, 0),
                      parse_error != NULL ? parse_error->message : "empty");
            continue;
        }

        g_ptr_array_add(out, node);
    }

    sqlite3_finalize(stmt);
    return out;
}

/* ── The VENTURE mirror's outbox and refs (0.44.0) ──────────────── */

void
clawt_task_store_set_mirror(ClawtTaskStore *self, gboolean mirror)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    self->mirror = mirror;
}

void
clawt_task_store_set_mirror_skip_func(ClawtTaskStore               *self,
                                      ClawtTaskStoreMirrorSkipFunc  func,
                                      gpointer                      user_data,
                                      GDestroyNotify                destroy)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    if (self->mirror_skip_destroy != NULL)
        self->mirror_skip_destroy(self->mirror_skip_data);

    self->mirror_skip = func;
    self->mirror_skip_data = user_data;
    self->mirror_skip_destroy = destroy;
}

gboolean
clawt_task_store_get_mirror(ClawtTaskStore *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    return self->mirror;
}

void
clawt_venture_outbox_row_free(ClawtVentureOutboxRow *row)
{
    if (row == NULL)
        return;

    g_free(row->task_id);
    g_free(row->kind);
    g_free(row);
}

void
clawt_venture_ref_free(ClawtVentureRef *ref)
{
    if (ref == NULL)
        return;

    g_free(ref->task_id);
    g_free(ref->instance);
    g_free(ref->snapshot);
    g_free(ref->state);
    g_free(ref->reason);
    g_free(ref->url);
    g_free(ref);
}

static GPtrArray *
db_outbox_due(ClawtTaskStore  *self,
                            gint64           now,
                            guint            limit,
                            GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    GPtrArray *rows;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    /*
     * While the disk refuses writes, a row that was sent is still here:
     * its removal is one of them.  Handed out again it was sent again, as
     * fast as the server answered.  Nothing is due until they have landed.
     */
    if (!g_queue_is_empty(&self->backlog))
        return g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_venture_outbox_row_free);

    /*
     * The oldest queued row of each task, and only when it is due: FIFO
     * per task, so a comment never reaches VENTURE before the ticket it
     * belongs to, and a task waiting out a backoff holds its own later
     * rows without holding anybody else's.
     *
     * A backoff ends within the longest one there is: a row due further
     * ahead than that was put off by a clock since set back.
     */
    if (sqlite3_prepare_v2(self->db,
            "SELECT o.id, o.task_id, o.kind, o.note_id, o.attempts, o.gen "
            "FROM venture_outbox o "
            "WHERE o.state = 0 AND (o.next_at <= ?1 OR o.next_at > ?3) "
            "AND o.id = "
            "  (SELECT MIN(i.id) FROM venture_outbox i "
            "   WHERE i.task_id = o.task_id AND i.state = 0) "
            "ORDER BY o.id LIMIT ?2", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "reading the outbox");
        return NULL;
    }

    sqlite3_bind_int64(stmt, 1, now);
    sqlite3_bind_int(stmt, 2, (gint)limit);
    sqlite3_bind_int64(stmt, 3, now + CLAWT_TASK_STORE_OUTBOX_WAIT_MAX +
                                CLAWT_CLOCK_SLACK_USEC / G_USEC_PER_SEC);

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_venture_outbox_row_free);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ClawtVentureOutboxRow *row = g_new0(ClawtVentureOutboxRow, 1);

        row->id = sqlite3_column_int64(stmt, 0);
        row->task_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 1));
        row->kind = g_strdup((const gchar *)sqlite3_column_text(stmt, 2));
        row->note_id = sqlite3_column_int64(stmt, 3);
        row->attempts = sqlite3_column_int(stmt, 4);
        row->gen = sqlite3_column_int64(stmt, 5);
        g_ptr_array_add(rows, row);
    }

    sqlite3_finalize(stmt);
    return rows;
}

/*
 * One UPDATE over one outbox row.  @sql binds, in order, @a and @b when
 * @with_numbers, then @text, then the row's @id.
 */
static gboolean
outbox_update(ClawtTaskStore *self, const gchar *sql, gboolean with_numbers,
              gint64 a, gint64 b, const gchar *text, gint64 id)
{
    sqlite3_stmt *stmt = NULL;
    gint n = 1;
    gboolean ok;

    if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    if (with_numbers) {
        sqlite3_bind_int64(stmt, n++, a);
        sqlite3_bind_int64(stmt, n++, b);
    }

    sqlite3_bind_text(stmt, n++, text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, n, id);

    ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

static gboolean
db_outbox_finish(ClawtTaskStore *self, gint64 id, gint64 gen)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    /*
     * Done only if nothing changed since it was read: a `sync` whose
     * generation moved on is the newer change, still owed, so it goes
     * back to due-now rather than being deleted.
     */
    if (sqlite3_prepare_v2(self->db,
            "DELETE FROM venture_outbox WHERE id = ? AND gen = ?",
            -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_bind_int64(stmt, 2, gen);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);

    if (ok && sqlite3_changes(self->db) == 0)
        ok = outbox_update(self,
            "UPDATE venture_outbox SET attempts = ?, next_at = ?, "
            "  error = ? WHERE id = ?", TRUE,
            0, g_get_real_time() / G_USEC_PER_SEC, NULL, id);

    return ok;
}

static gboolean
db_outbox_retry(ClawtTaskStore *self, gint64 id,
                              gint attempts, gint64 next_at,
                              const gchar *why)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    return outbox_update(self,
        "UPDATE venture_outbox SET attempts = ?, next_at = ?, error = ? "
        "WHERE id = ?", TRUE, attempts, next_at, why, id);
}

static gboolean
db_outbox_kill(ClawtTaskStore *self, gint64 id,
                             const gchar *why)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    return outbox_update(self,
        "UPDATE venture_outbox SET state = 2, error = ? WHERE id = ?",
        FALSE, 0, 0, why, id);
}

static guint
db_outbox_revive(ClawtTaskStore *self, const gchar *task_id)
{
    sqlite3_stmt *stmt = NULL;
    guint revived = 0;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);
    g_return_val_if_fail(task_id != NULL, 0);

    /*
     * Dead rows back to queued, oldest first.  OR IGNORE: a dead `sync`
     * whose task has since queued a newer one is already covered by it,
     * and is dropped instead.
     */
    if (sqlite3_prepare_v2(self->db,
            "UPDATE OR IGNORE venture_outbox SET state = 0, attempts = 0, "
            "  next_at = ?, error = NULL WHERE task_id = ? AND state = 2",
            -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_int64(stmt, 1, g_get_real_time() / G_USEC_PER_SEC);
    sqlite3_bind_text(stmt, 2, task_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_DONE)
        revived = (guint)sqlite3_changes(self->db);

    sqlite3_finalize(stmt);

    if (sqlite3_prepare_v2(self->db,
            "DELETE FROM venture_outbox WHERE task_id = ? AND state = 2",
            -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    return revived;
}

static void
db_outbox_state(ClawtTaskStore  *self,
                              const gchar     *task_id,
                              guint           *queued,
                              guint           *dead,
                              gchar          **last_error)
{
    sqlite3_stmt *stmt = NULL;

    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    if (queued != NULL)
        *queued = 0;
    if (dead != NULL)
        *dead = 0;
    if (last_error != NULL)
        *last_error = NULL;

    if (sqlite3_prepare_v2(self->db,
            "SELECT state, error FROM venture_outbox WHERE task_id = ? "
            "ORDER BY id", -1, &stmt, NULL) != SQLITE_OK)
        return;

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        gint state = sqlite3_column_int(stmt, 0);
        const gchar *why = (const gchar *)sqlite3_column_text(stmt, 1);

        if (state == 2 && dead != NULL)
            (*dead)++;
        else if (state == 0 && queued != NULL)
            (*queued)++;

        if (why != NULL && last_error != NULL) {
            g_free(*last_error);
            *last_error = g_strdup(why);
        }
    }

    sqlite3_finalize(stmt);
}

static gboolean
db_put_venture_ref(ClawtTaskStore        *self,
                                 const ClawtVentureRef *ref,
                                 GError               **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(ref != NULL && ref->task_id != NULL, FALSE);
    g_return_val_if_fail(ref->state != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db,
            "INSERT OR REPLACE INTO venture_refs (task_id, instance, "
            "  ticket_id, version, snapshot, state, reason, url, updated_at, "
            "  organization_id) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)", -1, &stmt, NULL)
        != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing a VENTURE ref");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, ref->task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, ref->instance, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, ref->ticket_id);
    sqlite3_bind_int64(stmt, 4, ref->version);
    sqlite3_bind_text(stmt, 5, ref->snapshot, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, ref->state, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, ref->reason, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, ref->url, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 9, now_seconds());
    sqlite3_bind_int64(stmt, 10, ref->organization_id);

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "saving a VENTURE ref");

    sqlite3_finalize(stmt);
    return ok;
}


static gboolean
db_add_team_selinux_level(ClawtTaskStore  *self,
                                        const gchar     *team,
                                        const gchar     *level,
                                        GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(team != NULL, FALSE);
    g_return_val_if_fail(level != NULL, FALSE);

    /*
     * A plain INSERT, never OR REPLACE: a team's level is not changed by
     * allocating again, and a level some other team already holds is a
     * conflict to report rather than a row to overwrite.
     */
    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO team_selinux_levels (team, level, created_at) "
            "VALUES (?, ?, ?)", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "storing a team's SELinux level");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, team, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, level, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, g_get_real_time() / G_USEC_PER_SEC);

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "storing a team's SELinux level");

    sqlite3_finalize(stmt);
    return ok;
}

static JsonNode *
db_note(ClawtTaskStore *self, gint64 note_id)
{
    sqlite3_stmt *stmt = NULL;
    JsonNode *node = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    if (sqlite3_prepare_v2(self->db,
            "SELECT task_id, at, author, kind, body FROM task_notes "
            "WHERE id = ?", -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_int64(stmt, 1, note_id);

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        g_autoptr(JsonBuilder) b = json_builder_new();
        const gchar *author = (const gchar *)sqlite3_column_text(stmt, 2);

        json_builder_begin_object(b);
        json_builder_set_member_name(b, "id");
        json_builder_add_int_value(b, note_id);
        json_builder_set_member_name(b, "task_id");
        json_builder_add_string_value(b,
            (const gchar *)sqlite3_column_text(stmt, 0));
        json_builder_set_member_name(b, "at");
        json_builder_add_int_value(b, sqlite3_column_int64(stmt, 1));
        if (author != NULL) {
            json_builder_set_member_name(b, "author");
            json_builder_add_string_value(b, author);
        }
        json_builder_set_member_name(b, "kind");
        json_builder_add_string_value(b,
            (const gchar *)sqlite3_column_text(stmt, 3));
        json_builder_set_member_name(b, "body");
        json_builder_add_string_value(b,
            (const gchar *)sqlite3_column_text(stmt, 4));
        json_builder_end_object(b);
        node = json_builder_get_root(b);
    }

    sqlite3_finalize(stmt);
    return node;
}

static gboolean
db_put_venture_comment(ClawtTaskStore *self, gint64 note_id,
                                     const gchar *task_id, gint64 comment_id)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    if (sqlite3_prepare_v2(self->db,
            "INSERT OR REPLACE INTO venture_note_refs "
            "  (note_id, task_id, comment_id) VALUES (?, ?, ?)",
            -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    sqlite3_bind_int64(stmt, 1, note_id);
    sqlite3_bind_text(stmt, 2, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, comment_id);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

/*
 * Conditional-routine state.  One row per routine, overwritten whole:
 * the edge, the error streak and the day's fire count are one fact, and
 * a restart that kept half of them would wake an agent for a condition
 * that was already true.
 */

static gboolean
condition_flag(JsonObject *state, const gchar *key)
{
    if (state == NULL || !json_object_has_member(state, key))
        return FALSE;

    return json_object_get_boolean_member(state, key);
}

static gint64
condition_int(JsonObject *state, const gchar *key)
{
    if (state == NULL || !json_object_has_member(state, key))
        return 0;

    return json_object_get_int_member(state, key);
}

static gchar *
condition_prior_text(JsonObject *state)
{
    JsonNode *node;

    if (state == NULL || !json_object_has_member(state, "prior"))
        return g_strdup("{}");

    node = json_object_get_member(state, "prior");

    if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
        return g_strdup("{}");

    return json_to_string(node, FALSE);
}

/* One check, as clawt_task_store_condition_history() hands it out. */
static JsonObject *
condition_row_new(gint64 at_us, const gchar *result, gboolean fired,
                  const gchar *suppress, const gchar *detail)
{
    JsonObject *row = json_object_new();
    g_autoptr(JsonNode) parsed = NULL;

    json_object_set_int_member(row, "at", at_us);
    json_object_set_string_member(row, "result",
                                  result != NULL ? result : "error");
    json_object_set_boolean_member(row, "fired", fired);

    if (suppress != NULL)
        json_object_set_string_member(row, "suppress", suppress);

    parsed = (detail != NULL) ? json_from_string(detail, NULL) : NULL;

    if (parsed != NULL && JSON_NODE_HOLDS_OBJECT(parsed) &&
        json_object_has_member(json_node_get_object(parsed), "leaves"))
        json_object_set_member(
            row, "leaves",
            json_node_copy(json_object_get_member(
                json_node_get_object(parsed), "leaves")));
    else if (parsed != NULL && JSON_NODE_HOLDS_ARRAY(parsed))
        json_object_set_member(row, "leaves", json_node_copy(parsed));

    return row;
}

static gboolean
db_condition_put(ClawtTaskStore *self, const gchar *owner,
                               JsonObject *state, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *prior = NULL;
    const gchar *day = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(owner != NULL, FALSE);
    g_return_val_if_fail(state != NULL, FALSE);

    prior = condition_prior_text(state);

    if (json_object_has_member(state, "fires_day"))
        day = json_object_get_string_member(state, "fires_day");

    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO condition_state ("
            "  owner, was_true, consecutive_errors, incident_open, fires_day, "
            "  fires_count, last_fire_us, once_fired, last_check_us, "
            "  leaf_json, updated_us) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(owner) DO UPDATE SET "
            "  was_true = excluded.was_true, "
            "  consecutive_errors = excluded.consecutive_errors, "
            "  incident_open = excluded.incident_open, "
            "  fires_day = excluded.fires_day, "
            "  fires_count = excluded.fires_count, "
            "  last_fire_us = excluded.last_fire_us, "
            "  once_fired = excluded.once_fired, "
            "  last_check_us = excluded.last_check_us, "
            "  leaf_json = excluded.leaf_json, "
            "  updated_us = excluded.updated_us",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing condition state");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, owner, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, condition_flag(state, "was_true") ? 1 : 0);
    sqlite3_bind_int64(stmt, 3, condition_int(state, "consecutive_errors"));
    sqlite3_bind_int(stmt, 4, condition_flag(state, "incident_open") ? 1 : 0);

    if (day != NULL)
        sqlite3_bind_text(stmt, 5, day, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 5);

    sqlite3_bind_int64(stmt, 6, condition_int(state, "fires_count"));
    sqlite3_bind_int64(stmt, 7, condition_int(state, "last_fire_us"));
    sqlite3_bind_int(stmt, 8, condition_flag(state, "once_fired") ? 1 : 0);
    sqlite3_bind_int64(stmt, 9, condition_int(state, "last_check_us"));
    sqlite3_bind_text(stmt, 10, prior, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 11, g_get_real_time());

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "saving condition state");

    sqlite3_finalize(stmt);
    return ok;
}

static gboolean
db_condition_log(ClawtTaskStore *self, const gchar *owner,
                               gint64 at_us, const gchar *result,
                               gboolean fired, const gchar *suppress,
                               const gchar *detail, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(owner != NULL, FALSE);
    g_return_val_if_fail(result != NULL, FALSE);

    if (detail == NULL)
        detail = "{}";

    /* The row and its pruning together: a retry must not add it twice. */
    if (!exec(self, "BEGIN IMMEDIATE", error))
        return FALSE;

    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO condition_log "
            "(owner, at_us, result, fired, suppress, detail) "
            "VALUES (?, ?, ?, ?, ?, ?)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing a condition log row");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, owner, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, at_us);
    sqlite3_bind_text(stmt, 3, result, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, fired ? 1 : 0);

    if (suppress != NULL)
        sqlite3_bind_text(stmt, 5, suppress, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 5);

    sqlite3_bind_text(stmt, 6, detail, -1, SQLITE_TRANSIENT);

    ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);

    if (!ok) {
        set_sqlite_error(error, self->db, "adding a condition log row");
        return FALSE;
    }

    /*
     * Keep the newest 200 for this routine.  The bound is per owner, so
     * one noisy check cannot push another routine's log out.
     */
    stmt = NULL;

    if (sqlite3_prepare_v2(self->db,
            "DELETE FROM condition_log WHERE owner = ? AND id NOT IN ("
            "  SELECT id FROM condition_log WHERE owner = ? "
            "  ORDER BY id DESC LIMIT ?)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "pruning the condition log");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, owner, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, owner, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, CLAWT_CONDITION_LOG_KEEP);

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "pruning the condition log");

    sqlite3_finalize(stmt);
    return ok && exec(self, "COMMIT", error);
}

/* ── The store's thread: jobs, in order (VENTURE #242) ────────────── */

/*
 * One job: @run on the store's thread with @args, then one of three
 * endings.  With @task, the result (or error) goes back through it, on
 * the context the task was made on.  With @sync, the caller is waiting
 * on `changed` for @done.  With neither, it is a write nobody waits for:
 * one the disk refuses is kept and tried again (see "Writes the disk
 * would not take"), and any other failure is logged and counted.
 */
typedef gpointer (*StoreRun)(ClawtTaskStore *self, gpointer args,
                             GError **error);

typedef struct {
    StoreRun        run;
    gpointer        args;
    GDestroyNotify  args_free;
    GDestroyNotify  result_free;
    const gchar    *what;        /* static: what a failed write was */
    GTask          *task;        /* nullable, owned */
    gint64          asked_at;    /* a write: when it was queued, in us */
    gboolean        refused;     /* a write: logged and counted already */
    gboolean        sync;
    gboolean        done;        /* under self->lock */
    gpointer        result;      /* sync: handed to the waiter */
    GError         *error;       /* sync: handed to the waiter */
} StoreJob;

static void
store_job_free(StoreJob *job)
{
    if (job->args_free != NULL && job->args != NULL)
        job->args_free(job->args);

    g_clear_object(&job->task);
    g_free(job);
}

/* ── Writes the disk would not take (VENTURE #1023) ──────────────── */

/*
 * A queued write used to be tried once: a disk that was full for a
 * minute lost every change to a task made in it, and only a restart,
 * which read the older rows back, showed that it had.
 *
 * Now such a write is kept, in the order it was made, and tried again
 * ahead of every later job, on a timer, and at the last flush.  Order is
 * the rule that matters: a newer row must never be replaced by an older
 * one that landed late, so while anything is kept a new write goes
 * behind it instead of being tried by itself.
 */

/*
 * Whether a write refused with @code is worth trying again.  The disk,
 * a lock, a file that cannot be opened or memory: the store's trouble,
 * which passes, and the same row will go in when it has.  Anything else
 * is about this one row or a damaged database, where trying again would
 * hold every other write behind one that never succeeds.
 */
static gboolean
code_passes(gint code)
{
    switch (code) {
    case SQLITE_FULL:
    case SQLITE_IOERR:
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
    case SQLITE_READONLY:
    case SQLITE_CANTOPEN:
    case SQLITE_PERM:
    case SQLITE_PROTOCOL:
    case SQLITE_NOMEM:
        return TRUE;
    default:
        return FALSE;
    }
}

/*
 * Runs the queued write @job.  FALSE when it has to be kept; TRUE when it
 * is over, written or given up on.  On FALSE @why (transfer full) says
 * what refused it.
 */
static gboolean
write_attempt(ClawtTaskStore *self, StoreJob *job, gchar **why)
{
    g_autoptr(GError) error = NULL;
    gpointer result;
    gint code;

    g_private_set(&last_code, GINT_TO_POINTER(SQLITE_OK));
    self->writing_at = job->asked_at;
    result = job->run(self, job->args, &error);
    self->writing_at = 0;

    if (result != NULL && job->result_free != NULL)
        job->result_free(result);

    code = GPOINTER_TO_INT(g_private_get(&last_code));

    /*
     * A COMMIT the disk refused can leave its transaction open, and then
     * every later BEGIN fails as one inside another.
     */
    if (!sqlite3_get_autocommit(self->db))
        sqlite3_exec(self->db, "ROLLBACK", NULL, NULL, NULL);

    if (error == NULL)
        return TRUE;

    if (!job->refused) {
        job->refused = TRUE;
        g_atomic_int_inc((gint *)&self->failures);
        g_warning("task store: %s failed: %s%s", job->what, error->message,
                  code_passes(code) ? "; it is kept and tried again" : "");
    }

    if (!code_passes(code))
        return TRUE;

    *why = g_strdup(error->message);
    return FALSE;
}

/* Tries what is kept, oldest first, up to the first refusal. */
static gboolean
backlog_retry(ClawtTaskStore *self, gchar **why)
{
    while (!g_queue_is_empty(&self->backlog)) {
        if (!write_attempt(self, g_queue_peek_head(&self->backlog), why))
            return FALSE;

        store_job_free(g_queue_pop_head(&self->backlog));
    }

    return TRUE;
}

/* Nothing by itself: what is kept is tried before every job. */
static gpointer
run_nothing(ClawtTaskStore *self, gpointer args, GError **error)
{
    (void)self;
    (void)args;
    (void)error;

    return NULL;
}

static void backlog_supersede(ClawtTaskStore *self, StoreJob *job);

static gboolean
on_retry_due(gpointer data)
{
    ClawtTaskStore *self = data;

    g_mutex_lock(&self->lock);
    g_clear_pointer(&self->retry, g_source_unref);
    g_mutex_unlock(&self->lock);

    clawt_task_store_retry(self);
    return G_SOURCE_REMOVE;
}

static gboolean
on_announce(gpointer data)
{
    g_autoptr(ClawtTaskStore) self = g_object_ref(data);
    g_autofree gchar *why = NULL;
    guint unsaved;

    g_mutex_lock(&self->lock);
    g_clear_pointer(&self->announce, g_source_unref);
    unsaved = self->unsaved;
    why = g_strdup(self->unsaved_why);
    g_mutex_unlock(&self->lock);

    g_signal_emit(self, signals[SIGNAL_UNSAVED_CHANGED], 0, unsaved, why);
    return G_SOURCE_REMOVE;
}

/*
 * What is kept, published for the other threads; and while something is,
 * the next attempt, on the store's context.
 */
static void
backlog_publish(ClawtTaskStore *self, const gchar *why)
{
    guint before;

    g_mutex_lock(&self->lock);

    before = self->unsaved;
    self->unsaved = g_queue_get_length(&self->backlog);

    if (self->unsaved == 0 || why != NULL) {
        g_free(self->unsaved_why);
        self->unsaved_why = self->unsaved > 0 ? g_strdup(why) : NULL;
    }

    if (self->unsaved > 0 && self->retry == NULL) {
        self->retry = g_timeout_source_new_seconds(RETRY_SECONDS);
        g_source_set_callback(self->retry, on_retry_due, self, NULL);
        g_source_attach(self->retry, self->context);
    }

    if ((before == 0) != (self->unsaved == 0) && self->announce == NULL) {
        self->announce = g_idle_source_new();
        g_source_set_callback(self->announce, on_announce, self, NULL);
        g_source_attach(self->announce, self->context);
    }

    g_mutex_unlock(&self->lock);
}

static void
store_worker(gpointer data, gpointer user_data)
{
    StoreJob *job = data;
    ClawtTaskStore *self = user_data;
    GError *error = NULL;
    g_autofree gchar *why = NULL;
    gpointer result = NULL;
    gboolean had_backlog = !g_queue_is_empty(&self->backlog);
    gboolean clear;
    gboolean sync;

    if (self->delay_ms > 0)
        g_usleep((gulong)self->delay_ms * 1000);

    /* What is kept goes first, so a read sees it and a write follows it. */
    clear = backlog_retry(self, &why);

    if (job->task == NULL && !job->sync && job->run != run_nothing &&
        (!clear || !write_attempt(self, job, &why))) {
        backlog_supersede(self, job);
        g_queue_push_tail(&self->backlog, g_steal_pointer(&job));
    }

    /* Before an answer goes out, since the answer is asked about it. */
    if (had_backlog || !g_queue_is_empty(&self->backlog))
        backlog_publish(self, why);

    if (job != NULL && (job->task != NULL || job->sync))
        result = job->run(self, job->args, &error);

    if (job != NULL && job->task != NULL) {
        if (error != NULL)
            g_task_return_error(job->task, error);
        else
            g_task_return_pointer(job->task, result, job->result_free);
    }

    /*
     * Everything this thread holds of the job is let go before the job
     * counts as finished, so once clawt_task_store_flush() returns no
     * reference -- a task's, and through it the store's -- is left on
     * this thread to be the last one dropped here.
     */
    sync = job != NULL && job->sync;

    if (job != NULL && !sync)
        store_job_free(job);

    g_mutex_lock(&self->lock);

    /* A sync job belongs to its waiter, which frees it. */
    if (sync) {
        job->result = result;
        job->error = error;
        job->done = TRUE;
    }

    self->pending--;
    g_cond_broadcast(&self->changed);
    g_mutex_unlock(&self->lock);
}

static void
store_push(ClawtTaskStore *self, StoreJob *job)
{
    g_mutex_lock(&self->lock);
    self->pending++;
    g_mutex_unlock(&self->lock);

    g_thread_pool_push(self->pool, job, NULL);
}

/* A write nobody waits for. */
static void
store_queue(ClawtTaskStore *self, const gchar *what, StoreRun run,
            gpointer args, GDestroyNotify args_free)
{
    StoreJob *job = g_new0(StoreJob, 1);

    job->run = run;
    job->args = args;
    job->args_free = args_free;
    job->what = what;
    job->asked_at = g_get_real_time();
    store_push(self, job);
}

/*
 * A job whose answer comes back through a #GTask, made on the store's
 * context when it has one: a task takes the thread-default context, and
 * dispatching a source pushes none, so without this an answer could be
 * queued on a loop nobody runs.
 */
static void
store_async(ClawtTaskStore *self, gpointer source_tag, StoreRun run,
            gpointer args, GDestroyNotify args_free,
            GDestroyNotify result_free, GCancellable *cancellable,
            GAsyncReadyCallback callback, gpointer user_data)
{
    StoreJob *job = g_new0(StoreJob, 1);

    if (self->context != NULL)
        g_main_context_push_thread_default(self->context);

    job->task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(job->task, source_tag);

    if (self->context != NULL)
        g_main_context_pop_thread_default(self->context);

    job->run = run;
    job->args = args;
    job->args_free = args_free;
    job->result_free = result_free;
    store_push(self, job);
}

/* A job the caller waits for: opening, tests, in-process callers. */
static gpointer
store_wait(ClawtTaskStore *self, StoreRun run, gpointer args,
           GDestroyNotify args_free, GError **error)
{
    StoreJob *job = g_new0(StoreJob, 1);
    gpointer result;

    job->run = run;
    job->args = args;
    job->args_free = args_free;
    job->sync = TRUE;
    store_push(self, job);

    g_mutex_lock(&self->lock);

    while (!job->done)
        g_cond_wait(&self->changed, &self->lock);

    g_mutex_unlock(&self->lock);

    result = job->result;

    if (job->error != NULL)
        g_propagate_error(error, job->error);

    store_job_free(job);
    return result;
}

static gpointer
store_finish(ClawtTaskStore *self, GAsyncResult *result, gpointer tag,
             GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);
    g_return_val_if_fail(g_task_get_source_tag(G_TASK(result)) == tag, NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}

void
clawt_task_store_set_main_context(ClawtTaskStore *self, GMainContext *context)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    if (context != NULL)
        g_main_context_ref(context);

    /* The store's thread attaches its retry to it. */
    g_mutex_lock(&self->lock);
    g_clear_pointer(&self->context, g_main_context_unref);
    self->context = context;
    g_mutex_unlock(&self->lock);
}

void
clawt_task_store_retry(ClawtTaskStore *self)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    if (clawt_task_store_dup_unsaved(self, NULL) > 0)
        store_queue(self, "trying again", run_nothing, NULL, NULL);
}

void
clawt_task_store_settle_async(ClawtTaskStore      *self,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    store_async(self, clawt_task_store_settle_async, run_nothing, NULL, NULL,
                NULL, cancellable, callback, user_data);
}

guint
clawt_task_store_settle_finish(ClawtTaskStore *self, GAsyncResult *result,
                               gchar **reason)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);

    (void)store_finish(self, result, clawt_task_store_settle_async, NULL);
    return clawt_task_store_dup_unsaved(self, reason);
}

guint
clawt_task_store_dup_unsaved(ClawtTaskStore *self, gchar **reason)
{
    guint unsaved;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);

    g_mutex_lock(&self->lock);
    unsaved = self->unsaved;

    if (reason != NULL)
        *reason = g_strdup(self->unsaved_why);

    g_mutex_unlock(&self->lock);

    return unsaved;
}

void
clawt_task_store_flush(ClawtTaskStore *self)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    /* One more attempt at what is kept: at a stop, the last one. */
    clawt_task_store_retry(self);

    g_mutex_lock(&self->lock);

    while (self->pending > 0)
        g_cond_wait(&self->changed, &self->lock);

    g_mutex_unlock(&self->lock);
}

guint
clawt_task_store_get_pending(ClawtTaskStore *self)
{
    guint pending;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);

    g_mutex_lock(&self->lock);
    pending = self->pending;
    g_mutex_unlock(&self->lock);

    return pending;
}

guint
clawt_task_store_get_failures(ClawtTaskStore *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);

    return (guint)g_atomic_int_get((gint *)&self->failures);
}

void
clawt_task_store_set_delay_for_testing(ClawtTaskStore *self, guint delay_ms)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    self->delay_ms = delay_ms;
}

/* ── Loading the caller's copies, once, at open ───────────────────── */

static void
id_list_add(GHashTable *table, const gchar *key, const gchar *id)
{
    GPtrArray *ids = g_hash_table_lookup(table, key);
    guint i;

    if (ids == NULL) {
        ids = g_ptr_array_new_with_free_func(g_free);
        g_hash_table_insert(table, g_strdup(key), ids);
    }

    for (i = 0; i < ids->len; i++) {
        if (g_strcmp0(g_ptr_array_index(ids, i), id) == 0)
            return;
    }

    g_ptr_array_add(ids, g_strdup(id));
}

static void
id_list_remove(GHashTable *table, const gchar *key, const gchar *id)
{
    GPtrArray *ids = g_hash_table_lookup(table, key);
    guint i;

    if (ids == NULL)
        return;

    for (i = 0; i < ids->len; i++) {
        if (g_strcmp0(g_ptr_array_index(ids, i), id) == 0) {
            g_ptr_array_remove_index(ids, i);
            break;
        }
    }

    if (ids->len == 0)
        g_hash_table_remove(table, key);
}

static GPtrArray *
id_list_copy(GHashTable *table, const gchar *key)
{
    GPtrArray *ids = (key != NULL) ? g_hash_table_lookup(table, key) : NULL;
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    guint i;

    for (i = 0; ids != NULL && i < ids->len; i++)
        g_ptr_array_add(out, g_strdup(g_ptr_array_index(ids, i)));

    return out;
}

static ClawtVentureRef *
venture_ref_copy(const ClawtVentureRef *ref)
{
    ClawtVentureRef *copy = g_new0(ClawtVentureRef, 1);

    copy->task_id = g_strdup(ref->task_id);
    copy->instance = g_strdup(ref->instance);
    copy->ticket_id = ref->ticket_id;
    copy->organization_id = ref->organization_id;
    copy->version = ref->version;
    copy->snapshot = g_strdup(ref->snapshot);
    copy->state = g_strdup(ref->state);
    copy->reason = g_strdup(ref->reason);
    copy->url = g_strdup(ref->url);
    copy->updated_at = ref->updated_at;

    return copy;
}

/*
 * A deep copy of @object.  json_node_copy() shares an object's members
 * rather than copying them, and a copy the caller then changes must not
 * be the one this store keeps.
 */
static JsonObject *
json_object_deep_copy(JsonObject *object)
{
    g_autoptr(JsonNode) wrap = json_node_new(JSON_NODE_OBJECT);
    g_autoptr(JsonNode) parsed = NULL;
    g_autofree gchar *text = NULL;

    json_node_set_object(wrap, object);
    text = json_to_string(wrap, FALSE);
    parsed = json_from_string(text, NULL);

    return (parsed != NULL && JSON_NODE_HOLDS_OBJECT(parsed))
        ? json_object_ref(json_node_get_object(parsed)) : json_object_new();
}

static gint64 *
int64_key(gint64 value)
{
    gint64 *key = g_new(gint64, 1);

    *key = value;
    return key;
}

/* The caller's copies, read on the store's thread. */
typedef struct {
    GHashTable *open_tasks;
    GHashTable *blockers;
    GHashTable *dependents;
    GHashTable *deliveries;
    GHashTable *refs;
    GHashTable *note_refs;
    GHashTable *cursors;
    GHashTable *selinux;
    GHashTable *conditions;
    GHashTable *condition_logs;
    gint64      next_note_id;
} StoreCaches;

static sqlite3_stmt *
prepare(ClawtTaskStore *self, const gchar *sql)
{
    sqlite3_stmt *stmt = NULL;

    if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        g_warning("task store: %s: %s", sql, sqlite3_errmsg(self->db));
        return NULL;
    }

    return stmt;
}

#define COL_TEXT(stmt, i) ((const gchar *)sqlite3_column_text((stmt), (i)))

static gpointer
run_load_caches(ClawtTaskStore *self, gpointer args, GError **error)
{
    StoreCaches *c = args;
    sqlite3_stmt *stmt;

    (void)error;

    if ((stmt = prepare(self, "SELECT id FROM tasks WHERE finished_at = 0")))
    {
        while (sqlite3_step(stmt) == SQLITE_ROW)
            g_hash_table_add(c->open_tasks, g_strdup(COL_TEXT(stmt, 0)));
        sqlite3_finalize(stmt);
    }

    if ((stmt = prepare(self, "SELECT blocker, blocked FROM task_links "
                              "ORDER BY created_at, rowid"))) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            id_list_add(c->blockers, COL_TEXT(stmt, 1), COL_TEXT(stmt, 0));
            id_list_add(c->dependents, COL_TEXT(stmt, 0), COL_TEXT(stmt, 1));
        }
        sqlite3_finalize(stmt);
    }

    if ((stmt = prepare(self, "SELECT task_id, data FROM held_deliveries"))) {
        while (sqlite3_step(stmt) == SQLITE_ROW)
            g_hash_table_replace(c->deliveries, g_strdup(COL_TEXT(stmt, 0)),
                                 g_strdup(COL_TEXT(stmt, 1)));
        sqlite3_finalize(stmt);
    }

    if ((stmt = prepare(self,
            "SELECT task_id, instance, ticket_id, version, snapshot, state, "
            "  reason, url, updated_at, organization_id FROM venture_refs"))) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            ClawtVentureRef *ref = g_new0(ClawtVentureRef, 1);

            ref->task_id = g_strdup(COL_TEXT(stmt, 0));
            ref->instance = g_strdup(COL_TEXT(stmt, 1));
            ref->ticket_id = sqlite3_column_int64(stmt, 2);
            ref->version = sqlite3_column_int64(stmt, 3);
            ref->snapshot = g_strdup(COL_TEXT(stmt, 4));
            ref->state = g_strdup(COL_TEXT(stmt, 5));
            ref->reason = g_strdup(COL_TEXT(stmt, 6));
            ref->url = g_strdup(COL_TEXT(stmt, 7));
            ref->updated_at = sqlite3_column_int64(stmt, 8);
            ref->organization_id = sqlite3_column_int64(stmt, 9);
            g_hash_table_replace(c->refs, g_strdup(ref->task_id), ref);
        }
        sqlite3_finalize(stmt);
    }

    if ((stmt = prepare(self,
            "SELECT note_id, comment_id FROM venture_note_refs"))) {
        while (sqlite3_step(stmt) == SQLITE_ROW)
            g_hash_table_replace(c->note_refs,
                                 int64_key(sqlite3_column_int64(stmt, 0)),
                                 int64_key(sqlite3_column_int64(stmt, 1)));
        sqlite3_finalize(stmt);
    }

    if ((stmt = prepare(self, "SELECT key, value FROM venture_cursors"))) {
        while (sqlite3_step(stmt) == SQLITE_ROW)
            g_hash_table_replace(c->cursors, g_strdup(COL_TEXT(stmt, 0)),
                                 g_strdup(COL_TEXT(stmt, 1)));
        sqlite3_finalize(stmt);
    }

    if ((stmt = prepare(self, "SELECT team, level FROM team_selinux_levels")))
    {
        while (sqlite3_step(stmt) == SQLITE_ROW)
            g_hash_table_replace(c->selinux, g_strdup(COL_TEXT(stmt, 0)),
                                 g_strdup(COL_TEXT(stmt, 1)));
        sqlite3_finalize(stmt);
    }

    if ((stmt = prepare(self,
            "SELECT owner, was_true, consecutive_errors, incident_open, "
            "  fires_day, fires_count, last_fire_us, once_fired, "
            "  last_check_us, leaf_json FROM condition_state"))) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            JsonObject *out = json_object_new();
            const gchar *day = COL_TEXT(stmt, 4);
            const gchar *leaf = COL_TEXT(stmt, 9);
            g_autoptr(JsonNode) prior = NULL;

            json_object_set_boolean_member(out, "was_true",
                                           sqlite3_column_int(stmt, 1) != 0);
            json_object_set_int_member(out, "consecutive_errors",
                                       sqlite3_column_int64(stmt, 2));
            json_object_set_boolean_member(out, "incident_open",
                                           sqlite3_column_int(stmt, 3) != 0);

            if (day != NULL)
                json_object_set_string_member(out, "fires_day", day);

            json_object_set_int_member(out, "fires_count",
                                       sqlite3_column_int64(stmt, 5));
            json_object_set_int_member(out, "last_fire_us",
                                       sqlite3_column_int64(stmt, 6));
            json_object_set_boolean_member(out, "once_fired",
                                           sqlite3_column_int(stmt, 7) != 0);
            json_object_set_int_member(out, "last_check_us",
                                       sqlite3_column_int64(stmt, 8));

            prior = (leaf != NULL) ? json_from_string(leaf, NULL) : NULL;

            if (prior != NULL && JSON_NODE_HOLDS_OBJECT(prior))
                json_object_set_object_member(out, "prior",
                    json_object_ref(json_node_get_object(prior)));

            g_hash_table_replace(c->conditions, g_strdup(COL_TEXT(stmt, 0)),
                                 out);
        }
        sqlite3_finalize(stmt);
    }

    /* Oldest first; each routine's log is already pruned to its bound. */
    if ((stmt = prepare(self,
            "SELECT owner, at_us, result, fired, suppress, detail "
            "FROM condition_log ORDER BY id ASC"))) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const gchar *owner = COL_TEXT(stmt, 0);
            GPtrArray *log = g_hash_table_lookup(c->condition_logs, owner);

            if (log == NULL) {
                log = g_ptr_array_new_with_free_func(
                    (GDestroyNotify)json_object_unref);
                g_hash_table_insert(c->condition_logs, g_strdup(owner), log);
            }

            g_ptr_array_add(log, condition_row_new(
                sqlite3_column_int64(stmt, 1), COL_TEXT(stmt, 2),
                sqlite3_column_int(stmt, 3) != 0, COL_TEXT(stmt, 4),
                COL_TEXT(stmt, 5)));

            if (log->len > CLAWT_CONDITION_LOG_KEEP)
                g_ptr_array_remove_index(log, 0);
        }
        sqlite3_finalize(stmt);
    }

    if ((stmt = prepare(self, "SELECT MAX(id) FROM task_notes"))) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            c->next_note_id = sqlite3_column_int64(stmt, 0) + 1;
        sqlite3_finalize(stmt);
    }

    /*
     * And never below the highest id ever handed out.  The table is
     * AUTOINCREMENT, so sqlite_sequence remembers it after the notes that
     * held it are pruned; MAX(id) alone gave a pruned note's id to the
     * next note, and the VENTURE mirror, keyed on note ids, took the new
     * note for one already posted (VENTURE #829).
     */
    if ((stmt = prepare(self, "SELECT seq FROM sqlite_sequence "
                              "WHERE name = 'task_notes'"))) {
        if (sqlite3_step(stmt) == SQLITE_ROW &&
            sqlite3_column_int64(stmt, 0) + 1 > c->next_note_id)
            c->next_note_id = sqlite3_column_int64(stmt, 0) + 1;
        sqlite3_finalize(stmt);
    }

    if (c->next_note_id < 1)
        c->next_note_id = 1;

    return NULL;
}

static void
store_start_thread(ClawtTaskStore *self)
{
    StoreCaches caches = { 0 };

    self->pool = g_thread_pool_new(store_worker, self, 1, TRUE, NULL);

    caches.open_tasks = self->open_tasks;
    caches.blockers = self->blockers;
    caches.dependents = self->dependents;
    caches.deliveries = self->deliveries;
    caches.refs = self->refs;
    caches.note_refs = self->note_refs;
    caches.cursors = self->cursors;
    caches.selinux = self->selinux;
    caches.conditions = self->conditions;
    caches.condition_logs = self->condition_logs;

    /* Before anything is served: the caller is opening the store. */
    store_wait(self, run_load_caches, &caches, NULL, NULL);
    self->next_note_id = caches.next_note_id;
}

/* ── Tasks ─────────────────────────────────────────────────────────── */

typedef struct {
    ClawtTask *task;
    gchar     *what;
    gboolean   mirror;
} SaveArgs;

static void
save_args_free(SaveArgs *a)
{
    clawt_task_free(a->task);
    g_free(a->what);
    g_free(a);
}

static gpointer
run_save(ClawtTaskStore *self, gpointer args, GError **error)
{
    SaveArgs *a = args;

    db_save(self, a->task, a->what, a->mirror, error);
    return NULL;
}

gboolean
clawt_task_store_save(ClawtTaskStore  *self,
                      ClawtTask       *task,
                      const gchar     *what,
                      GError         **error)
{
    SaveArgs *a;
    const gchar *task_id;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(task != NULL, FALSE);

    (void)error;

    task_id = clawt_task_get_id(task);

    if (clawt_task_get_finished_at(task) == 0)
        g_hash_table_add(self->open_tasks, g_strdup(task_id));
    else
        g_hash_table_remove(self->open_tasks, task_id);

    /*
     * A copy, because the task goes on changing on this thread while the
     * row is written on the store's; and the skip test asked here, since
     * it is the daemon's code and runs on the daemon's thread.
     */
    a = g_new0(SaveArgs, 1);
    a->task = clawt_task_copy(task);
    a->what = g_strdup(what);
    a->mirror = mirrors(self, task_id);
    store_queue(self, "saving a task", run_save, a,
                (GDestroyNotify)save_args_free);

    return TRUE;
}

typedef struct {
    gchar         *task_id;
    ClawtTaskState state;
    gchar         *what;
} JournalArgs;

static void
journal_args_free(JournalArgs *a)
{
    g_free(a->task_id);
    g_free(a->what);
    g_free(a);
}

static gpointer
run_add_journal(ClawtTaskStore *self, gpointer args, GError **error)
{
    JournalArgs *a = args;

    db_add_journal(self, a->task_id, a->state, a->what, error);
    return NULL;
}

gboolean
clawt_task_store_add_journal(ClawtTaskStore  *self,
                             const gchar     *task_id,
                             ClawtTaskState   state,
                             const gchar     *what,
                             GError         **error)
{
    JournalArgs *a;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(task_id != NULL, FALSE);

    (void)error;

    a = g_new0(JournalArgs, 1);
    a->task_id = g_strdup(task_id);
    a->state = state;
    a->what = g_strdup(what);
    store_queue(self, "adding a journal row", run_add_journal, a,
                (GDestroyNotify)journal_args_free);

    return TRUE;
}

/* One string argument: a task id, a project, an owner. */
static gpointer
run_get(ClawtTaskStore *self, gpointer args, GError **error)
{
    (void)error;

    return db_get(self, args);
}

void
clawt_task_store_get_async(ClawtTaskStore      *self,
                           const gchar         *task_id,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(task_id != NULL);

    store_async(self, clawt_task_store_get_async, run_get,
                g_strdup(task_id), g_free,
                (GDestroyNotify)clawt_task_free, cancellable, callback,
                user_data);
}

ClawtTask *
clawt_task_store_get_finish(ClawtTaskStore  *self,
                            GAsyncResult    *result,
                            GError         **error)
{
    return store_finish(self, result, clawt_task_store_get_async, error);
}

ClawtTask *
clawt_task_store_get(ClawtTaskStore *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    if (task_id == NULL)
        return NULL;

    return store_wait(self, run_get, g_strdup(task_id), g_free, NULL);
}

static gpointer
run_load_live(ClawtTaskStore *self, gpointer args, GError **error)
{
    return db_load_live(self, *(gint64 *)args, error);
}

GPtrArray *
clawt_task_store_load_live(ClawtTaskStore  *self,
                           gint64           finished_since,
                           GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return store_wait(self, run_load_live, int64_key(finished_since),
                      g_free, error);
}

/* A query, copied: the caller's strings do not outlive the call. */
typedef struct {
    ClawtTaskQuery query;
    gchar         *assignee;
    gchar         *origin;
    gchar         *before_id;
} ListArgs;

static void
list_args_free(ListArgs *a)
{
    g_free(a->assignee);
    g_free(a->origin);
    g_free(a->before_id);
    g_free(a);
}

static ListArgs *
list_args_new(const ClawtTaskQuery *query)
{
    ListArgs *a = g_new0(ListArgs, 1);

    a->query.state = -1;

    if (query != NULL) {
        a->query = *query;
        a->assignee = g_strdup(query->assignee);
        a->query.assignee = a->assignee;
        a->origin = g_strdup(query->origin);
        a->query.origin = a->origin;
        a->before_id = g_strdup(query->before_id);
        a->query.before_id = a->before_id;
    }

    return a;
}

static gpointer
run_list_page(ClawtTaskStore *self, gpointer args, GError **error)
{
    return db_list(self, &((ListArgs *)args)->query, error);
}

static gpointer
run_list(ClawtTaskStore *self, gpointer args, GError **error)
{
    g_autoptr(ClawtTaskPage) page = db_list(self, &((ListArgs *)args)->query,
                                            error);

    return page != NULL ? g_ptr_array_ref(page->tasks) : NULL;
}

ClawtTaskPage *
clawt_task_store_list_page(ClawtTaskStore        *self,
                           const ClawtTaskQuery  *query,
                           GError               **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return store_wait(self, run_list_page, list_args_new(query),
                      (GDestroyNotify)list_args_free, error);
}

void
clawt_task_store_list_page_async(ClawtTaskStore       *self,
                                 const ClawtTaskQuery *query,
                                 GCancellable         *cancellable,
                                 GAsyncReadyCallback   callback,
                                 gpointer              user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    store_async(self, clawt_task_store_list_page_async, run_list_page,
                list_args_new(query), (GDestroyNotify)list_args_free,
                (GDestroyNotify)clawt_task_page_free, cancellable, callback,
                user_data);
}

ClawtTaskPage *
clawt_task_store_list_page_finish(ClawtTaskStore  *self,
                                  GAsyncResult    *result,
                                  GError         **error)
{
    return store_finish(self, result, clawt_task_store_list_page_async,
                        error);
}

GPtrArray *
clawt_task_store_list(ClawtTaskStore        *self,
                      const ClawtTaskQuery  *query,
                      GError               **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return store_wait(self, run_list, list_args_new(query),
                      (GDestroyNotify)list_args_free, error);
}

void
clawt_task_store_list_async(ClawtTaskStore       *self,
                            const ClawtTaskQuery *query,
                            GCancellable         *cancellable,
                            GAsyncReadyCallback   callback,
                            gpointer              user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    store_async(self, clawt_task_store_list_async, run_list,
                list_args_new(query), (GDestroyNotify)list_args_free,
                (GDestroyNotify)g_ptr_array_unref, cancellable, callback,
                user_data);
}

GPtrArray *
clawt_task_store_list_finish(ClawtTaskStore  *self,
                             GAsyncResult    *result,
                             GError         **error)
{
    return store_finish(self, result, clawt_task_store_list_async, error);
}

typedef struct {
    gchar *project;
    gint64 since;
} ProjectArgs;

static void
project_args_free(ProjectArgs *a)
{
    g_free(a->project);
    g_free(a);
}

static gpointer
run_project_tasks(ClawtTaskStore *self, gpointer args, GError **error)
{
    ProjectArgs *a = args;

    return db_project_tasks(self, a->project, a->since, error);
}

static ProjectArgs *
project_args_new(const gchar *project, gint64 since)
{
    ProjectArgs *a = g_new0(ProjectArgs, 1);

    a->project = g_strdup(project);
    a->since = since;
    return a;
}

GPtrArray *
clawt_task_store_project_tasks(ClawtTaskStore  *self,
                               const gchar     *project,
                               gint64           since,
                               GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(project != NULL, NULL);

    return store_wait(self, run_project_tasks,
                      project_args_new(project, since),
                      (GDestroyNotify)project_args_free, error);
}

void
clawt_task_store_project_tasks_async(ClawtTaskStore      *self,
                                     const gchar         *project,
                                     gint64               since,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(project != NULL);

    store_async(self, clawt_task_store_project_tasks_async,
                run_project_tasks, project_args_new(project, since),
                (GDestroyNotify)project_args_free,
                (GDestroyNotify)g_ptr_array_unref, cancellable, callback,
                user_data);
}

GPtrArray *
clawt_task_store_project_tasks_finish(ClawtTaskStore  *self,
                                      GAsyncResult    *result,
                                      GError         **error)
{
    return store_finish(self, result, clawt_task_store_project_tasks_async,
                        error);
}

static gpointer
run_journal(ClawtTaskStore *self, gpointer args, GError **error)
{
    return db_journal(self, args, error);
}

JsonNode *
clawt_task_store_journal(ClawtTaskStore  *self,
                         const gchar     *task_id,
                         GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(task_id != NULL, NULL);

    return store_wait(self, run_journal, g_strdup(task_id), g_free, error);
}

void
clawt_task_store_journal_async(ClawtTaskStore      *self,
                               const gchar         *task_id,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(task_id != NULL);

    store_async(self, clawt_task_store_journal_async, run_journal,
                g_strdup(task_id), g_free, (GDestroyNotify)json_node_unref,
                cancellable, callback, user_data);
}

JsonNode *
clawt_task_store_journal_finish(ClawtTaskStore  *self,
                                GAsyncResult    *result,
                                GError         **error)
{
    return store_finish(self, result, clawt_task_store_journal_async, error);
}

static gpointer
run_prune(ClawtTaskStore *self, gpointer args, GError **error)
{
    guint removed = db_prune(self, *(gint64 *)args, error);

    return GUINT_TO_POINTER(removed + 1);
}

void
clawt_task_store_prune_async(ClawtTaskStore      *self,
                             gint64               finished_before,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    store_async(self, clawt_task_store_prune_async, run_prune,
                int64_key(finished_before), g_free, NULL, cancellable,
                callback, user_data);
}

guint
clawt_task_store_prune_finish(ClawtTaskStore  *self,
                              GAsyncResult    *result,
                              GError         **error)
{
    gpointer value = store_finish(self, result, clawt_task_store_prune_async,
                                  error);

    return (value != NULL) ? GPOINTER_TO_UINT(value) - 1 : 0;
}

guint
clawt_task_store_prune(ClawtTaskStore  *self,
                       gint64           finished_before,
                       GError         **error)
{
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);

    value = store_wait(self, run_prune, int64_key(finished_before), g_free,
                       error);

    return (value != NULL) ? GPOINTER_TO_UINT(value) - 1 : 0;
}

/* ── Notes ─────────────────────────────────────────────────────────── */

typedef struct {
    gint64   id;
    gint64   at;
    gchar   *task_id;
    gchar   *author;
    gchar   *kind;
    gchar   *body;
    gboolean mirror;
} NoteArgs;

static void
note_args_free(NoteArgs *a)
{
    g_free(a->task_id);
    g_free(a->author);
    g_free(a->kind);
    g_free(a->body);
    g_free(a);
}

static gpointer
run_add_note(ClawtTaskStore *self, gpointer args, GError **error)
{
    NoteArgs *a = args;

    db_add_note(self, a->id, a->at, a->task_id, a->author, a->kind, a->body,
                a->mirror, error);
    return NULL;
}

gint64
clawt_task_store_add_note(ClawtTaskStore  *self,
                          const gchar     *task_id,
                          const gchar     *author,
                          const gchar     *kind,
                          const gchar     *body,
                          GError         **error)
{
    NoteArgs *a;
    gint64 id;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);
    g_return_val_if_fail(task_id != NULL, 0);
    g_return_val_if_fail(kind != NULL, 0);
    g_return_val_if_fail(body != NULL, 0);

    (void)error;

    a = g_new0(NoteArgs, 1);
    a->id = self->next_note_id++;
    a->at = now_seconds();
    a->task_id = g_strdup(task_id);
    a->author = g_strdup(author);
    a->kind = g_strdup(kind);
    a->body = g_strdup(body);
    a->mirror = mirrors(self, task_id);
    id = a->id;

    /* The job is the store thread's once queued: not read after. */
    store_queue(self, "adding a task note", run_add_note, a,
                (GDestroyNotify)note_args_free);

    return id;
}

static gpointer
run_notes(ClawtTaskStore *self, gpointer args, GError **error)
{
    return db_notes(self, args, error);
}

JsonNode *
clawt_task_store_notes(ClawtTaskStore  *self,
                       const gchar     *task_id,
                       GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(task_id != NULL, NULL);

    return store_wait(self, run_notes, g_strdup(task_id), g_free, error);
}

void
clawt_task_store_notes_async(ClawtTaskStore      *self,
                             const gchar         *task_id,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(task_id != NULL);

    store_async(self, clawt_task_store_notes_async, run_notes,
                g_strdup(task_id), g_free, (GDestroyNotify)json_node_unref,
                cancellable, callback, user_data);
}

JsonNode *
clawt_task_store_notes_finish(ClawtTaskStore  *self,
                              GAsyncResult    *result,
                              GError         **error)
{
    return store_finish(self, result, clawt_task_store_notes_async, error);
}

static gpointer
run_note(ClawtTaskStore *self, gpointer args, GError **error)
{
    (void)error;

    return db_note(self, *(gint64 *)args);
}

JsonNode *
clawt_task_store_note(ClawtTaskStore *self, gint64 note_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return store_wait(self, run_note, int64_key(note_id), g_free, NULL);
}

void
clawt_task_store_note_async(ClawtTaskStore      *self,
                            gint64               note_id,
                            GCancellable        *cancellable,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    store_async(self, clawt_task_store_note_async, run_note,
                int64_key(note_id), g_free, (GDestroyNotify)json_node_unref,
                cancellable, callback, user_data);
}

JsonNode *
clawt_task_store_note_finish(ClawtTaskStore  *self,
                             GAsyncResult    *result,
                             GError         **error)
{
    return store_finish(self, result, clawt_task_store_note_async, error);
}

/* ── Links and held deliveries: answered from memory ──────────────── */

typedef struct {
    gchar *a;
    gchar *b;
} TwoText;

static void
two_text_free(TwoText *t)
{
    g_free(t->a);
    g_free(t->b);
    g_free(t);
}

static TwoText *
two_text_new(const gchar *a, const gchar *b)
{
    TwoText *t = g_new0(TwoText, 1);

    t->a = g_strdup(a);
    t->b = g_strdup(b);
    return t;
}

static gpointer
run_add_link(ClawtTaskStore *self, gpointer args, GError **error)
{
    TwoText *t = args;

    db_add_link(self, t->a, t->b, error);
    return NULL;
}

gboolean
clawt_task_store_add_link(ClawtTaskStore  *self,
                          const gchar     *blocker,
                          const gchar     *blocked,
                          GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(blocker != NULL && blocked != NULL, FALSE);

    (void)error;

    id_list_add(self->blockers, blocked, blocker);
    id_list_add(self->dependents, blocker, blocked);
    store_queue(self, "adding a task link", run_add_link,
                two_text_new(blocker, blocked),
                (GDestroyNotify)two_text_free);

    return TRUE;
}

static gpointer
run_remove_link(ClawtTaskStore *self, gpointer args, GError **error)
{
    TwoText *t = args;

    db_remove_link(self, t->a, t->b, error);
    return NULL;
}

gboolean
clawt_task_store_remove_link(ClawtTaskStore  *self,
                             const gchar     *blocker,
                             const gchar     *blocked,
                             GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(blocker != NULL && blocked != NULL, FALSE);

    (void)error;

    id_list_remove(self->blockers, blocked, blocker);
    id_list_remove(self->dependents, blocker, blocked);
    store_queue(self, "removing a task link", run_remove_link,
                two_text_new(blocker, blocked),
                (GDestroyNotify)two_text_free);

    return TRUE;
}

GPtrArray *
clawt_task_store_blockers_of(ClawtTaskStore *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return id_list_copy(self->blockers, task_id);
}

GPtrArray *
clawt_task_store_blocked_by(ClawtTaskStore *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return id_list_copy(self->dependents, task_id);
}

static gpointer
run_hold_delivery(ClawtTaskStore *self, gpointer args, GError **error)
{
    TwoText *t = args;

    run_text2(self, "INSERT OR REPLACE INTO held_deliveries (task_id, data) "
                    "VALUES (?, ?)", t->a, t->b, error);
    return NULL;
}

gboolean
clawt_task_store_hold_delivery(ClawtTaskStore  *self,
                               const gchar     *task_id,
                               JsonNode        *delivery,
                               GError         **error)
{
    gchar *text;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(task_id != NULL && delivery != NULL, FALSE);

    (void)error;

    text = json_to_string(delivery, FALSE);
    g_hash_table_replace(self->deliveries, g_strdup(task_id), g_strdup(text));
    store_queue(self, "holding a delivery", run_hold_delivery,
                two_text_new(task_id, text), (GDestroyNotify)two_text_free);
    g_free(text);

    return TRUE;
}

static gpointer
run_drop_delivery(ClawtTaskStore *self, gpointer args, GError **error)
{
    run_text2(self, "DELETE FROM held_deliveries WHERE task_id = ?", args,
              NULL, error);
    return NULL;
}

JsonNode *
clawt_task_store_take_delivery(ClawtTaskStore *self, const gchar *task_id)
{
    const gchar *text;
    JsonNode *node;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    text = (task_id != NULL) ? g_hash_table_lookup(self->deliveries, task_id)
                             : NULL;

    if (text == NULL)
        return NULL;

    node = json_from_string(text, NULL);

    /* Taken, not read: a delivery released twice is work done twice. */
    g_hash_table_remove(self->deliveries, task_id);
    store_queue(self, "releasing a delivery", run_drop_delivery,
                g_strdup(task_id), g_free);

    return node;
}

JsonNode *
clawt_task_store_peek_delivery(ClawtTaskStore *self, const gchar *task_id)
{
    const gchar *text;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    text = (task_id != NULL) ? g_hash_table_lookup(self->deliveries, task_id)
                             : NULL;

    return text != NULL ? json_from_string(text, NULL) : NULL;
}

gboolean
clawt_task_store_has_delivery(ClawtTaskStore *self, const gchar *task_id)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    return task_id != NULL &&
           g_hash_table_contains(self->deliveries, task_id);
}

void
clawt_task_store_edit_held_body(ClawtTaskStore *self, const gchar *task_id,
                                const gchar *from, const gchar *to)
{
    const gchar *text;
    const gchar *body;
    g_autoptr(JsonNode) node = NULL;
    g_autofree gchar *start = NULL;
    g_autofree gchar *edited = NULL;

    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(task_id != NULL && from != NULL && to != NULL);

    text = g_hash_table_lookup(self->deliveries, task_id);
    node = text != NULL ? json_from_string(text, NULL) : NULL;

    if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
        return;

    body = json_object_get_string_member_with_default(
        json_node_get_object(node), "body", "");

    if (*from == '\0' || !g_str_has_suffix(body, from))
        return;

    start = g_strndup(body, strlen(body) - strlen(from));
    edited = g_strconcat(start, to, NULL);
    json_object_set_string_member(json_node_get_object(node), "body", edited);
    clawt_task_store_hold_delivery(self, task_id, node, NULL);
}

/*
 * @job is about to be kept.  When it saves a task whose earlier save is
 * kept too, the earlier copy of the task says nothing any more: only what
 * it would have put in the journal is left of it.  A task's row can hold
 * a long prompt, so without this a disk that stays full for a day would
 * be paid for in memory, once per change.
 *
 * Not past a kept note of the same task: the save is what puts the task
 * in the mirror's outbox, and left to the later one it would land behind
 * the note, whose comment would then go out before its ticket is made.
 */
static void
backlog_supersede(ClawtTaskStore *self, StoreJob *job)
{
    SaveArgs *later;
    GList *l;

    if (job->run != run_save)
        return;

    later = job->args;

    for (l = self->backlog.tail; l != NULL; l = l->prev) {
        StoreJob *kept = l->data;
        SaveArgs *earlier;
        JournalArgs *line;

        if (kept->run == run_add_note &&
            g_strcmp0(((NoteArgs *)kept->args)->task_id,
                      clawt_task_get_id(later->task)) == 0)
            return;

        if (kept->run != run_save)
            continue;

        earlier = kept->args;

        if (g_strcmp0(clawt_task_get_id(earlier->task),
                      clawt_task_get_id(later->task)) != 0)
            continue;

        later->mirror |= earlier->mirror;

        /* A field only, or a move the later save journals itself. */
        if (earlier->what == NULL && clawt_task_get_state(earlier->task) ==
            clawt_task_get_state(later->task)) {
            store_job_free(kept);
            g_queue_delete_link(&self->backlog, l);
            return;
        }

        line = g_new0(JournalArgs, 1);
        line->task_id = g_strdup(clawt_task_get_id(earlier->task));
        line->state = clawt_task_get_state(earlier->task);
        line->what = g_steal_pointer(&earlier->what);

        save_args_free(earlier);
        kept->run = run_add_journal;
        kept->args = line;
        kept->args_free = (GDestroyNotify)journal_args_free;
        return;
    }
}

typedef struct {
    gchar *from;
    gchar *to;
    gchar *old_workspace;   /* NULL when it did not move */
    gchar *new_workspace;
} RenameArgs;

static void
rename_args_free(RenameArgs *a)
{
    g_free(a->from);
    g_free(a->to);
    g_free(a->old_workspace);
    g_free(a->new_workspace);
    g_free(a);
}

/*
 * The rows of tasks that are not in memory any more -- finished long
 * enough ago -- and the authors of notes.  No journal entry and no row
 * for the VENTURE mirror: nothing happened to these tasks.
 *
 * Two passes, since a row is not updated under the statement reading it.
 */
static gpointer
run_rename_agent(ClawtTaskStore *self, gpointer args, GError **error)
{
    RenameArgs *a = args;
    g_autoptr(GPtrArray) changed = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_task_free);
    sqlite3_stmt *stmt = NULL;
    gboolean ok = FALSE;
    guint i;

    if (!exec(self, "BEGIN IMMEDIATE", error))
        return NULL;

    /* instr() only narrows it: clawt_task_rename_agent() decides. */
    if (sqlite3_prepare_v2(self->db,
            "SELECT id, data FROM tasks WHERE instr(data, ?1) > 0", -1, &stmt,
            NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "reading tasks to rename");
        goto out;
    }

    sqlite3_bind_text(stmt, 1, a->from, -1, SQLITE_TRANSIENT);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        g_autoptr(ClawtTask) task = task_from_text_or_warn(
            (const gchar *)sqlite3_column_text(stmt, 0),
            (const gchar *)sqlite3_column_text(stmt, 1));
        gboolean named;

        if (task == NULL)
            continue;

        named = clawt_task_rename_agent(task, a->from, a->to);

        if (a->old_workspace != NULL)
            named |= clawt_task_move_workspace(task, a->old_workspace,
                                               a->new_workspace);

        if (named)
            g_ptr_array_add(changed, g_steal_pointer(&task));
    }

    g_clear_pointer(&stmt, sqlite3_finalize);

    if (sqlite3_prepare_v2(self->db,
            "UPDATE tasks SET assignee = ?1, origin = ?2, data = ?3 "
            "WHERE id = ?4", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "preparing to rename tasks");
        goto out;
    }

    for (i = 0; i < changed->len; i++) {
        ClawtTask *task = g_ptr_array_index(changed, i);
        g_autoptr(JsonNode) node = clawt_task_to_json(task);
        g_autofree gchar *data = json_to_string(node, FALSE);

        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, clawt_task_get_assignee(task), -1,
                          SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, clawt_task_get_origin(task), -1,
                          SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, data, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, clawt_task_get_id(task), -1,
                          SQLITE_TRANSIENT);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            set_sqlite_error(error, self->db, "renaming a task's agent");
            goto out;
        }
    }

    ok = run_text2(self, "UPDATE task_notes SET author = ?2 WHERE author = ?1",
                   a->from, a->to, error);

out:
    g_clear_pointer(&stmt, sqlite3_finalize);

    if (!ok || !exec(self, "COMMIT", error))
        sqlite3_exec(self->db, "ROLLBACK", NULL, NULL, NULL);

    return NULL;
}

void
clawt_task_store_rename_agent(ClawtTaskStore *self,
                              const gchar    *from,
                              const gchar    *to,
                              const gchar    *old_workspace,
                              const gchar    *new_workspace)
{
    static const gchar *const members[] = { "from", "target" };
    g_autoptr(GList) held = NULL;
    RenameArgs *a;
    GList *l;

    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(from != NULL && to != NULL);
    g_return_if_fail((old_workspace == NULL) == (new_workspace == NULL));

    held = g_hash_table_get_keys(self->deliveries);

    for (l = held; l != NULL; l = l->next) {
        /* Holding it again replaces the key this came from. */
        g_autofree gchar *task_id = g_strdup(l->data);
        g_autoptr(JsonNode) node = json_from_string(
            g_hash_table_lookup(self->deliveries, task_id), NULL);
        g_autofree gchar *turn_room = NULL;
        JsonObject *delivery;
        gboolean changed = FALSE;
        guint i;

        if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
            continue;

        delivery = json_node_get_object(node);

        /* Each of these is an agent, or a room that may be the agent's. */
        for (i = 0; i < G_N_ELEMENTS(members); i++) {
            const gchar *value = json_object_get_string_member_with_default(
                delivery, members[i], NULL);
            g_autofree gchar *room = clawt_room_id_rename_agent(value, from,
                                                                to);

            if (g_strcmp0(value, from) != 0 && room == NULL)
                continue;

            json_object_set_string_member(delivery, members[i],
                                          room != NULL ? room : to);
            changed = TRUE;
        }

        turn_room = clawt_room_id_rename_agent(
            json_object_get_string_member_with_default(delivery, "turn_room",
                                                       NULL), from, to);

        if (turn_room != NULL) {
            json_object_set_string_member(delivery, "turn_room", turn_room);
            changed = TRUE;
        }

        if (changed)
            clawt_task_store_hold_delivery(self, task_id, node, NULL);
    }

    a = g_new0(RenameArgs, 1);
    a->from = g_strdup(from);
    a->to = g_strdup(to);
    a->old_workspace = g_strdup(old_workspace);
    a->new_workspace = g_strdup(new_workspace);
    store_queue(self, "renaming an agent", run_rename_agent, a,
                (GDestroyNotify)rename_args_free);
}

/* ── Incidents ─────────────────────────────────────────────────────── */

typedef struct {
    gchar *id;
    gint64 opened_at;
    gchar *text;
} IncidentArgs;

static void
incident_args_free(IncidentArgs *a)
{
    g_free(a->id);
    g_free(a->text);
    g_free(a);
}

static gpointer
run_save_incident(ClawtTaskStore *self, gpointer args, GError **error)
{
    IncidentArgs *a = args;
    g_autoptr(JsonNode) node = json_from_string(a->text, NULL);

    if (node != NULL)
        db_save_incident(self, a->id, a->opened_at, node, error);
    return NULL;
}

gboolean
clawt_task_store_save_incident(ClawtTaskStore  *self,
                               const gchar     *incident_id,
                               gint64           opened_at,
                               JsonNode        *data,
                               GError         **error)
{
    IncidentArgs *a;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(incident_id != NULL, FALSE);
    g_return_val_if_fail(data != NULL, FALSE);

    (void)error;

    a = g_new0(IncidentArgs, 1);
    a->id = g_strdup(incident_id);
    a->opened_at = opened_at;
    a->text = json_to_string(data, FALSE);
    store_queue(self, "saving an incident", run_save_incident, a,
                (GDestroyNotify)incident_args_free);

    return TRUE;
}

static gpointer
run_delete_incident(ClawtTaskStore *self, gpointer args, GError **error)
{
    db_delete_incident(self, args, error);
    return NULL;
}

gboolean
clawt_task_store_delete_incident(ClawtTaskStore  *self,
                                 const gchar     *incident_id,
                                 GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(incident_id != NULL, FALSE);

    (void)error;

    store_queue(self, "deleting an incident", run_delete_incident,
                g_strdup(incident_id), g_free);
    return TRUE;
}

static gpointer
run_load_incidents(ClawtTaskStore *self, gpointer args, GError **error)
{
    (void)args;

    return db_load_incidents(self, error);
}

GPtrArray *
clawt_task_store_load_incidents(ClawtTaskStore  *self,
                                GError         **error)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return store_wait(self, run_load_incidents, NULL, NULL, error);
}

/* ── The VENTURE mirror's outbox ───────────────────────────────────── */

typedef struct {
    gint64 now;
    guint  limit;
} DueArgs;

static gpointer
run_outbox_due(ClawtTaskStore *self, gpointer args, GError **error)
{
    DueArgs *a = args;

    return db_outbox_due(self, a->now, a->limit, error);
}

/*
 * Due by the clock when the read runs, not when it was asked for: a
 * save queued before the read is stamped due as it runs, which can be a
 * second later than the asking.
 */
static gpointer
run_outbox_due_now(ClawtTaskStore *self, gpointer args, GError **error)
{
    DueArgs *a = args;

    return db_outbox_due(self, g_get_real_time() / G_USEC_PER_SEC, a->limit,
                         error);
}

GPtrArray *
clawt_task_store_outbox_due(ClawtTaskStore  *self,
                            gint64           now,
                            guint            limit,
                            GError         **error)
{
    DueArgs *a;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    a = g_new0(DueArgs, 1);
    a->now = now;
    a->limit = limit;
    return store_wait(self, run_outbox_due, a, g_free, error);
}

void
clawt_task_store_outbox_due_async(ClawtTaskStore      *self,
                                  guint                limit,
                                  GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data)
{
    DueArgs *a;

    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    a = g_new0(DueArgs, 1);
    a->limit = limit;
    store_async(self, clawt_task_store_outbox_due_async, run_outbox_due_now, a,
                g_free, (GDestroyNotify)g_ptr_array_unref, cancellable,
                callback, user_data);
}

GPtrArray *
clawt_task_store_outbox_due_finish(ClawtTaskStore  *self,
                                   GAsyncResult    *result,
                                   GError         **error)
{
    return store_finish(self, result, clawt_task_store_outbox_due_async,
                        error);
}

typedef struct {
    gint64 id;
    gint64 gen;
    gint   attempts;
    gint64 next_at;
    gchar *why;
    gint   op;        /* 0 finish, 1 retry, 2 kill */
} OutboxArgs;

static void
outbox_args_free(OutboxArgs *a)
{
    g_free(a->why);
    g_free(a);
}

static gpointer
run_outbox(ClawtTaskStore *self, gpointer args, GError **error)
{
    OutboxArgs *a = args;
    gboolean ok;

    if (a->op == 0)
        ok = db_outbox_finish(self, a->id, a->gen);
    else if (a->op == 1)
        ok = db_outbox_retry(self, a->id, a->attempts, a->next_at, a->why);
    else
        ok = db_outbox_kill(self, a->id, a->why);

    if (!ok)
        set_sqlite_error(error, self->db, "updating an outbox row");
    return NULL;
}

static void
outbox_queue(ClawtTaskStore *self, gint op, gint64 id, gint64 gen,
             gint attempts, gint64 next_at, const gchar *why)
{
    OutboxArgs *a = g_new0(OutboxArgs, 1);

    a->op = op;
    a->id = id;
    a->gen = gen;
    a->attempts = attempts;
    a->next_at = next_at;
    a->why = g_strdup(why);
    store_queue(self, "updating an outbox row", run_outbox, a,
                (GDestroyNotify)outbox_args_free);
}

gboolean
clawt_task_store_outbox_finish(ClawtTaskStore *self, gint64 id, gint64 gen)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    outbox_queue(self, 0, id, gen, 0, 0, NULL);
    return TRUE;
}

gboolean
clawt_task_store_outbox_retry(ClawtTaskStore *self, gint64 id,
                              gint attempts, gint64 next_at,
                              const gchar *why)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    outbox_queue(self, 1, id, 0, attempts, next_at, why);
    return TRUE;
}

gboolean
clawt_task_store_outbox_kill(ClawtTaskStore *self, gint64 id,
                             const gchar *why)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    outbox_queue(self, 2, id, 0, 0, 0, why);
    return TRUE;
}

static gpointer
run_outbox_revive(ClawtTaskStore *self, gpointer args, GError **error)
{
    (void)error;

    return GUINT_TO_POINTER(db_outbox_revive(self, args) + 1);
}

guint
clawt_task_store_outbox_revive(ClawtTaskStore *self, const gchar *task_id)
{
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);
    g_return_val_if_fail(task_id != NULL, 0);

    value = store_wait(self, run_outbox_revive, g_strdup(task_id), g_free,
                       NULL);
    return (value != NULL) ? GPOINTER_TO_UINT(value) - 1 : 0;
}

void
clawt_task_store_outbox_revive_async(ClawtTaskStore      *self,
                                     const gchar         *task_id,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(task_id != NULL);

    store_async(self, clawt_task_store_outbox_revive_async,
                run_outbox_revive, g_strdup(task_id), g_free, NULL,
                cancellable, callback, user_data);
}

guint
clawt_task_store_outbox_revive_finish(ClawtTaskStore  *self,
                                      GAsyncResult    *result,
                                      GError         **error)
{
    gpointer value = store_finish(self, result,
                                  clawt_task_store_outbox_revive_async,
                                  error);

    return (value != NULL) ? GPOINTER_TO_UINT(value) - 1 : 0;
}

void
clawt_venture_outbox_state_free(ClawtVentureOutboxState *state)
{
    if (state == NULL)
        return;

    g_free(state->last_error);
    g_free(state);
}

static gpointer
run_outbox_state(ClawtTaskStore *self, gpointer args, GError **error)
{
    ClawtVentureOutboxState *state = g_new0(ClawtVentureOutboxState, 1);

    (void)error;

    db_outbox_state(self, args, &state->queued, &state->dead,
                    &state->last_error);
    return state;
}

void
clawt_task_store_outbox_state(ClawtTaskStore  *self,
                              const gchar     *task_id,
                              guint           *queued,
                              guint           *dead,
                              gchar          **last_error)
{
    ClawtVentureOutboxState *state;

    g_return_if_fail(CLAWT_IS_TASK_STORE(self));

    state = store_wait(self, run_outbox_state, g_strdup(task_id), g_free,
                       NULL);

    if (queued != NULL)
        *queued = state->queued;
    if (dead != NULL)
        *dead = state->dead;
    if (last_error != NULL)
        *last_error = g_steal_pointer(&state->last_error);

    clawt_venture_outbox_state_free(state);
}

void
clawt_task_store_outbox_state_async(ClawtTaskStore      *self,
                                    const gchar         *task_id,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(task_id != NULL);

    store_async(self, clawt_task_store_outbox_state_async, run_outbox_state,
                g_strdup(task_id), g_free,
                (GDestroyNotify)clawt_venture_outbox_state_free, cancellable,
                callback, user_data);
}

ClawtVentureOutboxState *
clawt_task_store_outbox_state_finish(ClawtTaskStore  *self,
                                     GAsyncResult    *result,
                                     GError         **error)
{
    return store_finish(self, result, clawt_task_store_outbox_state_async,
                        error);
}

/* ── The VENTURE mirror's refs, cursors and comment ids: memory ───── */

ClawtVentureRef *
clawt_task_store_venture_ref(ClawtTaskStore *self, const gchar *task_id)
{
    const ClawtVentureRef *ref;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(task_id != NULL, NULL);

    ref = g_hash_table_lookup(self->refs, task_id);
    return (ref != NULL) ? venture_ref_copy(ref) : NULL;
}

static gpointer
run_put_venture_ref(ClawtTaskStore *self, gpointer args, GError **error)
{
    db_put_venture_ref(self, args, error);
    return NULL;
}

gboolean
clawt_task_store_put_venture_ref(ClawtTaskStore        *self,
                                 const ClawtVentureRef *ref,
                                 GError               **error)
{
    ClawtVentureRef *copy;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(ref != NULL && ref->task_id != NULL, FALSE);
    g_return_val_if_fail(ref->state != NULL, FALSE);

    (void)error;

    copy = venture_ref_copy(ref);
    copy->updated_at = now_seconds();
    g_hash_table_replace(self->refs, g_strdup(copy->task_id), copy);
    store_queue(self, "saving a VENTURE ref", run_put_venture_ref,
                venture_ref_copy(copy),
                (GDestroyNotify)clawt_venture_ref_free);

    return TRUE;
}

gchar *
clawt_task_store_venture_cursor(ClawtTaskStore *self, const gchar *key)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    return (key != NULL) ? g_strdup(g_hash_table_lookup(self->cursors, key))
                         : NULL;
}

static gpointer
run_put_venture_cursor(ClawtTaskStore *self, gpointer args, GError **error)
{
    TwoText *t = args;

    run_text2(self, "INSERT OR REPLACE INTO venture_cursors (key, value) "
                    "VALUES (?, ?)", t->a, t->b, error);
    return NULL;
}

void
clawt_task_store_put_venture_cursor(ClawtTaskStore *self, const gchar *key,
                                    const gchar *value)
{
    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(key != NULL && value != NULL);

    g_hash_table_replace(self->cursors, g_strdup(key), g_strdup(value));
    store_queue(self, "saving a VENTURE cursor", run_put_venture_cursor,
                two_text_new(key, value), (GDestroyNotify)two_text_free);
}

GHashTable *
clawt_task_store_venture_live_tickets(ClawtTaskStore *self)
{
    GHashTable *live = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    GHashTableIter iter;
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), live);

    /* Mirrored tasks still going: the tickets whose comments matter. */
    g_hash_table_iter_init(&iter, self->refs);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const ClawtVentureRef *ref = value;

        if (ref->ticket_id > 0 && g_strcmp0(ref->state, "synced") == 0 &&
            g_hash_table_contains(self->open_tasks, ref->task_id))
            g_hash_table_replace(live,
                g_strdup_printf("%" G_GINT64_FORMAT, ref->ticket_id),
                g_strdup(ref->task_id));
    }

    return live;
}

gchar *
clawt_task_store_venture_task_for_ticket(ClawtTaskStore *self,
                                         gint64          ticket_id)
{
    GHashTableIter iter;
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    g_hash_table_iter_init(&iter, self->refs);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const ClawtVentureRef *ref = value;

        if (ref->ticket_id == ticket_id)
            return g_strdup(ref->task_id);
    }

    return NULL;
}

GPtrArray *
clawt_task_store_venture_tasks_for_ticket(ClawtTaskStore *self,
                                          gint64          ticket_id)
{
    GPtrArray *tasks;
    GHashTableIter iter;
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    tasks = g_ptr_array_new_with_free_func(g_free);
    g_hash_table_iter_init(&iter, self->refs);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const ClawtVentureRef *ref = value;

        if (ref->ticket_id == ticket_id)
            g_ptr_array_add(tasks, g_strdup(ref->task_id));
    }

    return tasks;
}

gchar *
clawt_task_store_venture_open_task_for_ticket(ClawtTaskStore *self,
                                              gint64          ticket_id)
{
    return clawt_task_store_venture_ticket_holder(self, ticket_id, NULL);
}

gchar *
clawt_task_store_venture_ticket_holder(ClawtTaskStore *self,
                                       gint64          ticket_id,
                                       const gchar    *except)
{
    GHashTableIter iter;
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);

    /*
     * A ref is kept after its task finishes, so asking for any task let
     * a ticket somebody put back to todo be skipped by intake for ever
     * (VENTURE #487).  Two refs can name one ticket once it is retaken;
     * the open one is the answer -- unless the ticket passed from it to
     * another before it was retried (VENTURE #1089).
     */
    g_hash_table_iter_init(&iter, self->refs);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        const ClawtVentureRef *ref = value;

        if (ref->ticket_id == ticket_id &&
            g_strcmp0(ref->state, CLAWT_VENTURE_REF_PASSED) != 0 &&
            g_strcmp0(ref->task_id, except) != 0 &&
            g_hash_table_contains(self->open_tasks, ref->task_id))
            return g_strdup(ref->task_id);
    }

    return NULL;
}

gint64
clawt_task_store_venture_comment(ClawtTaskStore *self, gint64 note_id)
{
    gint64 *comment;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), 0);

    comment = g_hash_table_lookup(self->note_refs, &note_id);
    return (comment != NULL) ? *comment : 0;
}

typedef struct {
    gint64 note_id;
    gchar *task_id;
    gint64 comment_id;
} CommentArgs;

static void
comment_args_free(CommentArgs *a)
{
    g_free(a->task_id);
    g_free(a);
}

static gpointer
run_put_venture_comment(ClawtTaskStore *self, gpointer args, GError **error)
{
    CommentArgs *a = args;

    if (!db_put_venture_comment(self, a->note_id, a->task_id, a->comment_id))
        set_sqlite_error(error, self->db, "saving a VENTURE comment id");
    return NULL;
}

gboolean
clawt_task_store_put_venture_comment(ClawtTaskStore *self, gint64 note_id,
                                     const gchar *task_id, gint64 comment_id)
{
    CommentArgs *a;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);

    g_hash_table_replace(self->note_refs, int64_key(note_id),
                         int64_key(comment_id));

    a = g_new0(CommentArgs, 1);
    a->note_id = note_id;
    a->task_id = g_strdup(task_id);
    a->comment_id = comment_id;
    store_queue(self, "saving a VENTURE comment id", run_put_venture_comment,
                a, (GDestroyNotify)comment_args_free);

    return TRUE;
}

/* ── Teams' SELinux levels: memory ─────────────────────────────────── */

GHashTable *
clawt_task_store_team_selinux_levels(ClawtTaskStore *self)
{
    GHashTable *levels = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, g_free);
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), levels);

    g_hash_table_iter_init(&iter, self->selinux);

    while (g_hash_table_iter_next(&iter, &key, &value))
        g_hash_table_insert(levels, g_strdup(key), g_strdup(value));

    return levels;
}

gchar *
clawt_task_store_team_selinux_level(ClawtTaskStore *self, const gchar *team)
{
    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(team != NULL, NULL);

    return g_strdup(g_hash_table_lookup(self->selinux, team));
}

static gpointer
run_add_team_selinux_level(ClawtTaskStore *self, gpointer args,
                           GError **error)
{
    TwoText *t = args;

    db_add_team_selinux_level(self, t->a, t->b, error);
    return NULL;
}

gboolean
clawt_task_store_add_team_selinux_level(ClawtTaskStore  *self,
                                        const gchar     *team,
                                        const gchar     *level,
                                        GError         **error)
{
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(team != NULL, FALSE);
    g_return_val_if_fail(level != NULL, FALSE);

    /*
     * The table's two rules, checked here where the answer is wanted: a
     * team's level is never changed by allocating again, and no level is
     * handed to two teams.  The row's own UNIQUE stays as the last word.
     */
    if (g_hash_table_contains(self->selinux, team)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "storing a team's SELinux level: team %s already has "
                    "one", team);
        return FALSE;
    }

    g_hash_table_iter_init(&iter, self->selinux);

    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (g_strcmp0(value, level) == 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "storing a team's SELinux level: %s is team %s's",
                        level, (const gchar *)key);
            return FALSE;
        }
    }

    g_hash_table_insert(self->selinux, g_strdup(team), g_strdup(level));
    store_queue(self, "storing a team's SELinux level",
                run_add_team_selinux_level, two_text_new(team, level),
                (GDestroyNotify)two_text_free);

    return TRUE;
}

/* ── Conditional-routine state and log: memory ─────────────────────── */

JsonObject *
clawt_task_store_condition_get(ClawtTaskStore *self, const gchar *owner)
{
    JsonObject *state;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(owner != NULL, NULL);

    state = g_hash_table_lookup(self->conditions, owner);

    /* A copy: the caller changes it and hands it back through put. */
    return (state != NULL) ? json_object_deep_copy(state) : json_object_new();
}

typedef struct {
    gchar *owner;
    gchar *state;    /* the state, as JSON text */
} ConditionArgs;

static void
condition_args_free(ConditionArgs *a)
{
    g_free(a->owner);
    g_free(a->state);
    g_free(a);
}

static gpointer
run_condition_put(ClawtTaskStore *self, gpointer args, GError **error)
{
    ConditionArgs *a = args;
    g_autoptr(JsonNode) node = json_from_string(a->state, NULL);

    if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
        db_condition_put(self, a->owner, json_node_get_object(node), error);
    return NULL;
}

gboolean
clawt_task_store_condition_put(ClawtTaskStore *self, const gchar *owner,
                               JsonObject *state, GError **error)
{
    ConditionArgs *a;
    g_autoptr(JsonNode) wrap = NULL;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(owner != NULL, FALSE);
    g_return_val_if_fail(state != NULL, FALSE);

    (void)error;

    wrap = json_node_new(JSON_NODE_OBJECT);
    json_node_set_object(wrap, state);
    g_hash_table_replace(self->conditions, g_strdup(owner),
                         json_object_deep_copy(state));

    a = g_new0(ConditionArgs, 1);
    a->owner = g_strdup(owner);
    a->state = json_to_string(wrap, FALSE);
    store_queue(self, "saving condition state", run_condition_put, a,
                (GDestroyNotify)condition_args_free);

    return TRUE;
}

static gpointer
run_condition_forget(ClawtTaskStore *self, gpointer args, GError **error)
{
    static const gchar *const statements[] = {
        "DELETE FROM condition_state WHERE owner = ?",
        "DELETE FROM condition_log WHERE owner = ?",
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(statements); i++) {
        sqlite3_stmt *stmt = NULL;
        gboolean ok = sqlite3_prepare_v2(self->db, statements[i], -1, &stmt,
                                         NULL) == SQLITE_OK;

        if (ok) {
            sqlite3_bind_text(stmt, 1, args, -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(stmt) == SQLITE_DONE;
        }

        if (!ok)
            set_sqlite_error(error, self->db, "forgetting a condition");

        sqlite3_finalize(stmt);

        if (!ok)
            break;
    }

    return NULL;
}

void
clawt_task_store_condition_forget(ClawtTaskStore *self, const gchar *owner)
{
    gboolean known;

    g_return_if_fail(CLAWT_IS_TASK_STORE(self));
    g_return_if_fail(owner != NULL);

    /* the memory holds every owner the tables do */
    known = g_hash_table_remove(self->conditions, owner);
    known = g_hash_table_remove(self->condition_logs, owner) || known;

    if (known)
        store_queue(self, "forgetting a condition", run_condition_forget,
                    g_strdup(owner), g_free);
}

typedef struct {
    gchar   *owner;
    gint64   at_us;
    gchar   *result;
    gboolean fired;
    gchar   *suppress;
    gchar   *detail;
} LogArgs;

static void
log_args_free(LogArgs *a)
{
    g_free(a->owner);
    g_free(a->result);
    g_free(a->suppress);
    g_free(a->detail);
    g_free(a);
}

static gpointer
run_condition_log(ClawtTaskStore *self, gpointer args, GError **error)
{
    LogArgs *a = args;

    db_condition_log(self, a->owner, a->at_us, a->result, a->fired,
                     a->suppress, a->detail, error);
    return NULL;
}

gboolean
clawt_task_store_condition_log(ClawtTaskStore *self, const gchar *owner,
                               gint64 at_us, const gchar *result,
                               gboolean fired, const gchar *suppress,
                               const gchar *detail, GError **error)
{
    GPtrArray *log;
    LogArgs *a;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), FALSE);
    g_return_val_if_fail(owner != NULL, FALSE);
    g_return_val_if_fail(result != NULL, FALSE);

    (void)error;

    if (detail == NULL)
        detail = "{}";

    log = g_hash_table_lookup(self->condition_logs, owner);

    if (log == NULL) {
        log = g_ptr_array_new_with_free_func(
            (GDestroyNotify)json_object_unref);
        g_hash_table_insert(self->condition_logs, g_strdup(owner), log);
    }

    g_ptr_array_add(log, condition_row_new(at_us, result, fired, suppress,
                                           detail));

    /* The newest CLAWT_CONDITION_LOG_KEEP, as the table keeps. */
    while (log->len > CLAWT_CONDITION_LOG_KEEP)
        g_ptr_array_remove_index(log, 0);

    a = g_new0(LogArgs, 1);
    a->owner = g_strdup(owner);
    a->at_us = at_us;
    a->result = g_strdup(result);
    a->fired = fired;
    a->suppress = g_strdup(suppress);
    a->detail = g_strdup(detail);
    store_queue(self, "adding a condition log row", run_condition_log, a,
                (GDestroyNotify)log_args_free);

    return TRUE;
}

GPtrArray *
clawt_task_store_condition_history(ClawtTaskStore *self, const gchar *owner,
                                   guint limit)
{
    GPtrArray *log;
    GPtrArray *out;
    guint start;
    guint i;

    g_return_val_if_fail(CLAWT_IS_TASK_STORE(self), NULL);
    g_return_val_if_fail(owner != NULL, NULL);

    if (limit == 0 || limit > CLAWT_CONDITION_LOG_KEEP)
        limit = CLAWT_CONDITION_LOG_KEEP;

    out = g_ptr_array_new_with_free_func((GDestroyNotify)json_object_unref);
    log = g_hash_table_lookup(self->condition_logs, owner);

    if (log == NULL)
        return out;

    /* The newest @limit, oldest first: the order a check is read in. */
    start = (log->len > limit) ? log->len - limit : 0;

    for (i = start; i < log->len; i++)
        g_ptr_array_add(out, json_object_ref(g_ptr_array_index(log, i)));

    return out;
}

static void
clawt_task_store_finalize(GObject *object)
{
    ClawtTaskStore *self = CLAWT_TASK_STORE(object);
    g_autofree gchar *why = NULL;

    /* Every queued write lands before the database is closed. */
    if (self->pool != NULL)
        g_thread_pool_free(self->pool, FALSE, TRUE);

    /* The thread is gone, so what it kept is this thread's to say. */
    if (!backlog_retry(self, &why))
        g_warning("task store: %u change(s) were never written to %s and "
                  "are lost with this process: %s",
                  g_queue_get_length(&self->backlog), self->path, why);

    g_queue_clear_full(&self->backlog, (GDestroyNotify)store_job_free);

    if (self->retry != NULL)
        g_source_destroy(self->retry);

    if (self->announce != NULL)
        g_source_destroy(self->announce);

    g_clear_pointer(&self->retry, g_source_unref);
    g_clear_pointer(&self->announce, g_source_unref);
    g_free(self->unsaved_why);

    if (self->db != NULL)
        sqlite3_close_v2(self->db);

    g_clear_pointer(&self->context, g_main_context_unref);
    g_hash_table_unref(self->open_tasks);
    g_hash_table_unref(self->blockers);
    g_hash_table_unref(self->dependents);
    g_hash_table_unref(self->deliveries);
    g_hash_table_unref(self->refs);
    g_hash_table_unref(self->note_refs);
    g_hash_table_unref(self->cursors);
    g_hash_table_unref(self->selinux);
    g_hash_table_unref(self->conditions);
    g_hash_table_unref(self->condition_logs);
    g_mutex_clear(&self->lock);
    g_cond_clear(&self->changed);

    if (self->mirror_skip_destroy != NULL)
        self->mirror_skip_destroy(self->mirror_skip_data);

    g_free(self->path);

    G_OBJECT_CLASS(clawt_task_store_parent_class)->finalize(object);
}

static void
clawt_task_store_class_init(ClawtTaskStoreClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_task_store_finalize;

    /**
     * ClawtTaskStore::unsaved-changed:
     * @self: the store
     * @unsaved: how many changes are waiting to be written; 0 when the
     *   last of them has been
     * @reason: (nullable): why the oldest was refused
     *
     * The disk stopped taking changes, or took everything it owed.
     * Emitted on the store's main context.
     */
    signals[SIGNAL_UNSAVED_CHANGED] =
        g_signal_new("unsaved-changed", G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_STRING);
}

static void
clawt_task_store_init(ClawtTaskStore *self)
{
    g_mutex_init(&self->lock);
    g_cond_init(&self->changed);
    g_queue_init(&self->backlog);

    self->open_tasks = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, NULL);
    self->blockers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           (GDestroyNotify)g_ptr_array_unref);
    self->dependents = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                             (GDestroyNotify)g_ptr_array_unref);
    self->deliveries = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    self->refs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                       (GDestroyNotify)clawt_venture_ref_free);
    self->note_refs = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                            g_free, g_free);
    self->cursors = g_hash_table_new_full(g_str_hash, g_str_equal,
                                          g_free, g_free);
    self->selinux = g_hash_table_new_full(g_str_hash, g_str_equal,
                                          g_free, g_free);
    self->conditions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                             (GDestroyNotify)json_object_unref);
    self->condition_logs = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
}
