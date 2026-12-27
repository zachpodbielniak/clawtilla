/*
 * clawt-provenance.c - The provenance ledger (VENTURE #149)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * One row per step that can change something, written by a thread of
 * the ledger's own.  The git half is clawt-provenance-git.c.
 */

#include <string.h>

#include <sqlite3.h>

#include "clawtilla.h"
#include "task/clawt-provenance.h"
#include "task/clawt-provenance-private.h"

/*
 * How many queued rows make a batch go out before its timer: a turn
 * editing two hundred files should not hold them all in memory for the
 * whole interval, and one transaction per few hundred rows is cheap.
 */
#define PROVENANCE_BATCH_ROWS (256)

/* The batching timer, unless clawt_provenance_set_flush_interval() says. */
#define PROVENANCE_FLUSH_MS (2000)

/*
 * How long a writer or a reader waits on a locked database before giving
 * up.  The two connections share the file through WAL, so a reader is
 * never blocked by the writer; this covers a checkpoint.
 */
#define PROVENANCE_BUSY_MS (5000)

/* How long after a batch the database refused it is tried again. */
#define PROVENANCE_RETRY_MS (1000)

/*
 * How many steps may wait for the database, unless
 * clawt_provenance_set_pending_max() says: some ten megabytes.  A lock that
 * never ends must not take the daemon's memory.
 */
#define PROVENANCE_PENDING_MAX (20000)

/*
 * How long clawt_provenance_flush() waits: one attempt that was under way
 * when it was called, and one whole attempt after it.
 */
#define PROVENANCE_FLUSH_WAIT_MS (12000)

/* The longest preview of a tool's argument, as the runtime clips it. */
#define PROVENANCE_PREVIEW_CHARS (160)

static const gchar *const SCHEMA =
    "CREATE TABLE IF NOT EXISTS steps ("
    "  id           INTEGER PRIMARY KEY,"
    "  turn         TEXT,"
    "  agent        TEXT,"
    "  task         TEXT,"
    "  room         TEXT,"
    "  at           INTEGER NOT NULL,"
    "  tool         TEXT,"
    "  class        TEXT NOT NULL,"
    "  path         TEXT,"
    "  detail       TEXT,"
    "  rehearsal_id TEXT"
    ");"
    "CREATE INDEX IF NOT EXISTS steps_turn ON steps(turn, id);"
    "CREATE INDEX IF NOT EXISTS steps_task ON steps(task, id);"
    "CREATE INDEX IF NOT EXISTS steps_rehearsal ON steps(rehearsal_id, id);"
    "CREATE INDEX IF NOT EXISTS steps_at ON steps(at);"
    /*
     * The commits a turn was seen to make (VENTURE #366).  A table of its
     * own rather than a column: CREATE TABLE IF NOT EXISTS reaches a
     * ledger made by an older daemon, where an added column would not.
     * `recorded` is when the daemon saw it, in microseconds, which is
     * what the prune compares -- `at` is the commit's own claim.
     */
    "CREATE TABLE IF NOT EXISTS commits ("
    "  sha      TEXT PRIMARY KEY,"
    "  task     TEXT,"
    "  agent    TEXT,"
    "  turn     TEXT,"
    "  request  TEXT,"
    "  at       INTEGER NOT NULL,"
    "  recorded INTEGER NOT NULL"
    ");"
    "CREATE INDEX IF NOT EXISTS commits_recorded ON commits(recorded);"
    /*
     * The highest step id ever written (0.96.0).  `steps` is not
     * AUTOINCREMENT, so once a prune took every row the next id was 1
     * again, and a client paging by id read new steps as old ones
     * (VENTURE #829).
     */
    "CREATE TABLE IF NOT EXISTS counters ("
    "  name  TEXT PRIMARY KEY,"
    "  value INTEGER NOT NULL"
    ");";

/* ── One step ────────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(ClawtProvenanceStep, clawt_provenance_step,
                    clawt_provenance_step_copy, clawt_provenance_step_free)

ClawtProvenanceStep *
clawt_provenance_step_new(const gchar *step_class)
{
    ClawtProvenanceStep *self = g_new0(ClawtProvenanceStep, 1);

    self->step_class = g_strdup(step_class != NULL ? step_class : "");
    self->at = g_get_real_time();

    return self;
}

ClawtProvenanceStep *
clawt_provenance_step_copy(const ClawtProvenanceStep *self)
{
    ClawtProvenanceStep *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = g_new0(ClawtProvenanceStep, 1);
    copy->id = self->id;
    copy->turn = g_strdup(self->turn);
    copy->agent = g_strdup(self->agent);
    copy->task = g_strdup(self->task);
    copy->room = g_strdup(self->room);
    copy->at = self->at;
    copy->tool = g_strdup(self->tool);
    copy->step_class = g_strdup(self->step_class);
    copy->path = g_strdup(self->path);
    copy->detail = g_strdup(self->detail);
    copy->rehearsal_id = g_strdup(self->rehearsal_id);

    return copy;
}

void
clawt_provenance_step_free(ClawtProvenanceStep *self)
{
    if (self == NULL)
        return;

    g_free(self->turn);
    g_free(self->agent);
    g_free(self->task);
    g_free(self->room);
    g_free(self->tool);
    g_free(self->step_class);
    g_free(self->path);
    g_free(self->detail);
    g_free(self->rehearsal_id);
    g_free(self);
}

static void
add_member(JsonBuilder *builder, const gchar *name, const gchar *value)
{
    if (value == NULL)
        return;

    json_builder_set_member_name(builder, name);
    json_builder_add_string_value(builder, value);
}

void
clawt_provenance_step_to_json(const ClawtProvenanceStep *self,
                              JsonBuilder               *builder)
{
    g_return_if_fail(self != NULL);
    g_return_if_fail(JSON_IS_BUILDER(builder));

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "id");
    json_builder_add_int_value(builder, self->id);
    add_member(builder, "turn", self->turn);
    add_member(builder, "agent", self->agent);
    add_member(builder, "task", self->task);
    add_member(builder, "room", self->room);
    json_builder_set_member_name(builder, "at");
    json_builder_add_int_value(builder, self->at / G_USEC_PER_SEC);
    json_builder_set_member_name(builder, "at_us");
    json_builder_add_int_value(builder, self->at);
    add_member(builder, "tool", self->tool);
    add_member(builder, "class", self->step_class);
    add_member(builder, "path", self->path);
    add_member(builder, "detail", self->detail);
    add_member(builder, "rehearsal_id", self->rehearsal_id);
    json_builder_end_object(builder);
}

/* ── What gets recorded ──────────────────────────────────────────── */

