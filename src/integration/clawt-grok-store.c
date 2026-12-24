/*
 * clawt-grok-store.c - The Grok jobs that are owed an answer, on disk
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "integration/clawt-grok-store.h"
#include "integration/clawt-grok-store-private.h"

#include <glib/gstdio.h>
#include <sqlite3.h>

/*
 * WAL and a busy timeout for the reason the trigger store has them: the
 * listener writes a report while a client is reading the listing.
 * Timestamps are microseconds, like every other in the tree, so a client
 * hands them to clawt_time_ago_label() unconverted.
 */
static const gchar SCHEMA_SQL[] =
    "PRAGMA journal_mode=WAL;"
    "PRAGMA synchronous=NORMAL;"
    "CREATE TABLE IF NOT EXISTS jobs ("
    "  id           TEXT PRIMARY KEY,"
    "  bot          TEXT NOT NULL,"
    "  agent_id     TEXT,"
    "  room_id      TEXT,"
    "  task_id      TEXT,"
    "  depth        INTEGER NOT NULL DEFAULT 0,"
    "  token_digest TEXT NOT NULL,"
    "  run_uuid     TEXT,"
    "  instructions TEXT,"
    "  state        INTEGER NOT NULL,"
    "  result       TEXT,"
    "  note         TEXT,"
    "  created_at   INTEGER NOT NULL,"
    "  updated_at   INTEGER NOT NULL,"
    "  expires_at   INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS jobs_by_time ON jobs(created_at);"
    "CREATE INDEX IF NOT EXISTS jobs_by_expiry ON jobs(state, expires_at);"
    /*
     * What agents said back to a bot in a conversation the bot started,
     * kept until the bot reads it -- so a reply survives a refused or
     * switched-off push, and a daemon restart, and the bot can always
     * pull what it was not pushed.
     */
    "CREATE TABLE IF NOT EXISTS replies ("
    "  id         INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  bot        TEXT NOT NULL,"
    "  agent_id   TEXT NOT NULL,"
    "  room_id    TEXT NOT NULL,"
    "  body       TEXT NOT NULL,"
    "  depth      INTEGER NOT NULL DEFAULT 0,"
    "  created_at INTEGER NOT NULL,"
    "  read       INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS replies_unread ON replies(bot, read, id);";

#define BUSY_TIMEOUT_MS (5000)

/* One millisecond per busy-handler call.  5000 calls is the old timeout. */
#define BUSY_SLEEP_US (1000)

#define JOB_COLUMNS \
    "id, bot, agent_id, room_id, task_id, depth, run_uuid, instructions," \
    " state, result, note, created_at, updated_at, expires_at"

/*
 * The settled states, spelled once for SQL.  Built from
 * clawt_grok_job_state_is_settled() rather than written out, so a state
 * added to the enum is classified here by the same switch every client
 * uses.
 */
static gchar *
settled_list(void)
{
    g_autoptr(GString) out = g_string_new(NULL);
    guint i;

    for (i = 0; i < clawt_grok_job_state_count(); i++) {
        ClawtGrokJobState state = clawt_grok_job_state_nth(i);

        if (!clawt_grok_job_state_is_settled(state))
            continue;

        if (out->len > 0)
            g_string_append_c(out, ',');

        g_string_append_printf(out, "%d", (gint)state);
    }

    return g_string_free(g_steal_pointer(&out), FALSE);
}

struct _ClawtGrokStore {
    GObject  parent_instance;
    GMutex   lock;      /* held across one public call, not recursive */
    sqlite3 *db;
    gchar   *path;
    gchar   *settled;   /* "4,5,6,7,8": the IN () list */
    gint    *stop_flag; /* atomic, not owned. Non-zero: abandon a lock wait. */
};

G_DEFINE_FINAL_TYPE(ClawtGrokStore, clawt_grok_store, G_TYPE_OBJECT)