/* The tool's own name: what follows the last `__` of an MCP prefix. */
static const gchar *
bare_tool_name(const gchar *tool)
{
    const gchar *name = tool;
    const gchar *sep;

    while ((sep = strstr(name, "__")) != NULL && sep[2] != '\0')
        name = sep + 2;

    return name;
}

/*
 * The CLI tools that write a file they name.  Claude Code's spelling and
 * the lower-case one opencode and others use; ignoring case covers both.
 */
static const gchar *const FILE_TOOLS[] = {
    "Write", "Edit", "MultiEdit", "NotebookEdit", NULL
};

/* The CLI's own shell. */
static const gchar *const SHELL_TOOLS[] = {
    "Bash", "shell", NULL
};

static gboolean
name_in(const gchar *name, const gchar *const *list)
{
    guint i;

    for (i = 0; list[i] != NULL; i++) {
        if (g_ascii_strcasecmp(name, list[i]) == 0)
            return TRUE;
    }

    return FALSE;
}

const gchar *
clawt_provenance_classify_tool(const gchar *tool)
{
    const gchar *name;

    if (tool == NULL || *tool == '\0')
        return NULL;

    name = bare_tool_name(tool);

    if (name_in(name, FILE_TOOLS))
        return CLAWT_PROVENANCE_CLASS_FILE;

    if (name_in(name, SHELL_TOOLS))
        return CLAWT_PROVENANCE_CLASS_SHELL;

    return NULL;
}

/*
 * The token a cut went through, dropped: everything after the last space
 * or separator before the "..." a clipped preview ends in.  Redaction
 * matches a key by its whole shape, so a key cut short -- "sk-ant-api03-
 * ABCDEF..." -- is too short to be recognised and would be kept as a
 * prefix of the real one.  A fragment of anything else says little, so
 * the fragment of whatever was cut goes, whatever it was.
 */
static gchar *
drop_cut_token(gchar *clipped)
{
    gsize length;
    gchar *end;

    if (clipped == NULL || !g_str_has_suffix(clipped, "..."))
        return clipped;

    length = strlen(clipped) - 3;
    end = clipped + length;

    while (end > clipped && strchr(" \t\"'=:,;()[]{}<>", end[-1]) == NULL)
        end--;

    /* Nothing before the cut but the one token: keep the "..." alone. */
    memmove(end, "...", 4);

    return clipped;
}

/*
 * Whether a preview is the runtime's clipped form: it cuts an argument at
 * 160 characters and appends "...", and a path cut there names some
 * other file.
 */
static gboolean
preview_was_clipped(const gchar *detail)
{
    return detail != NULL &&
           g_str_has_suffix(detail, "...") &&
           g_utf8_strlen(detail, -1) >= PROVENANCE_PREVIEW_CHARS;
}

ClawtProvenanceStep *
clawt_provenance_step_from_turn(ClawtTurnStep *step,
                                const gchar   *turn,
                                const gchar   *task)
{
    g_autoptr(ClawtProvenanceStep) row = NULL;
    const gchar *step_class;
    const gchar *tool;
    const gchar *detail;
    gboolean failed;
    gboolean clipped;

    g_return_val_if_fail(step != NULL, NULL);

    if (clawt_turn_step_get_kind(step) != CLAWT_STEP_TOOL)
        return NULL;

    tool = clawt_turn_step_get_tool_name(step);
    step_class = clawt_provenance_classify_tool(tool);

    if (step_class == NULL)
        return NULL;

    failed = clawt_turn_step_get_failed(step);
    detail = clawt_turn_step_get_detail(step);

    /*
     * A failure arrives as its own step with the tool's name and nothing
     * else.  Kept for a file tool, because "the Edit before the commit"
     * should not be an Edit that never happened; not for a shell, whose
     * started row already says the command ran.
     */
    if (failed) {
        if (g_strcmp0(step_class, CLAWT_PROVENANCE_CLASS_FILE) != 0)
            return NULL;
        step_class = CLAWT_PROVENANCE_CLASS_FILE_FAILED;
    }

    row = clawt_provenance_step_new(step_class);
    row->turn = g_strdup(turn);
    row->agent = g_strdup(clawt_turn_step_get_agent_id(step));
    row->room = g_strdup(clawt_turn_step_get_room_id(step));
    row->task = g_strdup(task);
    row->tool = g_strdup(tool);

    if (clawt_turn_step_get_timestamp(step) > 0)
        row->at = clawt_turn_step_get_timestamp(step);

    /*
     * The runtime clipped its preview before it got here, so a key it cut
     * through cannot be recognised now: its cut token goes too.  Asked of
     * the preview as it came, since redacting can shorten it.
     */
    clipped = preview_was_clipped(detail);
    row->detail = clawt_redact_secrets(detail);
    if (clipped)
        row->detail = drop_cut_token(row->detail);

    /*
     * The path is the detail, because the runtime previews `file_path`
     * (then `path`) before anything else -- except NotebookEdit, whose
     * argument is `notebook_path` and which the runtime previews by
     * whatever string comes first.  That is only taken as a path when it
     * names a notebook.
     */
    if (g_strcmp0(step_class, CLAWT_PROVENANCE_CLASS_FILE) == 0 &&
        row->detail != NULL && *row->detail != '\0' && !clipped) {
        if (g_ascii_strcasecmp(bare_tool_name(tool), "NotebookEdit") != 0 ||
            g_str_has_suffix(row->detail, ".ipynb"))
            row->path = g_strdup(row->detail);
    }

    return g_steal_pointer(&row);
}