/*
 * The test hook (clawt-grok-store-private.h).  Read under its own lock,
 * so a test that sets it while a worker is between calls hands that
 * worker either the old pair or the new one, never half of each.
 */
static GMutex                  test_hook_lock;
static ClawtGrokStoreTestHook  test_hook;
static gpointer                test_hook_data;

void
clawt_grok_store_set_test_hook(ClawtGrokStoreTestHook hook,
                               gpointer               user_data)
{
    g_mutex_lock(&test_hook_lock);
    test_hook = hook;
    test_hook_data = user_data;
    g_mutex_unlock(&test_hook_lock);
}

/* Runs the test hook, if any, for @call.  Never holds the store lock. */
static void
store_test_hook(const gchar *call)
{
    ClawtGrokStoreTestHook hook;
    gpointer data;

    g_mutex_lock(&test_hook_lock);
    hook = test_hook;
    data = test_hook_data;
    g_mutex_unlock(&test_hook_lock);

    if (hook != NULL)
        hook(call, data);
}

/* Test only.  See clawt-grok-store-private.h. */
void
clawt_grok_store_test_hook_run(const gchar *call)
{
    store_test_hook(call);
}

/* Enters one public call: the test hook first, then the store lock. */
static void
store_enter(ClawtGrokStore *self, const gchar *call)
{
    store_test_hook(call);
    g_mutex_lock(&self->lock);
}

static void
set_sqlite_error(GError **error, sqlite3 *db, const gchar *what)
{
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "%s: %s", what,
                db != NULL ? sqlite3_errmsg(db) : "no database");
}

/*
 * Replaces sqlite3_busy_timeout.  Same five seconds when nothing has
 * asked to stop.  Stop sets the flag from another thread while this
 * wait is inside sqlite3_step, on the thread that holds the store
 * lock.  Returning 0 here makes that step SQLITE_BUSY before the
 * statement writes.  The flag is only read.  No sqlite call from here:
 * the connection is mid-statement.
 */
static int
store_busy(void *data, int count)
{
    ClawtGrokStore *self = data;
    gint *flag;

    flag = g_atomic_pointer_get(&self->stop_flag);

    if (flag != NULL && g_atomic_int_get(flag) != 0)
        return 0;

    if ((count + 1) >= BUSY_TIMEOUT_MS)
        return 0;

    g_usleep(BUSY_SLEEP_US);

    flag = g_atomic_pointer_get(&self->stop_flag);

    if (flag != NULL && g_atomic_int_get(flag) != 0)
        return 0;

    return 1;
}

void
clawt_grok_store_arm_stop(ClawtGrokStore *self, gint *flag)
{
    g_return_if_fail(CLAWT_IS_GROK_STORE(self));

    g_atomic_pointer_set(&self->stop_flag, flag);
}

static void
clawt_grok_store_dispose(GObject *object)
{
    ClawtGrokStore *self = CLAWT_GROK_STORE(object);

    /*
     * Wait out a call that is in a statement.  dispose does not run on
     * the thread that holds the lock: no public function drops the
     * store's last reference.
     */
    g_mutex_lock(&self->lock);

    /* _v2: the plain form refuses with SQLITE_BUSY and leaks the handle. */
    if (self->db != NULL) {
        sqlite3_close_v2(self->db);
        self->db = NULL;
    }

    g_mutex_unlock(&self->lock);

    g_clear_pointer(&self->path, g_free);
    g_clear_pointer(&self->settled, g_free);

    G_OBJECT_CLASS(clawt_grok_store_parent_class)->dispose(object);
}

static void
clawt_grok_store_finalize(GObject *object)
{
    ClawtGrokStore *self = CLAWT_GROK_STORE(object);

    g_mutex_clear(&self->lock);

    G_OBJECT_CLASS(clawt_grok_store_parent_class)->finalize(object);
}

static void
clawt_grok_store_class_init(ClawtGrokStoreClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_grok_store_dispose;
    object_class->finalize = clawt_grok_store_finalize;
}