/*
 * The arguments worth showing beside a clawtilla tool, in order: what a
 * person reading the ledger would use to recognise the call.
 */
static const gchar *const TOOL_DETAIL_KEYS[] = {
    "command", "agent_id", "agent", "task_id", "task", "to", "room_id",
    "path", "url", "name", "title", "query", "body", "prompt", NULL
};

/* Argument names that say their value is a credential of some kind. */
static const gchar *const SECRET_WORDS[] = {
    "secret", "password", "token", "credential", "passphrase", NULL
};

static gboolean
names_a_secret(const gchar *name)
{
    g_autofree gchar *lower = NULL;
    guint i;

    if (name == NULL)
        return FALSE;

    lower = g_ascii_strdown(name, -1);

    for (i = 0; SECRET_WORDS[i] != NULL; i++) {
        if (strstr(lower, SECRET_WORDS[i]) != NULL)
            return TRUE;
    }

    return FALSE;
}

/*
 * One line, redacted, then at most PROVENANCE_PREVIEW_CHARS.  Redacted
 * before it is clipped, so a key the cut would go through is replaced
 * whole first; and the token the cut goes through is dropped anyway, for
 * the credential redaction has no shape for.
 */
static gchar *
preview_of(const gchar *raw)
{
    g_autofree gchar *line = NULL;
    g_autofree gchar *redacted = NULL;
    gchar *newline;

    if (raw == NULL || *raw == '\0')
        return NULL;

    line = g_strdup(raw);
    newline = strchr(line, '\n');
    if (newline != NULL)
        *newline = '\0';

    if (!g_utf8_validate(line, -1, NULL))
        return NULL;

    redacted = clawt_redact_secrets(line);

    if (g_utf8_strlen(redacted, -1) > PROVENANCE_PREVIEW_CHARS) {
        const gchar *end = g_utf8_offset_to_pointer(redacted,
                                                    PROVENANCE_PREVIEW_CHARS);

        return drop_cut_token(g_strdup_printf("%.*s...",
                                              (int)(end - redacted),
                                              redacted));
    }

    return g_steal_pointer(&redacted);
}

gchar *
clawt_provenance_tool_detail(const gchar *tool, JsonObject *arguments)
{
    guint i;

    /*
     * A tool that handles a secret records its name and nothing else:
     * clawtilla_browser_fill_secret is called with a one-shot reference,
     * clawtilla_secret_ref with the entry it mints one for, and neither
     * belongs in a file kept for a year whatever redaction might catch.
     */
    if (tool == NULL || names_a_secret(bare_tool_name(tool)) ||
        arguments == NULL)
        return NULL;

    for (i = 0; TOOL_DETAIL_KEYS[i] != NULL; i++) {
        JsonNode *node;

        if (!json_object_has_member(arguments, TOOL_DETAIL_KEYS[i]))
            continue;

        node = json_object_get_member(arguments, TOOL_DETAIL_KEYS[i]);

        if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
            json_node_get_value_type(node) != G_TYPE_STRING)
            continue;

        return preview_of(json_node_get_string(node));
    }

    return NULL;
}

/* ── The ledger ──────────────────────────────────────────────────── */

struct _ClawtProvenance {
    GObject parent_instance;

    gchar   *path;

    /*
     * The reading connection, the caller's.  Guarded by its own lock so
     * a read from a worker (the agent tool's) and one from the main loop
     * never share a statement.
     */
    sqlite3 *read_db;
    GMutex   read_lock;

    /*
     * Everything below is shared with the writer thread and guarded by
     * `lock`.  `queue` is what has been recorded and not taken; `flight`
     * is the batch the writer is writing now -- both are searched by a
     * read, so a row is visible from the moment it is recorded.
     */
    GMutex     lock;
    GCond      wake;     /* the writer: work, a flush, or stop */
    GCond      written;  /* the flushers: a batch went out */
    GQueue    *queue;    /* ClawtProvenanceStep* (owned) */
    GPtrArray *flight;   /* ClawtProvenanceStep* (owned) */
    gint64     next_id;
    guint64    recorded; /* rows ever recorded */
    guint64    done;     /* of those, the rows no longer waiting */
    guint      given_up; /* refused at the limit since the last write */
    guint      pending_max;
    gint       prune_days; /* -1: nothing asked */
    gboolean   flush_now;
    gboolean   stopping;
    guint      flush_ms;
    guint      write_delay_ms;

    GThread   *thread;
};

G_DEFINE_FINAL_TYPE(ClawtProvenance, clawt_provenance, G_TYPE_OBJECT)

static gboolean
open_database(const gchar *path, sqlite3 **out_db, GError **error)
{
    sqlite3 *db = NULL;

    if (sqlite3_open(path, &db) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "cannot open the provenance ledger %s: %s", path,
                    db != NULL ? sqlite3_errmsg(db) : "out of memory");
        /* sqlite3_open() leaves a handle even when it fails. */
        sqlite3_close_v2(db);
        return FALSE;
    }

    sqlite3_busy_timeout(db, PROVENANCE_BUSY_MS);
    *out_db = db;

    return TRUE;
}

static gboolean
exec_sql(sqlite3 *db, const gchar *sql, GError **error)
{
    gchar *message = NULL;

    if (sqlite3_exec(db, sql, NULL, NULL, &message) == SQLITE_OK)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                "provenance ledger: %s", message != NULL ? message : "failed");
    sqlite3_free(message);

    return FALSE;
}

/*
 * Whether a row's own content is what the database refused, so that trying
 * it again can only be refused again.
 */
static gboolean
row_is_refused(int code)
{
    switch (code & 0xff) {
    case SQLITE_CONSTRAINT:
    case SQLITE_MISMATCH:
    case SQLITE_TOOBIG:
    case SQLITE_RANGE:
        return TRUE;
    default:
        return FALSE;
    }
}

/*
 * Writes @rows in one transaction.  All of them or none: on %FALSE nothing
 * was committed and the caller still has every row to try again.  Only a
 * row the database will never take is left out, and said.
 */
static gboolean
write_rows(sqlite3 *db, GPtrArray *rows, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    guint refused = 0;
    guint i;

    if (!exec_sql(db, "BEGIN IMMEDIATE", error))
        return FALSE;

    if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO steps (id, turn, agent, task, room, "
            "  at, tool, class, path, detail, rehearsal_id) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            -1, &stmt, NULL) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "provenance ledger: preparing a row: %s",
                    sqlite3_errmsg(db));
        exec_sql(db, "ROLLBACK", NULL);
        return FALSE;
    }

    for (i = 0; i < rows->len; i++) {
        ClawtProvenanceStep *row = g_ptr_array_index(rows, i);
        int code;

        sqlite3_reset(stmt);
        sqlite3_bind_int64(stmt, 1, row->id);
        sqlite3_bind_text(stmt, 2, row->turn, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, row->agent, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 4, row->task, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 5, row->room, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 6, row->at);
        sqlite3_bind_text(stmt, 7, row->tool, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 8, row->step_class, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 9, row->path, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 10, row->detail, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 11, row->rehearsal_id, -1, SQLITE_STATIC);

        code = sqlite3_step(stmt);
        if (code == SQLITE_DONE)
            continue;

        if (row_is_refused(code)) {
            g_warning("provenance ledger: a row was refused: %s",
                      sqlite3_errmsg(db));
            refused++;
            continue;
        }

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "provenance ledger: writing a row: %s",
                    sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        exec_sql(db, "ROLLBACK", NULL);
        return FALSE;
    }

    sqlite3_finalize(stmt);

    if (!exec_sql(db, "COMMIT", error)) {
        exec_sql(db, "ROLLBACK", NULL);
        return FALSE;
    }

    if (refused > 0)
        g_warning("provenance ledger: %u of %u steps were given up: the "
                  "database does not take them", refused, rows->len);

    return TRUE;
}