static void
clawt_grok_store_init(ClawtGrokStore *self)
{
    g_mutex_init(&self->lock);
    self->settled = settled_list();
}

ClawtGrokStore *
clawt_grok_store_new(const gchar *path, GError **error)
{
    ClawtGrokStore *self;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(path != NULL, NULL);

    store_test_hook(G_STRFUNC);
    dir = g_path_get_dirname(path);

    if (!clawt_ensure_dir(dir, 0700, error))
        return NULL;

    self = g_object_new(CLAWT_TYPE_GROK_STORE, NULL);
    self->path = g_strdup(path);

    /*
     * sqlite3_open() leaves a usable handle even when it fails, so the
     * object is dropped and dispose closes it, rather than reopened into
     * the same pointer.
     */
    if (sqlite3_open(self->path, &self->db) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "opening the Grok job database");
        g_object_unref(self);
        return NULL;
    }

    sqlite3_busy_handler(self->db, store_busy, self);

    if (sqlite3_exec(self->db, SCHEMA_SQL, NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "creating the Grok job schema");
        g_object_unref(self);
        return NULL;
    }

    /* Jobs name rooms, agents and what they asked; nobody else reads them. */
    g_chmod(self->path, 0600);

    return self;
}

static void
bind_text(sqlite3_stmt *stmt, gint column, const gchar *value)
{
    if (value == NULL)
        sqlite3_bind_null(stmt, column);
    else
        sqlite3_bind_text(stmt, column, value, -1, SQLITE_TRANSIENT);
}

static const gchar *
column_text(sqlite3_stmt *stmt, gint column)
{
    return (const gchar *)sqlite3_column_text(stmt, column);
}

/* A row in JOB_COLUMNS order. */
static ClawtGrokJob *
job_from_row(sqlite3_stmt *stmt)
{
    ClawtGrokJob *job = clawt_grok_job_new(column_text(stmt, 0),
                                           column_text(stmt, 1));
    gint state = sqlite3_column_int(stmt, 8);

    clawt_grok_job_set_agent_id(job, column_text(stmt, 2));
    clawt_grok_job_set_room_id(job, column_text(stmt, 3));
    clawt_grok_job_set_task_id(job, column_text(stmt, 4));
    clawt_grok_job_set_depth(job, sqlite3_column_int(stmt, 5));
    clawt_grok_job_set_run_uuid(job, column_text(stmt, 6));
    clawt_grok_job_set_instructions(job, column_text(stmt, 7));

    /*
     * A number the enum does not have is read as failed, never as 0:
     * 0 is `sent`, which would make a row from a newer build look like a
     * job still in flight that nothing will ever settle.
     */
    if (state < 0 || (guint)state >= clawt_grok_job_state_count())
        state = CLAWT_GROK_JOB_FAILED;

    clawt_grok_job_set_state(job, (ClawtGrokJobState)state);
    clawt_grok_job_set_result(job, column_text(stmt, 9));
    clawt_grok_job_set_note(job, column_text(stmt, 10));
    clawt_grok_job_set_created_at(job, sqlite3_column_int64(stmt, 11));
    clawt_grok_job_set_updated_at(job, sqlite3_column_int64(stmt, 12));
    clawt_grok_job_set_expires_at(job, sqlite3_column_int64(stmt, 13));

    return job;
}