/* Deletes what is older than @prune_days. */
static void
prune_rows(sqlite3 *db, gint prune_days)
{
    g_autoptr(GError) error = NULL;
    sqlite3_stmt *stmt = NULL;
    gint64 cutoff = g_get_real_time() -
                    (gint64)prune_days * 86400 * G_USEC_PER_SEC;

    /* Remembered before the rows that hold it can go. */
    if (!exec_sql(db,
            "INSERT INTO counters (name, value) "
            "SELECT 'steps', MAX(id) FROM steps WHERE 1 "
            "GROUP BY 1 HAVING MAX(id) IS NOT NULL "
            "ON CONFLICT(name) DO UPDATE SET "
            "value = MAX(value, excluded.value)", &error))
        g_warning("%s", error->message);

    if (sqlite3_prepare_v2(db, "DELETE FROM steps WHERE at < ?", -1,
                           &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, cutoff);
        if (sqlite3_step(stmt) != SQLITE_DONE)
            g_warning("provenance ledger: pruning: %s", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
    }

    /* The commit records go with the steps of the same age. */
    if (sqlite3_prepare_v2(db, "DELETE FROM commits WHERE recorded < ?",
                           -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, cutoff);
        if (sqlite3_step(stmt) != SQLITE_DONE)
            g_warning("provenance ledger: pruning commits: %s",
                      sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
    }
}

/*
 * Sleeps, with the lock held, until there is something to write.  After a
 * failed attempt that is a moment later, whatever has arrived meanwhile;
 * otherwise it is a row, given the flush interval to become a batch.  A
 * flush and the end of the ledger are both now.
 */
static void
wait_for_work(ClawtProvenance *self, gboolean failed)
{
    gint64 deadline;

    while (!failed && !self->stopping && !self->flush_now &&
           g_queue_is_empty(self->queue) && self->prune_days < 0)
        g_cond_wait(&self->wake, &self->lock);

    deadline = g_get_monotonic_time() + G_TIME_SPAN_MILLISECOND *
               (gint64)(failed ? PROVENANCE_RETRY_MS : self->flush_ms);

    while (!self->stopping && !self->flush_now &&
           (failed ||
            g_queue_get_length(self->queue) < PROVENANCE_BATCH_ROWS)) {
        if (!g_cond_wait_until(&self->wake, &self->lock, deadline))
            break;
    }
}

/*
 * The writer.  Nothing here runs on the thread that records, which is the
 * whole point: the daemon's loop never waits on the disk for a step.
 *
 * What it takes off the queue goes to `flight`, and stays there until it is
 * on disk.  A batch the database would not take -- another connection held
 * the lock past the busy timeout, the disk was full -- used to be dropped
 * and counted as written (VENTURE #1061); now it is tried again, with
 * whatever was recorded since behind it.  It is given up in two places
 * only: clawt_provenance_record() at the limit, and here at the end, after
 * one whole attempt that began when the ledger was already closing.
 */
static gpointer
writer_main(gpointer data)
{
    ClawtProvenance *self = data;
    sqlite3 *db = NULL;
    gboolean failed = FALSE;

    g_mutex_lock(&self->lock);

    for (;;) {
        g_autoptr(GError) error = NULL;
        gboolean last;
        gboolean written;
        guint64 target;
        guint given_up;
        guint delay;
        gint prune;

        wait_for_work(self, failed);

        while (!g_queue_is_empty(self->queue))
            g_ptr_array_add(self->flight, g_queue_pop_head(self->queue));

        prune = self->prune_days;
        self->prune_days = -1;
        self->flush_now = FALSE;
        last = self->stopping;
        target = self->recorded;
        delay = self->write_delay_ms;

        g_mutex_unlock(&self->lock);

        /* The test hook: a disk that takes this long per batch. */
        if (delay > 0 && self->flight->len > 0)
            g_usleep((gulong)delay * 1000);

        /*
         * `flight` is read here without the lock: only this thread changes
         * it, and a reader only looks.
         */
        written = db != NULL || open_database(self->path, &db, &error);
        if (written && self->flight->len > 0)
            written = write_rows(db, self->flight, &error);
        if (written && prune > 0)
            prune_rows(db, prune);

        g_mutex_lock(&self->lock);

        if (written) {
            given_up = self->given_up;
            self->given_up = 0;
            g_ptr_array_set_size(self->flight, 0);
            self->done = target;

            if (failed)
                g_message("provenance ledger: written again; %u steps were "
                          "given up meanwhile", given_up);
        } else {
            if (self->prune_days < 0)
                self->prune_days = prune;

            if (last)
                g_warning("%s; %u steps were given up at the end",
                          error->message,
                          (guint)(self->recorded - self->done) +
                          self->given_up);
            else if (!failed)
                g_warning("%s; %u steps wait and are tried again",
                          error->message, self->flight->len);
        }

        failed = !written;
        g_cond_broadcast(&self->written);

        if (last)
            break;
    }

    g_mutex_unlock(&self->lock);

    if (db != NULL)
        sqlite3_close_v2(db);

    return NULL;
}

ClawtProvenance *
clawt_provenance_new(const gchar *path, GError **error)
{
    g_autoptr(ClawtProvenance) self = NULL;
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(path != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_PROVENANCE, NULL);
    self->path = g_strdup(path);

    if (!open_database(path, &self->read_db, error))
        return NULL;

    /*
     * WAL, so the writer thread's transactions never block a read, and
     * the schema before the thread starts.
     */
    if (!exec_sql(self->read_db, "PRAGMA journal_mode=WAL", error) ||
        !exec_sql(self->read_db, SCHEMA, error))
        return NULL;

    /* Ids are assigned at record time, so a queued row has one already. */
    if (sqlite3_prepare_v2(self->read_db, "SELECT MAX(id) FROM steps", -1,
                           &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            self->next_id = sqlite3_column_int64(stmt, 0) + 1;
        sqlite3_finalize(stmt);
    }

    stmt = NULL;
    if (sqlite3_prepare_v2(self->read_db,
                           "SELECT value FROM counters WHERE name = 'steps'",
                           -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW &&
            sqlite3_column_int64(stmt, 0) + 1 > self->next_id)
            self->next_id = sqlite3_column_int64(stmt, 0) + 1;
        sqlite3_finalize(stmt);
    }

    if (self->next_id < 1)
        self->next_id = 1;

    self->thread = g_thread_try_new("clawt-provenance", writer_main, self,
                                    error);
    if (self->thread == NULL)
        return NULL;

    return g_steal_pointer(&self);
}

const gchar *
clawt_provenance_get_path(ClawtProvenance *self)
{
    g_return_val_if_fail(CLAWT_IS_PROVENANCE(self), NULL);

    return self->path;
}

void
clawt_provenance_set_flush_interval(ClawtProvenance *self, guint milliseconds)
{
    g_return_if_fail(CLAWT_IS_PROVENANCE(self));

    g_mutex_lock(&self->lock);
    self->flush_ms = MAX(milliseconds, 1);
    g_cond_signal(&self->wake);
    g_mutex_unlock(&self->lock);
}

void
clawt_provenance_set_write_delay(ClawtProvenance *self, guint milliseconds)
{
    g_return_if_fail(CLAWT_IS_PROVENANCE(self));

    g_mutex_lock(&self->lock);
    self->write_delay_ms = milliseconds;
    g_mutex_unlock(&self->lock);
}

void
clawt_provenance_set_pending_max(ClawtProvenance *self, guint rows)
{
    g_return_if_fail(CLAWT_IS_PROVENANCE(self));

    g_mutex_lock(&self->lock);
    self->pending_max = MAX(rows, 1);
    g_mutex_unlock(&self->lock);
}

void
clawt_provenance_record(ClawtProvenance           *self,
                        const ClawtProvenanceStep *step)
{
    ClawtProvenanceStep *row;

    g_return_if_fail(CLAWT_IS_PROVENANCE(self));
    g_return_if_fail(step != NULL);

    row = clawt_provenance_step_copy(step);

    if (row->step_class == NULL)
        row->step_class = g_strdup("");

    if (row->at <= 0)
        row->at = g_get_real_time();

    /*
     * Redacted here and not by the caller, so no writer -- a turn step,
     * a tool call, a rehearsal -- can put a raw detail into the file.
     * Idempotent, so a detail redacted already is unchanged.
     */
    if (row->detail != NULL) {
        g_autofree gchar *redacted = clawt_redact_secrets(row->detail);

        g_free(row->detail);

        if (g_utf8_strlen(redacted, -1) > CLAWT_PROVENANCE_DETAIL_MAX) {
            const gchar *end = g_utf8_offset_to_pointer(
                redacted, CLAWT_PROVENANCE_DETAIL_MAX);

            row->detail = drop_cut_token(g_strdup_printf(
                "%.*s...", (int)(end - redacted), redacted));
        } else {
            row->detail = g_steal_pointer(&redacted);
        }
    }

    g_mutex_lock(&self->lock);

    /* Nobody is left to write it, and a queue that only grows helps no one. */
    if (self->stopping) {
        g_mutex_unlock(&self->lock);
        clawt_provenance_step_free(row);
        return;
    }

    /* Said once for each lockout; the count is said when it ends. */
    if (self->recorded - self->done >= self->pending_max) {
        gboolean first = self->given_up++ == 0;
        guint waiting = (guint)(self->recorded - self->done);

        g_mutex_unlock(&self->lock);
        clawt_provenance_step_free(row);
        if (first)
            g_warning("provenance ledger: %u steps wait for the database, "
                      "which is the most it keeps; new ones are given up",
                      waiting);
        return;
    }

    row->id = self->next_id++;
    g_queue_push_tail(self->queue, row);
    self->recorded++;

    if (g_queue_get_length(self->queue) >= PROVENANCE_BATCH_ROWS)
        g_cond_signal(&self->wake);
    else if (g_queue_get_length(self->queue) == 1)
        g_cond_signal(&self->wake);

    g_mutex_unlock(&self->lock);
}

gboolean
clawt_provenance_flush(ClawtProvenance *self)
{
    gint64 deadline;
    guint64 target;
    gboolean written;

    g_return_val_if_fail(CLAWT_IS_PROVENANCE(self), FALSE);

    deadline = g_get_monotonic_time() +
               PROVENANCE_FLUSH_WAIT_MS * G_TIME_SPAN_MILLISECOND;

    g_mutex_lock(&self->lock);
    target = self->recorded;

    /*
     * Asked once: the writer takes everything queued at its next attempt,
     * and one that fails is tried again on its own.
     */
    if (self->done < target) {
        self->flush_now = TRUE;
        g_cond_signal(&self->wake);
    }

    while (self->done < target && self->thread != NULL)
        if (!g_cond_wait_until(&self->written, &self->lock, deadline))
            break;

    written = self->done >= target;
    g_mutex_unlock(&self->lock);

    return written;
}

void
clawt_provenance_close(ClawtProvenance *self)
{
    GThread *thread;

    g_return_if_fail(CLAWT_IS_PROVENANCE(self));

    g_mutex_lock(&self->lock);
    self->stopping = TRUE;
    thread = g_steal_pointer(&self->thread);
    g_cond_signal(&self->wake);
    g_mutex_unlock(&self->lock);

    /*
     * The writer tries what is queued once more before it ends, so this is
     * at most two busy timeouts however long a lock lasts.
     */
    if (thread != NULL)
        g_thread_join(thread);
}

guint
clawt_provenance_get_pending(ClawtProvenance *self)
{
    guint pending;

    g_return_val_if_fail(CLAWT_IS_PROVENANCE(self), 0);

    g_mutex_lock(&self->lock);
    pending = (guint)(self->recorded - self->done);
    g_mutex_unlock(&self->lock);

    return pending;
}

void
clawt_provenance_prune(ClawtProvenance *self, guint keep_days)
{
    g_return_if_fail(CLAWT_IS_PROVENANCE(self));

    if (keep_days == 0)
        return;

    g_mutex_lock(&self->lock);
    self->prune_days = (gint)MIN(keep_days, (guint)G_MAXINT / 2);
    g_cond_signal(&self->wake);
    g_mutex_unlock(&self->lock);
}

/* ── Reading ─────────────────────────────────────────────────────── */

static gchar *
column_text(sqlite3_stmt *stmt, gint column)
{
    const unsigned char *text = sqlite3_column_text(stmt, column);

    return text != NULL ? g_strdup((const gchar *)text) : NULL;
}

static gint
compare_steps(gconstpointer a, gconstpointer b)
{
    const ClawtProvenanceStep *left = *(ClawtProvenanceStep *const *)a;
    const ClawtProvenanceStep *right = *(ClawtProvenanceStep *const *)b;

    if (left->at != right->at)
        return left->at < right->at ? -1 : 1;

    return left->id < right->id ? -1 : (left->id > right->id ? 1 : 0);
}

/* Whether @row matches the column a query is filtering on. */
static gboolean
row_matches(const ClawtProvenanceStep *row, const gchar *column,
            const gchar *value)
{
    if (g_strcmp0(column, "turn") == 0)
        return g_strcmp0(row->turn, value) == 0;
    if (g_strcmp0(column, "task") == 0)
        return g_strcmp0(row->task, value) == 0;
    if (g_strcmp0(column, "rehearsal_id") == 0)
        return g_strcmp0(row->rehearsal_id, value) == 0;

    return FALSE;
}

/*
 * Every row whose @column is @value: the queued and in-flight ones
 * first, under the lock, then the database; a row written between the
 * two is seen twice and kept once, by id.
 */
static GPtrArray *
steps_where(ClawtProvenance *self, const gchar *column, const gchar *value,
            GError **error)
{
    g_autoptr(GPtrArray) rows = NULL;
    g_autoptr(GHashTable) seen = NULL;
    g_autofree gchar *sql = NULL;
    sqlite3_stmt *stmt = NULL;
    GList *link;
    guint i;

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_provenance_step_free);
    seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);

    if (value == NULL || *value == '\0')
        return g_steal_pointer(&rows);

    g_mutex_lock(&self->lock);

    for (link = self->queue->head; link != NULL; link = link->next) {
        if (row_matches(link->data, column, value))
            g_ptr_array_add(rows, clawt_provenance_step_copy(link->data));
    }

    for (i = 0; i < self->flight->len; i++) {
        if (row_matches(g_ptr_array_index(self->flight, i), column, value))
            g_ptr_array_add(rows, clawt_provenance_step_copy(
                g_ptr_array_index(self->flight, i)));
    }

    g_mutex_unlock(&self->lock);

    for (i = 0; i < rows->len; i++) {
        gint64 *id = g_new(gint64, 1);

        *id = ((ClawtProvenanceStep *)g_ptr_array_index(rows, i))->id;
        g_hash_table_add(seen, id);
    }

    /* @column is one of three names this file chose, never input. */
    sql = g_strdup_printf("SELECT id, turn, agent, task, room, at, tool, "
                          "class, path, detail, rehearsal_id FROM steps "
                          "WHERE %s = ? ORDER BY at, id", column);

    g_mutex_lock(&self->read_lock);

    if (sqlite3_prepare_v2(self->read_db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "reading the provenance ledger: %s",
                    sqlite3_errmsg(self->read_db));
        g_mutex_unlock(&self->read_lock);
        return NULL;
    }

    sqlite3_bind_text(stmt, 1, value, -1, SQLITE_TRANSIENT);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ClawtProvenanceStep *row;
        gint64 id = sqlite3_column_int64(stmt, 0);

        if (g_hash_table_contains(seen, &id))
            continue;

        row = g_new0(ClawtProvenanceStep, 1);
        row->id = id;
        row->turn = column_text(stmt, 1);
        row->agent = column_text(stmt, 2);
        row->task = column_text(stmt, 3);
        row->room = column_text(stmt, 4);
        row->at = sqlite3_column_int64(stmt, 5);
        row->tool = column_text(stmt, 6);
        row->step_class = column_text(stmt, 7);
        row->path = column_text(stmt, 8);
        row->detail = column_text(stmt, 9);
        row->rehearsal_id = column_text(stmt, 10);
        g_ptr_array_add(rows, row);
    }

    sqlite3_finalize(stmt);
    g_mutex_unlock(&self->read_lock);

    g_ptr_array_sort(rows, compare_steps);

    return g_steal_pointer(&rows);
}