gboolean
clawt_grok_store_add(ClawtGrokStore  *self,
                     ClawtGrokJob    *job,
                     const gchar     *token_digest,
                     GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok = FALSE;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), FALSE);
    g_return_val_if_fail(job != NULL, FALSE);
    g_return_val_if_fail(token_digest != NULL, FALSE);

    store_enter(self, G_STRFUNC);

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db,
            "INSERT INTO jobs(" JOB_COLUMNS ", token_digest)"
            " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "recording a Grok job");
        goto out;
    }

    bind_text(stmt, 1, clawt_grok_job_get_id(job));
    bind_text(stmt, 2, clawt_grok_job_get_bot(job));
    bind_text(stmt, 3, clawt_grok_job_get_agent_id(job));
    bind_text(stmt, 4, clawt_grok_job_get_room_id(job));
    bind_text(stmt, 5, clawt_grok_job_get_task_id(job));
    sqlite3_bind_int(stmt, 6, clawt_grok_job_get_depth(job));
    bind_text(stmt, 7, clawt_grok_job_get_run_uuid(job));
    bind_text(stmt, 8, clawt_grok_job_get_instructions(job));
    sqlite3_bind_int(stmt, 9, (gint)clawt_grok_job_get_state(job));
    bind_text(stmt, 10, clawt_grok_job_get_result(job));
    bind_text(stmt, 11, clawt_grok_job_get_note(job));
    sqlite3_bind_int64(stmt, 12, clawt_grok_job_get_created_at(job));
    sqlite3_bind_int64(stmt, 13, clawt_grok_job_get_updated_at(job));
    sqlite3_bind_int64(stmt, 14, clawt_grok_job_get_expires_at(job));
    bind_text(stmt, 15, token_digest);

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "recording a Grok job");

    sqlite3_finalize(stmt);

out:
    g_mutex_unlock(&self->lock);

    return ok;
}

/* Caller holds self->lock. */
static ClawtGrokJob *
get_in(ClawtGrokStore *self, const gchar *id)
{
    sqlite3_stmt *stmt = NULL;
    ClawtGrokJob *job = NULL;

    if (id == NULL || self->db == NULL)
        return NULL;

    if (sqlite3_prepare_v2(self->db,
            "SELECT " JOB_COLUMNS " FROM jobs WHERE id = ?",
            -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    bind_text(stmt, 1, id);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        job = job_from_row(stmt);

    sqlite3_finalize(stmt);

    return job;
}

/* Caller holds self->lock.  changes() was 0: missing, or settled. */
static void
explain_unchanged(ClawtGrokStore *self, const gchar *id, GError **error)
{
    g_autoptr(ClawtGrokJob) existing = get_in(self, id);

    if (existing == NULL)
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no Grok job %s", id);
    else
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "Grok job %s was already settled as %s", id,
                    clawt_enum_to_nick(CLAWT_TYPE_GROK_JOB_STATE,
                        (gint)clawt_grok_job_get_state(existing)));
}

ClawtGrokJob *
clawt_grok_store_get(ClawtGrokStore *self, const gchar *id)
{
    ClawtGrokJob *job;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), NULL);

    store_enter(self, G_STRFUNC);
    job = get_in(self, id);
    g_mutex_unlock(&self->lock);

    return job;
}

gboolean
clawt_grok_store_check_token(ClawtGrokStore *self,
                             const gchar    *id,
                             const gchar    *presented)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *digest = NULL;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), FALSE);

    if (id == NULL || presented == NULL)
        return FALSE;

    store_enter(self, G_STRFUNC);

    if (self->db != NULL &&
        sqlite3_prepare_v2(self->db,
            "SELECT token_digest FROM jobs WHERE id = ?",
            -1, &stmt, NULL) == SQLITE_OK) {
        bind_text(stmt, 1, id);

        if (sqlite3_step(stmt) == SQLITE_ROW)
            digest = g_strdup(column_text(stmt, 0));

        sqlite3_finalize(stmt);
    }

    g_mutex_unlock(&self->lock);

    return clawt_grok_token_matches(digest, presented);
}

gboolean
clawt_grok_store_update(ClawtGrokStore  *self,
                        ClawtGrokJob    *job,
                        GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *sql = NULL;
    gboolean ok = FALSE;
    gint step;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), FALSE);
    g_return_val_if_fail(job != NULL, FALSE);

    store_enter(self, G_STRFUNC);

    /*
     * Settled rows are excluded in the statement, not by the caller
     * remembering what it read.  A note that lost the race to settle
     * must not put the job back in flight.
     */
    sql = g_strdup_printf("UPDATE jobs SET state = ?, run_uuid = ?,"
                          " result = ?, note = ?, updated_at = ?"
                          " WHERE id = ? AND state NOT IN (%s)",
                          self->settled);

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "updating a Grok job");
        goto out;
    }

    sqlite3_bind_int(stmt, 1, (gint)clawt_grok_job_get_state(job));
    bind_text(stmt, 2, clawt_grok_job_get_run_uuid(job));
    bind_text(stmt, 3, clawt_grok_job_get_result(job));
    bind_text(stmt, 4, clawt_grok_job_get_note(job));
    sqlite3_bind_int64(stmt, 5, clawt_grok_job_get_updated_at(job));
    bind_text(stmt, 6, clawt_grok_job_get_id(job));

    step = sqlite3_step(stmt);
    ok = step == SQLITE_DONE && sqlite3_changes(self->db) == 1;

    if (step != SQLITE_DONE)
        set_sqlite_error(error, self->db, "updating a Grok job");
    else if (!ok)
        explain_unchanged(self, clawt_grok_job_get_id(job), error);

    sqlite3_finalize(stmt);

out:
    g_mutex_unlock(&self->lock);

    return ok;
}

ClawtGrokJob *
clawt_grok_store_settle(ClawtGrokStore     *self,
                        const gchar        *id,
                        ClawtGrokJobState   state,
                        const gchar        *text,
                        gint64              now,
                        GError            **error)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *sql = NULL;
    ClawtGrokJob *job = NULL;
    gint step;
    gboolean changed;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), NULL);
    g_return_val_if_fail(clawt_grok_job_state_is_settled(state), NULL);

    store_enter(self, G_STRFUNC);

    /*
     * The not-already-settled condition is in the UPDATE itself.  A read
     * then a write would let a report and the expiry sweep both see an
     * open job and both deliver -- one "here is the result" and one "it
     * never answered" for the same job.  The change count is read before
     * the lock is dropped: it is connection state, and another thread's
     * statement would otherwise answer for this one.
     */
    sql = g_strdup_printf("UPDATE jobs SET state = ?, result = ?,"
                          " updated_at = ? WHERE id = ?"
                          " AND state NOT IN (%s)", self->settled);

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "settling a Grok job");
        goto out;
    }

    sqlite3_bind_int(stmt, 1, (gint)state);
    bind_text(stmt, 2, text);
    sqlite3_bind_int64(stmt, 3, now);
    bind_text(stmt, 4, id);

    step = sqlite3_step(stmt);
    changed = step == SQLITE_DONE && sqlite3_changes(self->db) == 1;
    sqlite3_finalize(stmt);

    if (step != SQLITE_DONE)
        set_sqlite_error(error, self->db, "settling a Grok job");
    else if (!changed)
        explain_unchanged(self, id, error);
    else
        job = get_in(self, id);

out:
    g_mutex_unlock(&self->lock);

    return job;
}