GPtrArray *
clawt_provenance_steps_for_turn(ClawtProvenance  *self,
                                const gchar      *turn,
                                GError          **error)
{
    g_return_val_if_fail(CLAWT_IS_PROVENANCE(self), NULL);

    return steps_where(self, "turn", turn, error);
}

GPtrArray *
clawt_provenance_steps_for_task(ClawtProvenance  *self,
                                const gchar      *task,
                                GError          **error)
{
    g_return_val_if_fail(CLAWT_IS_PROVENANCE(self), NULL);

    return steps_where(self, "task", task, error);
}

GPtrArray *
clawt_provenance_steps_for_rehearsal(ClawtProvenance  *self,
                                     const gchar      *rehearsal_id,
                                     GError          **error)
{
    g_return_val_if_fail(CLAWT_IS_PROVENANCE(self), NULL);

    return steps_where(self, "rehearsal_id", rehearsal_id, error);
}

/* ── Commits ─────────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(ClawtProvenanceCommit, clawt_provenance_commit,
                    clawt_provenance_commit_copy, clawt_provenance_commit_free)

ClawtProvenanceCommit *
clawt_provenance_commit_new(const gchar *sha)
{
    ClawtProvenanceCommit *self = g_new0(ClawtProvenanceCommit, 1);

    self->sha = g_strdup(sha);

    return self;
}

ClawtProvenanceCommit *
clawt_provenance_commit_copy(const ClawtProvenanceCommit *self)
{
    ClawtProvenanceCommit *copy;

    g_return_val_if_fail(self != NULL, NULL);

    copy = clawt_provenance_commit_new(self->sha);
    copy->task = g_strdup(self->task);
    copy->agent = g_strdup(self->agent);
    copy->turn = g_strdup(self->turn);
    copy->request = g_strdup(self->request);
    copy->at = self->at;

    return copy;
}

void
clawt_provenance_commit_free(ClawtProvenanceCommit *self)
{
    if (self == NULL)
        return;

    g_free(self->sha);
    g_free(self->task);
    g_free(self->agent);
    g_free(self->turn);
    g_free(self->request);
    g_free(self);
}

/*
 * On the caller's connection, under its lock: the writer thread has its
 * own connection and WAL lets the two take turns, so a commit record
 * never waits behind a batch of steps for longer than the busy timeout.
 * The caller is a worker -- the header says so -- because this is a
 * write to the disk.
 */