ClawtGrokJob *
clawt_grok_store_accept(ClawtGrokStore *self,
                        const gchar    *id,
                        const gchar    *run_uuid,
                        gint64          now,
                        GError        **error)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *sql = NULL;
    ClawtGrokJob *job = NULL;
    gint step;
    gboolean changed;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), NULL);
    g_return_val_if_fail(id != NULL, NULL);

    store_enter(self, G_STRFUNC);

    /*
     * Compare-and-set, not a lock the caller holds across get and
     * update.  A lock around the caller's decision still writes the
     * state it read, which may have moved.  `sent` becomes `accepted`.
     * Anything further along (a progress note already recorded) keeps
     * its state and only gains the run id.  Settled is untouched.
     */
    sql = g_strdup_printf("UPDATE jobs SET run_uuid = ?, updated_at = ?,"
                          " state = CASE WHEN state = ? THEN ? ELSE state END"
                          " WHERE id = ? AND state NOT IN (%s)",
                          self->settled);

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "recording that Grok accepted");
        goto out;
    }

    bind_text(stmt, 1, run_uuid);
    sqlite3_bind_int64(stmt, 2, now);
    sqlite3_bind_int(stmt, 3, (gint)CLAWT_GROK_JOB_SENT);
    sqlite3_bind_int(stmt, 4, (gint)CLAWT_GROK_JOB_ACCEPTED);
    bind_text(stmt, 5, id);

    step = sqlite3_step(stmt);
    changed = step == SQLITE_DONE && sqlite3_changes(self->db) == 1;
    sqlite3_finalize(stmt);

    if (step != SQLITE_DONE)
        set_sqlite_error(error, self->db, "recording that Grok accepted");
    else if (!changed)
        explain_unchanged(self, id, error);
    else
        job = get_in(self, id);

out:
    g_mutex_unlock(&self->lock);

    return job;
}

static GPtrArray *
collect(sqlite3_stmt *stmt)
{
    GPtrArray *jobs = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_grok_job_free);

    while (sqlite3_step(stmt) == SQLITE_ROW)
        g_ptr_array_add(jobs, job_from_row(stmt));

    sqlite3_finalize(stmt);

    return jobs;
}

GPtrArray *
clawt_grok_store_list(ClawtGrokStore *self,
                      const gchar    *bot,
                      const gchar    *agent_id,
                      gboolean        open_only,
                      guint           limit)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *sql = NULL;

    GPtrArray *jobs;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), NULL);

    store_enter(self, G_STRFUNC);

    {
        g_autofree gchar *open_clause = open_only
            ? g_strdup_printf(" AND state NOT IN (%s)", self->settled)
            : g_strdup("");

        sql = g_strdup_printf(
            "SELECT " JOB_COLUMNS " FROM jobs"
            " WHERE (?1 IS NULL OR bot = ?1)"
            " AND (?2 IS NULL OR agent_id = ?2)%s"
            " ORDER BY created_at DESC LIMIT ?3", open_clause);
    }

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        g_mutex_unlock(&self->lock);
        return g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_grok_job_free);
    }

    bind_text(stmt, 1, bot);
    bind_text(stmt, 2, agent_id);
    sqlite3_bind_int(stmt, 3, (gint)MAX(limit, 1));

    jobs = collect(stmt);
    g_mutex_unlock(&self->lock);

    return jobs;
}

GPtrArray *
clawt_grok_store_due(ClawtGrokStore *self, gint64 now)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *sql = NULL;
    GPtrArray *jobs;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), NULL);

    store_enter(self, G_STRFUNC);

    sql = g_strdup_printf("SELECT " JOB_COLUMNS " FROM jobs"
                          " WHERE state NOT IN (%s) AND expires_at <= ?"
                          " ORDER BY expires_at", self->settled);

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        g_mutex_unlock(&self->lock);
        return g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_grok_job_free);
    }

    sqlite3_bind_int64(stmt, 1, now);

    jobs = collect(stmt);
    g_mutex_unlock(&self->lock);

    return jobs;
}

guint
clawt_grok_store_prune(ClawtGrokStore *self, gint64 before)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *sql = NULL;
    guint removed = 0;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), 0);

    store_enter(self, G_STRFUNC);

    sql = g_strdup_printf("DELETE FROM jobs WHERE state IN (%s)"
                          " AND updated_at < ?", self->settled);

    if (self->db != NULL &&
        sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, before);

        if (sqlite3_step(stmt) == SQLITE_DONE)
            removed = (guint)sqlite3_changes(self->db);

        sqlite3_finalize(stmt);
    }

    /*
     * The replies a bot has read, whole message bodies, which nothing
     * reads again.  An unread one stays: the bot has yet to ask for it.
     */
    if (self->db != NULL &&
        sqlite3_prepare_v2(self->db, "DELETE FROM replies WHERE read = 1"
                           " AND created_at < ?", -1, &stmt,
                           NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, before);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    g_mutex_unlock(&self->lock);

    return removed;
}

gboolean
clawt_grok_store_remove(ClawtGrokStore *self, const gchar *id)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *sql = NULL;
    gboolean removed = FALSE;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    /*
     * Settled-only in the DELETE itself, as settle() is open-only in its
     * UPDATE: a job that is still owed an answer has an agent waiting on
     * it, and dropping its row would leave that agent waiting forever.
     */
    store_enter(self, G_STRFUNC);

    sql = g_strdup_printf("DELETE FROM jobs WHERE id = ? AND state IN (%s)",
                          self->settled);

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    bind_text(stmt, 1, id);

    removed = sqlite3_step(stmt) == SQLITE_DONE &&
              sqlite3_changes(self->db) == 1;
    sqlite3_finalize(stmt);
    g_mutex_unlock(&self->lock);

    return removed;
}

/* ── Replies to a bot ────────────────────────────────────────────── */

gint64
clawt_grok_store_add_reply(ClawtGrokStore  *self,
                           const gchar     *bot,
                           const gchar     *agent_id,
                           const gchar     *room_id,
                           const gchar     *body,
                           gint             depth,
                           GError         **error)
{
    sqlite3_stmt *stmt = NULL;
    gint64 id = 0;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), 0);

    store_enter(self, G_STRFUNC);

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db,
            "INSERT INTO replies(bot, agent_id, room_id, body, depth,"
            " created_at) VALUES (?, ?, ?, ?, ?, ?)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "recording a reply to a bot");
        goto out;
    }

    bind_text(stmt, 1, bot);
    bind_text(stmt, 2, agent_id);
    bind_text(stmt, 3, room_id);
    bind_text(stmt, 4, body);
    sqlite3_bind_int(stmt, 5, depth);
    sqlite3_bind_int64(stmt, 6, g_get_real_time());

    if (sqlite3_step(stmt) == SQLITE_DONE)
        id = sqlite3_last_insert_rowid(self->db);
    else
        set_sqlite_error(error, self->db, "recording a reply to a bot");

    sqlite3_finalize(stmt);

out:
    g_mutex_unlock(&self->lock);

    return id;
}

/* Caller holds self->lock. */
static void
mark_reply_read_in(ClawtGrokStore *self, gint64 id)
{
    sqlite3_stmt *stmt = NULL;

    if (self->db == NULL)
        return;

    if (sqlite3_prepare_v2(self->db,
            "UPDATE replies SET read = 1 WHERE id = ?",
            -1, &stmt, NULL) != SQLITE_OK)
        return;

    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void
clawt_grok_store_mark_reply_read(ClawtGrokStore *self, gint64 id)
{
    g_return_if_fail(CLAWT_IS_GROK_STORE(self));

    store_enter(self, G_STRFUNC);
    mark_reply_read_in(self, id);
    g_mutex_unlock(&self->lock);
}

JsonArray *
clawt_grok_store_take_replies(ClawtGrokStore *self,
                              const gchar    *bot,
                              const gchar    *agent_id,
                              guint           limit)
{
    sqlite3_stmt *stmt = NULL;
    JsonArray *out = json_array_new();
    g_autoptr(GArray) ids = g_array_new(FALSE, FALSE, sizeof(gint64));
    guint i;

    g_return_val_if_fail(CLAWT_IS_GROK_STORE(self), out);

    store_enter(self, G_STRFUNC);

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db,
            "SELECT id, agent_id, room_id, body, depth, created_at"
            " FROM replies WHERE bot = ?1 AND read = 0"
            " AND (?2 IS NULL OR agent_id = ?2) ORDER BY id LIMIT ?3",
            -1, &stmt, NULL) != SQLITE_OK) {
        g_mutex_unlock(&self->lock);
        return out;
    }

    bind_text(stmt, 1, bot);
    bind_text(stmt, 2, agent_id);
    sqlite3_bind_int(stmt, 3, (gint)MAX(limit, 1));

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        JsonObject *reply = json_object_new();
        gint64 id = sqlite3_column_int64(stmt, 0);

        json_object_set_int_member(reply, "id", id);
        json_object_set_string_member(reply, "agent", column_text(stmt, 1));
        json_object_set_string_member(reply, "conversation",
                                      column_text(stmt, 2));
        json_object_set_string_member(reply, "body", column_text(stmt, 3));
        json_object_set_int_member(reply, "depth",
                                   sqlite3_column_int(stmt, 4));
        json_object_set_int_member(reply, "created_at",
                                   sqlite3_column_int64(stmt, 5));
        json_array_add_object_element(out, reply);
        g_array_append_val(ids, id);
    }

    sqlite3_finalize(stmt);

    /*
     * Taken is read: a reply handed over twice would be answered twice.
     * The select and the marks are one hold of the lock, so a second
     * taker waits until these rows are no longer unread.
     */
    for (i = 0; i < ids->len; i++)
        mark_reply_read_in(self, g_array_index(ids, gint64, i));

    g_mutex_unlock(&self->lock);

    return out;
}