gboolean
clawt_provenance_record_commits(ClawtProvenance  *self,
                                GPtrArray        *commits,
                                GPtrArray       **out_new,
                                GError          **error)
{
    g_autoptr(GPtrArray) fresh = NULL;
    sqlite3_stmt *stmt = NULL;
    gint64 now = g_get_real_time();
    guint i;

    g_return_val_if_fail(CLAWT_IS_PROVENANCE(self), FALSE);
    g_return_val_if_fail(commits != NULL, FALSE);

    fresh = g_ptr_array_new_with_free_func(g_free);

    g_mutex_lock(&self->read_lock);

    if (!exec_sql(self->read_db, "BEGIN IMMEDIATE", error)) {
        g_mutex_unlock(&self->read_lock);
        return FALSE;
    }

    /* OR IGNORE: the first turn to see a commit is the one that made it. */
    if (sqlite3_prepare_v2(self->read_db,
            "INSERT OR IGNORE INTO commits "
            "  (sha, task, agent, turn, request, at, recorded) "
            "VALUES (?, ?, ?, ?, ?, ?, ?)", -1, &stmt, NULL) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "provenance ledger: preparing a commit: %s",
                    sqlite3_errmsg(self->read_db));
        exec_sql(self->read_db, "ROLLBACK", NULL);
        g_mutex_unlock(&self->read_lock);
        return FALSE;
    }

    for (i = 0; i < commits->len; i++) {
        const ClawtProvenanceCommit *commit = g_ptr_array_index(commits, i);

        if (commit == NULL || commit->sha == NULL || *commit->sha == '\0')
            continue;

        sqlite3_reset(stmt);
        sqlite3_bind_text(stmt, 1, commit->sha, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, commit->task, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, commit->agent, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 4, commit->turn, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 5, commit->request, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 6, commit->at);
        sqlite3_bind_int64(stmt, 7, now);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "provenance ledger: writing commit %s: %s",
                        commit->sha, sqlite3_errmsg(self->read_db));
            sqlite3_finalize(stmt);
            exec_sql(self->read_db, "ROLLBACK", NULL);
            g_mutex_unlock(&self->read_lock);
            return FALSE;
        }

        if (sqlite3_changes(self->read_db) > 0)
            g_ptr_array_add(fresh, g_strdup(commit->sha));
    }

    sqlite3_finalize(stmt);

    if (!exec_sql(self->read_db, "COMMIT", error)) {
        exec_sql(self->read_db, "ROLLBACK", NULL);
        g_mutex_unlock(&self->read_lock);
        return FALSE;
    }

    g_mutex_unlock(&self->read_lock);

    if (out_new != NULL)
        *out_new = g_steal_pointer(&fresh);

    return TRUE;
}

ClawtProvenanceCommit *
clawt_provenance_commit_lookup(ClawtProvenance  *self,
                               const gchar      *sha,
                               GError          **error)
{
    ClawtProvenanceCommit *found = NULL;
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_PROVENANCE(self), NULL);

    if (sha == NULL || *sha == '\0')
        return NULL;

    g_mutex_lock(&self->read_lock);

    if (sqlite3_prepare_v2(self->read_db,
            "SELECT sha, task, agent, turn, request, at FROM commits "
            "WHERE sha = ?", -1, &stmt, NULL) != SQLITE_OK) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "reading the provenance ledger: %s",
                    sqlite3_errmsg(self->read_db));
        g_mutex_unlock(&self->read_lock);
        return NULL;
    }

    sqlite3_bind_text(stmt, 1, sha, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW) {
        found = g_new0(ClawtProvenanceCommit, 1);
        found->sha = column_text(stmt, 0);
        found->task = column_text(stmt, 1);
        found->agent = column_text(stmt, 2);
        found->turn = column_text(stmt, 3);
        found->request = column_text(stmt, 4);
        found->at = sqlite3_column_int64(stmt, 5);
    }

    sqlite3_finalize(stmt);
    g_mutex_unlock(&self->read_lock);

    return found;
}

/* ── GObject ─────────────────────────────────────────────────────── */

static void
clawt_provenance_dispose(GObject *object)
{
    ClawtProvenance *self = CLAWT_PROVENANCE(object);

    clawt_provenance_close(self);

    G_OBJECT_CLASS(clawt_provenance_parent_class)->dispose(object);
}

static void
clawt_provenance_finalize(GObject *object)
{
    ClawtProvenance *self = CLAWT_PROVENANCE(object);

    if (self->read_db != NULL)
        sqlite3_close_v2(self->read_db);

    g_queue_free_full(self->queue, (GDestroyNotify)clawt_provenance_step_free);
    g_ptr_array_unref(self->flight);
    g_mutex_clear(&self->lock);
    g_mutex_clear(&self->read_lock);
    g_cond_clear(&self->wake);
    g_cond_clear(&self->written);
    g_free(self->path);

    G_OBJECT_CLASS(clawt_provenance_parent_class)->finalize(object);
}

static void
clawt_provenance_class_init(ClawtProvenanceClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_provenance_dispose;
    object_class->finalize = clawt_provenance_finalize;
}

static void
clawt_provenance_init(ClawtProvenance *self)
{
    g_mutex_init(&self->lock);
    g_mutex_init(&self->read_lock);
    g_cond_init(&self->wake);
    g_cond_init(&self->written);
    self->queue = g_queue_new();
    self->flight = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_provenance_step_free);
    self->prune_days = -1;
    self->flush_ms = PROVENANCE_FLUSH_MS;
    self->pending_max = PROVENANCE_PENDING_MAX;
    self->next_id = 1;
}