void
clawt_grok_store_rename_agent(ClawtGrokStore *self, const gchar *from,
                              const gchar *to)
{
    static const gchar *const tables[] = { "jobs", "replies" };
    guint i;

    g_return_if_fail(CLAWT_IS_GROK_STORE(self));
    g_return_if_fail(from != NULL && to != NULL);

    store_enter(self, G_STRFUNC);

    for (i = 0; self->db != NULL && i < G_N_ELEMENTS(tables); i++) {
        g_autofree gchar *agents = g_strdup_printf(
            "UPDATE %s SET agent_id = ?2 WHERE agent_id = ?1", tables[i]);
        g_autofree gchar *listing = g_strdup_printf(
            "SELECT DISTINCT room_id FROM %s WHERE instr(room_id, ?1) > 0",
            tables[i]);
        g_autofree gchar *room_sql = g_strdup_printf(
            "UPDATE %s SET room_id = ?2 WHERE room_id = ?1", tables[i]);
        g_autoptr(GPtrArray) rooms = g_ptr_array_new_with_free_func(g_free);
        sqlite3_stmt *stmt = NULL;
        guint j;

        /* A room may be another agent's: a job asked for in theirs. */
        if (sqlite3_prepare_v2(self->db, listing, -1, &stmt,
                               NULL) == SQLITE_OK) {
            bind_text(stmt, 1, from);
            while (sqlite3_step(stmt) == SQLITE_ROW)
                g_ptr_array_add(rooms, g_strdup(
                    (const gchar *)sqlite3_column_text(stmt, 0)));
        }
        sqlite3_finalize(stmt);

        for (j = 0; j <= rooms->len; j++) {
            /* the last round is the agent's own column */
            const gchar *old = j < rooms->len ? g_ptr_array_index(rooms, j)
                                              : from;
            g_autofree gchar *renamed = j < rooms->len
                ? clawt_room_id_rename_agent(old, from, to) : g_strdup(to);

            if (renamed == NULL)
                continue;

            stmt = NULL;
            if (sqlite3_prepare_v2(self->db,
                                   j < rooms->len ? room_sql : agents, -1,
                                   &stmt, NULL) == SQLITE_OK) {
                bind_text(stmt, 1, old);
                bind_text(stmt, 2, renamed);
            }
            if (stmt == NULL || sqlite3_step(stmt) != SQLITE_DONE)
                g_warning("grok: %s of %s keep the old id: %s", tables[i],
                          from, sqlite3_errmsg(self->db));
            sqlite3_finalize(stmt);
        }
    }

    g_mutex_unlock(&self->lock);
}
