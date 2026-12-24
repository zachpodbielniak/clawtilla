/*
 * clawt-trigger-store.c - What a trigger has been sent, and what came of it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "trigger/clawt-trigger-store.h"

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

/*
 * WAL and a busy timeout for the same reason the mailbox has them: the
 * ingress writes a receipt from a request while the IPC surface is
 * reading the listing, and a reader that gives up with SQLITE_BUSY
 * reports "no deliveries", which is the answer this store exists to stop
 * being wrong about.
 */
static const gchar SCHEMA_SQL[] =
    "PRAGMA journal_mode=WAL;"
    "PRAGMA synchronous=NORMAL;"
    "CREATE TABLE IF NOT EXISTS endpoints ("
    "  trigger_id TEXT PRIMARY KEY,"
    "  endpoint   TEXT NOT NULL UNIQUE,"
    "  verified   INTEGER NOT NULL DEFAULT 0,"
    "  capture    TEXT,"
    "  created_at INTEGER NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS deliveries ("
    "  id          INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  trigger_id  TEXT NOT NULL,"
    "  delivery_id TEXT,"
    "  event_name  TEXT,"
    "  repo        TEXT,"
    "  branch      TEXT,"
    "  actor       TEXT,"
    "  outcome     INTEGER NOT NULL,"
    "  detail      TEXT,"
    "  task_id     TEXT,"
    "  finished    INTEGER NOT NULL DEFAULT 0,"
    "  created_at  INTEGER NOT NULL"
    ");"
    /*
     * The uniqueness that makes a retry idempotent, and the reason it is
     * partial: a sender that gives no delivery id tells us nothing about
     * whether this is a retry, and a plain unique index would then treat
     * every such delivery after the first as a duplicate and drop it.
     */
    "CREATE UNIQUE INDEX IF NOT EXISTS deliveries_unique"
    "  ON deliveries(trigger_id, delivery_id)"
    "  WHERE delivery_id IS NOT NULL AND delivery_id <> '';"
    "CREATE INDEX IF NOT EXISTS deliveries_by_time"
    "  ON deliveries(trigger_id, created_at);"
    /*
     * Where a pull-based catch-up has read to, per trigger. A table of
     * its own rather than a column on endpoints: it describes the
     * sender's feed, and rotating an endpoint must not rewind it.
     */
    "CREATE TABLE IF NOT EXISTS cursors ("
    "  trigger_id TEXT PRIMARY KEY,"
    "  cursor     TEXT NOT NULL,"
    "  updated_at INTEGER NOT NULL"
    ");";

#define BUSY_TIMEOUT_MS (5000)

struct _ClawtTriggerStore {
    GObject parent_instance;

    sqlite3 *db;
    gchar   *path;
};

G_DEFINE_FINAL_TYPE(ClawtTriggerStore, clawt_trigger_store, G_TYPE_OBJECT)

GType
clawt_delivery_outcome_get_type(void)
{
    static gsize type_id = 0;

    if (g_once_init_enter(&type_id)) {
        static const GEnumValue values[] = {
            { CLAWT_DELIVERY_RAN, "CLAWT_DELIVERY_RAN", "ran" },
            { CLAWT_DELIVERY_DUPLICATE, "CLAWT_DELIVERY_DUPLICATE",
              "duplicate" },
            { CLAWT_DELIVERY_IGNORED, "CLAWT_DELIVERY_IGNORED", "ignored" },
            { CLAWT_DELIVERY_CAPTURED, "CLAWT_DELIVERY_CAPTURED",
              "captured" },
            { CLAWT_DELIVERY_REFUSED, "CLAWT_DELIVERY_REFUSED", "refused" },
            { CLAWT_DELIVERY_FAILED, "CLAWT_DELIVERY_FAILED", "failed" },
            { CLAWT_DELIVERY_DROPPED, "CLAWT_DELIVERY_DROPPED", "dropped" },
            { CLAWT_DELIVERY_POSTED, "CLAWT_DELIVERY_POSTED", "posted" },
            { 0, NULL, NULL }
        };
        GType id = g_enum_register_static("ClawtDeliveryOutcome", values);

        g_once_init_leave(&type_id, id);
    }

    return type_id;
}

static void
set_sqlite_error(GError **error, sqlite3 *db, const gchar *what)
{
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "%s: %s", what,
                db != NULL ? sqlite3_errmsg(db) : "no database");
}

/*
 * Whether a column is already on a table.
 *
 * Asked rather than inferred from a failed ALTER.  "Add it and ignore
 * the error" cannot tell a column that is already there from a database
 * that is unwritable, and the second has to stay an error -- CREATE
 * TABLE IF NOT EXISTS does nothing at all to a file that already has the
 * table, so every column added after the first release reaches new
 * databases only.
 */
static gboolean
has_column(sqlite3 *db, const gchar *table, const gchar *column)
{
    g_autofree gchar *sql = NULL;
    sqlite3_stmt *stmt = NULL;
    gboolean found = FALSE;

    /*
     * PRAGMA takes no parameters, so the table name is spliced in.  It
     * is a literal at every call site here and never reaches this from a
     * config file or a delivery.
     */
    sql = g_strdup_printf("PRAGMA table_info(%s)", table);

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (g_strcmp0((const gchar *)sqlite3_column_text(stmt, 1),
                      column) == 0) {
            found = TRUE;
            break;
        }
    }

    sqlite3_finalize(stmt);

    return found;
}

/*
 * The schema, and the migrations that bring an older file up to it.
 *
 * One function so that a column added later reaches a database that
 * already exists.  Skipping this is how a fleet's mailboxes were all
 * quarantined as corrupt on an upgrade; a trigger store failing the same
 * way would lose every receipt and every dedup key at once, so every
 * retry queued behind the upgrade would run a second time.
 */
static gboolean
apply_schema(sqlite3 *db, GError **error)
{
    if (db == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the trigger database is not open");
        return FALSE;
    }

    if (sqlite3_exec(db, SCHEMA_SQL, NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, db, "creating the trigger schema");
        return FALSE;
    }

    /* Additive migrations preserve receipt ids and deduplication keys. */
    if (!has_column(db, "deliveries", "finished")) {
        if (sqlite3_exec(db,
                         "ALTER TABLE deliveries ADD COLUMN finished"
                         " INTEGER NOT NULL DEFAULT 0",
                         NULL, NULL, NULL) != SQLITE_OK) {
            set_sqlite_error(error, db, "adding finished to the deliveries");
            return FALSE;
        }
    }

    if (!has_column(db, "deliveries", "event_json") &&
        sqlite3_exec(db, "ALTER TABLE deliveries ADD COLUMN event_json TEXT",
                     NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, db, "adding replay snapshots");
        return FALSE;
    }

    if ((!has_column(db, "deliveries", "agent_id") &&
         sqlite3_exec(db, "ALTER TABLE deliveries ADD COLUMN agent_id TEXT", NULL, NULL, NULL) != SQLITE_OK) ||
        (!has_column(db, "deliveries", "parent_key") &&
         sqlite3_exec(db, "ALTER TABLE deliveries ADD COLUMN parent_key TEXT", NULL, NULL, NULL) != SQLITE_OK)) {
        set_sqlite_error(error, db, "adding fan-out recipients");
        return FALSE;
    }

    return TRUE;
}

/* Persist normalized fields, never authentication headers or secrets.
 * Normalization can depend on headers that must not be retained, so
 * replaying the body alone would silently change the event's identity. */
static gchar *
event_snapshot(ClawtTriggerEvent *event)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonNode) root = NULL;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "provider");
    json_builder_add_int_value(builder, clawt_trigger_event_get_provider(event));
#define SNAPSHOT_FIELD(field) \
    json_builder_set_member_name(builder, #field); \
    json_builder_add_string_value(builder, clawt_trigger_event_get_##field(event))
    SNAPSHOT_FIELD(name);
    SNAPSHOT_FIELD(delivery_id);
    SNAPSHOT_FIELD(repo);
    SNAPSHOT_FIELD(ref);
    SNAPSHOT_FIELD(actor);
    SNAPSHOT_FIELD(title);
    SNAPSHOT_FIELD(url);
    SNAPSHOT_FIELD(number);
    SNAPSHOT_FIELD(kind);
    SNAPSHOT_FIELD(payload);
#undef SNAPSHOT_FIELD
    json_builder_end_object(builder);
    root = json_builder_get_root(builder);
    return json_to_string(root, FALSE);
}

ClawtTriggerEvent *
clawt_trigger_store_read_event(ClawtTriggerStore *self, const gchar *trigger_id,
                              gint64 *receipt, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    ClawtTriggerEvent *event;
    JsonObject *object;
    gint rc;
    const gchar *sql = *receipt == 0
        ? "SELECT id, event_json FROM deliveries WHERE trigger_id = ?"
          " AND event_json IS NOT NULL ORDER BY id DESC LIMIT 1"
        : "SELECT id, event_json FROM deliveries WHERE trigger_id = ? AND id = ?";

    if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "reading replay snapshot");
        return NULL;
    }
    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    if (*receipt != 0)
        sqlite3_bind_int64(stmt, 2, *receipt);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW || sqlite3_column_type(stmt, 1) == SQLITE_NULL) {
        if (rc != SQLITE_ROW && rc != SQLITE_DONE)
            set_sqlite_error(error, self->db, "reading replay snapshot");
        else
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                                "no replay snapshot for that receipt; old and unauthenticated receipts cannot be replayed");
        sqlite3_finalize(stmt);
        return NULL;
    }
    *receipt = sqlite3_column_int64(stmt, 0);
    if (!json_parser_load_from_data(parser,
            (const gchar *)sqlite3_column_text(stmt, 1), -1, error)) {
        sqlite3_finalize(stmt);
        return NULL;
    }
    sqlite3_finalize(stmt);
    if (!JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "invalid replay snapshot");
        return NULL;
    }
    object = json_node_get_object(json_parser_get_root(parser));
    {
        static const gchar *fields[] = {
            "name", "delivery_id", "repo", "ref", "actor",
            "title", "url", "number", "payload"
        };
        JsonNode *provider = json_object_get_member(object, "provider");
        guint i;
        gboolean valid = provider != NULL && JSON_NODE_HOLDS_VALUE(provider) &&
            json_node_get_value_type(provider) == G_TYPE_INT64 &&
            json_node_get_int(provider) >= CLAWT_TRIGGER_PROVIDER_GENERIC &&
            json_node_get_int(provider) < (gint64)clawt_trigger_provider_count();

        /* A corrupt archive/database must return an error, never trigger
         * JSON-GLib criticals or reinterpret missing fields as defaults. */
        for (i = 0; valid && i < G_N_ELEMENTS(fields); i++) {
            JsonNode *node = json_object_get_member(object, fields[i]);
            valid = node != NULL && (JSON_NODE_HOLDS_NULL(node) ||
                (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING));
        }
        if (!valid) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "invalid replay snapshot fields");
            return NULL;
        }
    }
    event = clawt_trigger_event_new(
        (ClawtTriggerProvider)json_object_get_int_member(object, "provider"),
        json_object_get_string_member(object, "name"),
        json_object_get_string_member(object, "delivery_id"));
#define RESTORE_FIELD(field) \
    clawt_trigger_event_set_##field(event, json_object_get_string_member(object, #field))
    RESTORE_FIELD(repo);
    RESTORE_FIELD(ref);
    RESTORE_FIELD(actor);
    RESTORE_FIELD(title);
    RESTORE_FIELD(url);
    RESTORE_FIELD(number);
    RESTORE_FIELD(payload);
#undef RESTORE_FIELD
    /*
     * Optional, unlike the fields above: snapshots written before it
     * existed have no `kind`, and refusing them would make every
     * delivery recorded before an upgrade unreplayable for the sake of a
     * field none of their providers ever filled.
     */
    {
        JsonNode *kind = json_object_get_member(object, "kind");

        if (kind != NULL && JSON_NODE_HOLDS_VALUE(kind) &&
            json_node_get_value_type(kind) == G_TYPE_STRING)
            clawt_trigger_event_set_kind(event, json_node_get_string(kind));
    }
    return event;
}

gboolean
clawt_trigger_store_claim_replay(ClawtTriggerStore *self, const gchar *trigger_id,
                                const gchar *key, GError **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    /* Reserve before creating any task. A crash leaves an uncertain
     * reservation, never permission to execute the side effect twice. */
    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO deliveries(trigger_id, delivery_id, outcome, detail, finished, created_at)"
            " VALUES (?, ?, ?, 'replay reserved; completion not recorded', 1, ?)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "reserving replay");
        return FALSE;
    }
    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, CLAWT_DELIVERY_FAILED);
    sqlite3_bind_int64(stmt, 4, g_get_real_time() / G_USEC_PER_SEC);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
    if (!ok)
        set_sqlite_error(error, self->db, "reserving replay (already reserved or store unavailable)");
    sqlite3_finalize(stmt);
    return ok;
}

static gboolean finish_reservation(ClawtTriggerStore *self,
                                   const gchar *trigger_id, const gchar *key,
                                   const gchar *task_id,
                                   ClawtDeliveryOutcome outcome,
                                   gboolean finished, const gchar *detail,
                                   GError **error);

gboolean
clawt_trigger_store_finish_replay(ClawtTriggerStore *self, const gchar *trigger_id,
                                 const gchar *key, const gchar *task_id,
                                 const gchar *detail, GError **error)
{
    return finish_reservation(self, trigger_id, key, task_id,
                              task_id != NULL ? CLAWT_DELIVERY_RAN
                                              : CLAWT_DELIVERY_FAILED,
                              task_id == NULL, detail, error);
}

gboolean
clawt_trigger_store_finish_post(
	ClawtTriggerStore  *self,
	const gchar        *trigger_id,
	const gchar        *key,
	const gchar        *detail,
	GError            **error
){
	/* Finished at once: a post holds no slot, so nothing will settle it. */
	return finish_reservation(self, trigger_id, key, NULL,
	                          CLAWT_DELIVERY_POSTED, TRUE, detail, error);
}

static gboolean
finish_reservation(ClawtTriggerStore    *self,
                   const gchar          *trigger_id,
                   const gchar          *key,
                   const gchar          *task_id,
                   ClawtDeliveryOutcome  outcome,
                   gboolean              finished,
                   const gchar          *detail,
                   GError              **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    /* The reservation remains even on delivery failure; an operator can
     * inspect the recorded result without an automatic retry duplicating work. */
    if (sqlite3_prepare_v2(self->db,
            "UPDATE deliveries SET task_id = ?, detail = ?, outcome = ?, finished = ?"
            " WHERE trigger_id = ? AND delivery_id = ?", -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "finishing replay");
        return FALSE;
    }
    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, detail, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, (gint)outcome);
    sqlite3_bind_int(stmt, 4, finished ? 1 : 0);
    sqlite3_bind_text(stmt, 5, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, key, -1, SQLITE_TRANSIENT);
    ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(self->db) == 1;
    if (!ok)
        set_sqlite_error(error, self->db, "finishing replay");
    sqlite3_finalize(stmt);
    return ok;
}

static void
clawt_trigger_store_dispose(GObject *object)
{
    ClawtTriggerStore *self = CLAWT_TRIGGER_STORE(object);

    /*
     * _v2, not the plain form: sqlite3_close() refuses with SQLITE_BUSY
     * while anything is outstanding and leaves the whole connection --
     * page cache included -- allocated.
     */
    if (self->db != NULL) {
        sqlite3_close_v2(self->db);
        self->db = NULL;
    }

    g_clear_pointer(&self->path, g_free);

    G_OBJECT_CLASS(clawt_trigger_store_parent_class)->dispose(object);
}

static void
clawt_trigger_store_class_init(ClawtTriggerStoreClass *klass)
{
    G_OBJECT_CLASS(klass)->dispose = clawt_trigger_store_dispose;
}

static void
clawt_trigger_store_init(ClawtTriggerStore *self)
{
    (void)self;
}

/*
 * Reservations a previous daemon made and never recorded an outcome for.
 *
 * A fan-out reserves every recipient's row (finished 0, no task) before
 * it starts anything, and records each outcome after.  A daemon that
 * died in between left rows that held max_pending slots until the
 * seven-day prune, while the startup cleanup -- which matches on task --
 * could not see them (VENTURE #780).  Nothing can be running for them
 * now, since the store opens before any delivery is taken.
 *
 * A batch none of whose rows got a task never started anything, so it
 * is the rule for interrupted work -- rerun once if nothing outward is
 * known of it: settled as not run, with its delivery ids released, so
 * the sender's retry is taken and runs once.  A batch where any row got
 * a task did start something, so its ids stay and the retry is still a
 * duplicate; its task-less rows only give their slots back.
 */
static const gchar *const SETTLE_SQL[] = {
    /* Nothing in the batch started: not run, and the ids let go. */
    "UPDATE deliveries SET finished = 1, delivery_id = NULL, detail ="
    " 'reserved, and the daemon stopped before any run started; the"
    " delivery was let go so the sender''s retry runs'"
    " WHERE finished = 0 AND (task_id IS NULL OR task_id = '')"
    " AND NOT EXISTS (SELECT 1 FROM deliveries AS other"
    "   WHERE other.trigger_id = deliveries.trigger_id"
    "     AND COALESCE(other.parent_key, other.delivery_id) ="
    "         COALESCE(deliveries.parent_key, deliveries.delivery_id)"
    "     AND other.task_id IS NOT NULL AND other.task_id <> '')",
    /* Part of the batch started: the slots back, the ids kept. */
    "UPDATE deliveries SET finished = 1, detail ="
    " 'reserved, and the daemon stopped before it recorded this"
    " recipient''s run; another in the batch started, so the delivery"
    " is kept'"
    " WHERE finished = 0 AND (task_id IS NULL OR task_id = '')",
};

static void
settle_reservations(ClawtTriggerStore *self)
{
    gint changed = 0;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(SETTLE_SQL); i++) {
        gchar *message = NULL;

        if (sqlite3_exec(self->db, SETTLE_SQL[i], NULL, NULL,
                         &message) != SQLITE_OK) {
            g_warning("triggers: interrupted reservations could not be "
                      "settled: %s", message != NULL ? message : "unknown");
            sqlite3_free(message);
            return;
        }

        changed += sqlite3_changes(self->db);
    }

    if (changed > 0)
        g_message("triggers: settled %d reservation%s a stopped daemon "
                  "left without an outcome", changed,
                  changed == 1 ? "" : "s");
}

ClawtTriggerStore *
clawt_trigger_store_new(const gchar *path, GError **error)
{
    ClawtTriggerStore *self;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(path != NULL, NULL);

    dir = g_path_get_dirname(path);

    if (!clawt_ensure_dir(dir, 0700, error))
        return NULL;

    self = g_object_new(CLAWT_TYPE_TRIGGER_STORE, NULL);
    self->path = g_strdup(path);

    if (sqlite3_open(self->path, &self->db) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "opening the trigger database");

        /*
         * sqlite3_open leaves a usable handle even when it fails -- that
         * is how sqlite3_errmsg() works on it -- so the object is
         * dropped rather than reused, and dispose closes it properly.
         */
        g_object_unref(self);
        return NULL;
    }

    sqlite3_busy_timeout(self->db, BUSY_TIMEOUT_MS);

    if (!apply_schema(self->db, error)) {
        g_object_unref(self);
        return NULL;
    }

    /* Deliveries name repositories and people; nobody else reads them. */
    g_chmod(self->path, 0600);

    settle_reservations(self);

    return self;
}

/* ── Endpoints ───────────────────────────────────────────────────── */

gchar *
clawt_trigger_store_endpoint_for(ClawtTriggerStore  *self,
                                 const gchar        *trigger_id,
                                 gboolean            create,
                                 GError            **error)
{
    sqlite3_stmt *stmt = NULL;
    gchar *endpoint = NULL;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), NULL);
    g_return_val_if_fail(trigger_id != NULL, NULL);

    if (sqlite3_prepare_v2(self->db,
                           "SELECT endpoint FROM endpoints"
                           " WHERE trigger_id = ?",
                           -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);

        if (sqlite3_step(stmt) == SQLITE_ROW)
            endpoint = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));

        sqlite3_finalize(stmt);
    }

    if (endpoint != NULL || !create)
        return endpoint;

    endpoint = clawt_trigger_endpoint_new(error);

    if (endpoint == NULL)
        return NULL;

    stmt = NULL;

    if (sqlite3_prepare_v2(self->db,
                           "INSERT INTO endpoints"
                           " (trigger_id, endpoint, verified, created_at)"
                           " VALUES (?, ?, 0, ?)",
                           -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "recording the endpoint");
        g_free(endpoint);
        return NULL;
    }

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, endpoint, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, g_get_real_time() / G_USEC_PER_SEC);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "recording the endpoint");
        sqlite3_finalize(stmt);
        g_free(endpoint);
        return NULL;
    }

    sqlite3_finalize(stmt);

    return endpoint;
}

gchar *
clawt_trigger_store_trigger_for_endpoint(ClawtTriggerStore *self,
                                         const gchar       *endpoint)
{
    sqlite3_stmt *stmt = NULL;
    gchar *trigger_id = NULL;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), NULL);

    if (endpoint == NULL || *endpoint == '\0')
        return NULL;

    if (sqlite3_prepare_v2(self->db,
                           "SELECT trigger_id FROM endpoints"
                           " WHERE endpoint = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_text(stmt, 1, endpoint, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        trigger_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));

    sqlite3_finalize(stmt);

    return trigger_id;
}

gchar *
clawt_trigger_store_rotate_endpoint(ClawtTriggerStore  *self,
                                    const gchar        *trigger_id,
                                    GError            **error)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *endpoint = NULL;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), NULL);
    g_return_val_if_fail(trigger_id != NULL, NULL);

    endpoint = clawt_trigger_endpoint_new(error);

    if (endpoint == NULL)
        return NULL;

    /*
     * Replace rather than update, so a trigger with no row yet gets one.
     * Verification goes back to pending: the address changed, so the
     * next delivery is from a registration nobody has seen work.
     */
    if (sqlite3_prepare_v2(self->db,
                           "INSERT OR REPLACE INTO endpoints"
                           " (trigger_id, endpoint, verified, capture,"
                           "  created_at)"
                           " VALUES (?, ?, 0, NULL, ?)",
                           -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "rotating the endpoint");
        return NULL;
    }

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, endpoint, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, g_get_real_time() / G_USEC_PER_SEC);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "rotating the endpoint");
        sqlite3_finalize(stmt);
        return NULL;
    }

    sqlite3_finalize(stmt);

    return g_steal_pointer(&endpoint);
}

/* ── The handshake ───────────────────────────────────────────────── */

gboolean
clawt_trigger_store_is_pending_verification(ClawtTriggerStore *self,
                                            const gchar       *trigger_id)
{
    sqlite3_stmt *stmt = NULL;
    gboolean pending = TRUE;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), FALSE);
    g_return_val_if_fail(trigger_id != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db,
                           "SELECT verified FROM endpoints"
                           " WHERE trigger_id = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return TRUE;

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        pending = sqlite3_column_int(stmt, 0) == 0;

    sqlite3_finalize(stmt);

    return pending;
}

gboolean
clawt_trigger_store_capture(ClawtTriggerStore  *self,
                            const gchar        *trigger_id,
                            ClawtTriggerEvent  *event,
                            GError            **error)
{
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), FALSE);
    g_return_val_if_fail(trigger_id != NULL, FALSE);
    g_return_val_if_fail(event != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db,
                           "UPDATE endpoints SET verified = 1, capture = ?"
                           " WHERE trigger_id = ?",
                           -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "capturing the first delivery");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, clawt_trigger_event_get_payload(event), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, trigger_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "capturing the first delivery");
        sqlite3_finalize(stmt);
        return FALSE;
    }

    sqlite3_finalize(stmt);

    return TRUE;
}

gchar *
clawt_trigger_store_get_capture(ClawtTriggerStore *self,
                                const gchar       *trigger_id)
{
    sqlite3_stmt *stmt = NULL;
    gchar *capture = NULL;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), NULL);
    g_return_val_if_fail(trigger_id != NULL, NULL);

    if (sqlite3_prepare_v2(self->db,
                           "SELECT capture FROM endpoints"
                           " WHERE trigger_id = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        capture = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));

    sqlite3_finalize(stmt);

    return capture;
}

void
clawt_trigger_store_reset_verification(ClawtTriggerStore *self,
                                       const gchar       *trigger_id)
{
    sqlite3_stmt *stmt = NULL;

    g_return_if_fail(CLAWT_IS_TRIGGER_STORE(self));
    g_return_if_fail(trigger_id != NULL);

    if (sqlite3_prepare_v2(self->db,
                           "UPDATE endpoints SET verified = 0,"
                           " capture = NULL WHERE trigger_id = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return;

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

gboolean
clawt_trigger_store_restore_endpoint(ClawtTriggerStore *self,
                                     const gchar       *trigger_id,
                                     const gchar       *endpoint,
                                     gboolean           verified,
                                     const gchar       *capture)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), FALSE);
    g_return_val_if_fail(trigger_id != NULL, FALSE);
    g_return_val_if_fail(endpoint != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db,
                           "INSERT OR REPLACE INTO endpoints"
                           " (trigger_id, endpoint, verified, capture,"
                           "  created_at)"
                           " VALUES (?, ?, ?, ?, ?)",
                           -1, &stmt, NULL) != SQLITE_OK) {
        g_warning("trigger %s: its endpoint was not put back: %s", trigger_id,
                  sqlite3_errmsg(self->db));
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, endpoint, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, verified ? 1 : 0);
    sqlite3_bind_text(stmt, 4, capture, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, g_get_real_time() / G_USEC_PER_SEC);
    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        g_warning("trigger %s: its endpoint was not put back: %s", trigger_id,
                  sqlite3_errmsg(self->db));

    sqlite3_finalize(stmt);

    return ok;
}

void
clawt_trigger_store_forget_endpoint(ClawtTriggerStore *self,
                                    const gchar       *trigger_id)
{
    sqlite3_stmt *stmt = NULL;

    g_return_if_fail(CLAWT_IS_TRIGGER_STORE(self));
    g_return_if_fail(trigger_id != NULL);

    if (sqlite3_prepare_v2(self->db,
                           "DELETE FROM endpoints WHERE trigger_id = ?",
                           -1, &stmt, NULL) != SQLITE_OK) {
        g_warning("trigger %s: its endpoint was not forgotten: %s", trigger_id,
                  sqlite3_errmsg(self->db));
        return;
    }

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE)
        g_warning("trigger %s: its endpoint was not forgotten: %s", trigger_id,
                  sqlite3_errmsg(self->db));

    sqlite3_finalize(stmt);
}

/* ── Deliveries ──────────────────────────────────────────────────── */

gboolean
clawt_trigger_store_seen_delivery(ClawtTriggerStore *self,
                                  const gchar       *trigger_id,
                                  const gchar       *delivery_id)
{
    sqlite3_stmt *stmt = NULL;
    gboolean seen = FALSE;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), FALSE);
    g_return_val_if_fail(trigger_id != NULL, FALSE);

    /*
     * No id is not a duplicate.  A sender that names no delivery has
     * told us nothing about whether this is a retry, and reading "we
     * cannot tell" as "already done" would silently drop real work --
     * which for a generic caller is every delivery after the first.
     */
    if (delivery_id == NULL || *delivery_id == '\0')
        return FALSE;

    if (sqlite3_prepare_v2(self->db,
                           "SELECT 1 FROM deliveries"
                           " WHERE trigger_id = ? AND delivery_id = ?"
                           " LIMIT 1",
                           -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, delivery_id, -1, SQLITE_TRANSIENT);

    seen = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);

    return seen;
}

/* Refusal receipts for @trigger_id written in the last minute. */
static guint
recent_refusals(ClawtTriggerStore *self, const gchar *trigger_id)
{
    sqlite3_stmt *stmt = NULL;
    guint count = 0;

    if (sqlite3_prepare_v2(self->db,
                           "SELECT COUNT(*) FROM deliveries"
                           " WHERE trigger_id = ? AND created_at >= ?"
                           " AND outcome = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, (g_get_real_time() / G_USEC_PER_SEC) - 60);
    sqlite3_bind_int(stmt, 3, CLAWT_DELIVERY_REFUSED);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = (guint)sqlite3_column_int(stmt, 0);

    sqlite3_finalize(stmt);

    return count;
}

static void record_receipt(ClawtTriggerStore *self, const gchar *trigger_id,
                           ClawtTriggerEvent *event,
                           ClawtDeliveryOutcome outcome, const gchar *detail,
                           const gchar *task_id, gboolean keyed);

void
clawt_trigger_store_record(ClawtTriggerStore    *self,
                           const gchar          *trigger_id,
                           ClawtTriggerEvent    *event,
                           ClawtDeliveryOutcome  outcome,
                           const gchar          *detail,
                           const gchar          *task_id)
{
    g_return_if_fail(CLAWT_IS_TRIGGER_STORE(self));
    g_return_if_fail(trigger_id != NULL);

    record_receipt(self, trigger_id, event, outcome, detail, task_id, TRUE);
}

void
clawt_trigger_store_record_unkeyed(ClawtTriggerStore    *self,
                                   const gchar          *trigger_id,
                                   ClawtTriggerEvent    *event,
                                   ClawtDeliveryOutcome  outcome,
                                   const gchar          *detail)
{
	const gchar *delivery_id;
	g_autofree gchar *said = NULL;

	g_return_if_fail(CLAWT_IS_TRIGGER_STORE(self));
	g_return_if_fail(trigger_id != NULL);

	delivery_id = (event != NULL)
		? clawt_trigger_event_get_delivery_id(event) : NULL;

	if (delivery_id != NULL && *delivery_id != '\0')
		said = g_strdup_printf("%s (delivery %s)",
		                       detail != NULL ? detail : "", delivery_id);

	record_receipt(self, trigger_id, event, outcome,
	               said != NULL ? said : detail, NULL, FALSE);
}

static void
record_receipt(ClawtTriggerStore    *self,
               const gchar          *trigger_id,
               ClawtTriggerEvent    *event,
               ClawtDeliveryOutcome  outcome,
               const gchar          *detail,
               const gchar          *task_id,
               gboolean              keyed)
{
    sqlite3_stmt *stmt = NULL;
    g_autofree gchar *snapshot = NULL;

    if (event != NULL && outcome != CLAWT_DELIVERY_REFUSED)
        snapshot = event_snapshot(event);

    /*
     * Refusals are kept to a minute's rate limit's worth.  They are no
     * longer counted against the limit, so nothing else bounds them, and
     * a flood of bad requests grew the table until the next start pruned
     * it (VENTURE #784).  Past that many in a minute another row says
     * nothing a reader of the receipts needs.
     */
    if (outcome == CLAWT_DELIVERY_REFUSED &&
        recent_refusals(self, trigger_id) >= CLAWT_TRIGGER_REFUSALS_KEPT)
        return;

    /*
     * OR IGNORE, so a receipt that collides with the partial unique
     * index is dropped rather than failing the request.  The collision
     * *is* the duplicate check having already answered; writing a second
     * row for the same delivery would make a retry look like two.
     */
    if (sqlite3_prepare_v2(self->db,
                           "INSERT OR IGNORE INTO deliveries"
                           " (trigger_id, delivery_id, event_name, repo,"
                           "  branch, actor, outcome, detail, task_id,"
                           "  finished, created_at, event_json)"
                           " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                           -1, &stmt, NULL) != SQLITE_OK) {
        g_warning("triggers: a receipt for '%s' could not be written: %s",
                  trigger_id, sqlite3_errmsg(self->db));
        return;
    }

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2,
                      (event != NULL && keyed)
                          ? clawt_trigger_event_get_delivery_id(event)
                          : NULL,
                      -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3,
                      event != NULL ? clawt_trigger_event_get_name(event)
                                    : NULL,
                      -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4,
                      event != NULL ? clawt_trigger_event_get_repo(event)
                                    : NULL,
                      -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5,
                      event != NULL ? clawt_trigger_event_get_branch(event)
                                    : NULL,
                      -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6,
                      event != NULL ? clawt_trigger_event_get_actor(event)
                                    : NULL,
                      -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 7, (gint)outcome);
    sqlite3_bind_text(stmt, 8, detail, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, task_id, -1, SQLITE_TRANSIENT);
    /*
     * Only a delivery that started a run has anything to finish.  A
     * receipt that never ran counting as unfinished would fill the
     * pending cap with deliveries the trigger deliberately ignored.
     */
    sqlite3_bind_int(stmt, 10, outcome == CLAWT_DELIVERY_RAN ? 0 : 1);
    sqlite3_bind_int64(stmt, 11, g_get_real_time() / G_USEC_PER_SEC);
    sqlite3_bind_text(stmt, 12, snapshot, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE)
        g_warning("triggers: a receipt for '%s' could not be written: %s",
                  trigger_id, sqlite3_errmsg(self->db));

    sqlite3_finalize(stmt);
}

static void
put(GHashTable *row, const gchar *key, const gchar *value)
{
    if (value != NULL)
        g_hash_table_insert(row, g_strdup(key), g_strdup(value));
}

GPtrArray *
clawt_trigger_store_list_deliveries(ClawtTriggerStore *self,
                                    const gchar       *trigger_id,
                                    guint              limit)
{
    GPtrArray *out;
    sqlite3_stmt *stmt = NULL;
    const gchar *sql;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), NULL);

    out = g_ptr_array_new_with_free_func((GDestroyNotify)g_hash_table_unref);

    sql = (trigger_id != NULL)
        ? "SELECT trigger_id, delivery_id, event_name, repo, branch, actor,"
          " outcome, detail, task_id, created_at, id, agent_id, parent_key FROM deliveries"
          " WHERE trigger_id = ? ORDER BY created_at DESC, id DESC LIMIT ?"
        : "SELECT trigger_id, delivery_id, event_name, repo, branch, actor,"
          " outcome, detail, task_id, created_at, id, agent_id, parent_key FROM deliveries"
          " ORDER BY created_at DESC, id DESC LIMIT ?";

    if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return out;

    if (trigger_id != NULL) {
        sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, (gint)limit);
    } else {
        sqlite3_bind_int(stmt, 1, (gint)limit);
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        GHashTable *row = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, g_free);

        put(row, "trigger", (const gchar *)sqlite3_column_text(stmt, 0));
        put(row, "delivery", (const gchar *)sqlite3_column_text(stmt, 1));
        put(row, "event", (const gchar *)sqlite3_column_text(stmt, 2));
        put(row, "repo", (const gchar *)sqlite3_column_text(stmt, 3));
        put(row, "branch", (const gchar *)sqlite3_column_text(stmt, 4));
        put(row, "actor", (const gchar *)sqlite3_column_text(stmt, 5));
        put(row, "outcome",
            clawt_enum_to_nick(CLAWT_TYPE_DELIVERY_OUTCOME,
                               sqlite3_column_int(stmt, 6)));
        put(row, "detail", (const gchar *)sqlite3_column_text(stmt, 7));
        put(row, "task", (const gchar *)sqlite3_column_text(stmt, 8));
        put(row, "receipt", (const gchar *)sqlite3_column_text(stmt, 10));
        put(row, "agent", (const gchar *)sqlite3_column_text(stmt, 11));
        put(row, "parent", (const gchar *)sqlite3_column_text(stmt, 12));

        {
            g_autofree gchar *at =
                g_strdup_printf("%" G_GINT64_FORMAT,
                                (gint64)sqlite3_column_int64(stmt, 9));

            put(row, "at", at);
        }

        g_ptr_array_add(out, row);
    }

    sqlite3_finalize(stmt);

    return out;
}

guint
clawt_trigger_store_count_unfinished(ClawtTriggerStore *self,
                                     const gchar       *trigger_id)
{
    sqlite3_stmt *stmt = NULL;
    guint count = 0;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), 0);
    g_return_val_if_fail(trigger_id != NULL, 0);

    if (sqlite3_prepare_v2(self->db,
                           "SELECT COUNT(*) FROM deliveries"
                           " WHERE trigger_id = ? AND finished = 0",
                           -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = (guint)sqlite3_column_int(stmt, 0);

    sqlite3_finalize(stmt);

    return count;
}

void
clawt_trigger_store_finish(ClawtTriggerStore *self, const gchar *task_id)
{
    sqlite3_stmt *stmt = NULL;

    g_return_if_fail(CLAWT_IS_TRIGGER_STORE(self));

    if (task_id == NULL || *task_id == '\0')
        return;

    if (sqlite3_prepare_v2(self->db,
                           "UPDATE deliveries SET finished = 1"
                           " WHERE task_id = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return;

    sqlite3_bind_text(stmt, 1, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

GPtrArray *
clawt_trigger_store_list_unfinished_tasks(ClawtTriggerStore *self)
{
    sqlite3_stmt *stmt = NULL;
    GPtrArray *out;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), NULL);

    out = g_ptr_array_new_with_free_func(g_free);

    if (sqlite3_prepare_v2(self->db,
                           "SELECT DISTINCT task_id FROM deliveries"
                           " WHERE finished = 0 AND task_id IS NOT NULL"
                           " AND task_id <> ''",
                           -1, &stmt, NULL) != SQLITE_OK)
        return out;

    while (sqlite3_step(stmt) == SQLITE_ROW)
        g_ptr_array_add(out,
                        g_strdup((const gchar *)sqlite3_column_text(stmt, 0)));

    sqlite3_finalize(stmt);

    return out;
}

guint
clawt_trigger_store_recent_count(ClawtTriggerStore *self,
                                 const gchar       *trigger_id,
                                 gint64             within_seconds)
{
    sqlite3_stmt *stmt = NULL;
    guint count = 0;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), 0);
    g_return_val_if_fail(trigger_id != NULL, 0);

    /*
     * What was taken in, not what knocked.  A refusal -- a request that
     * did not authenticate, or one already told to slow down -- is not a
     * delivery: counting them let anybody who knows the URL hold the
     * trigger at 429 for its real sender with sixty bad requests a minute
     * (VENTURE #784), and let a sender's own retries keep the window full.
     */
    if (sqlite3_prepare_v2(self->db,
                           "SELECT COUNT(*) FROM deliveries"
                           " WHERE trigger_id = ? AND created_at >= ? AND parent_key IS NULL"
                           " AND outcome <> ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2,
                       (g_get_real_time() / G_USEC_PER_SEC) - within_seconds);
    sqlite3_bind_int(stmt, 3, CLAWT_DELIVERY_REFUSED);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = (guint)sqlite3_column_int(stmt, 0);

    sqlite3_finalize(stmt);

    return count;
}

void
clawt_trigger_store_prune(ClawtTriggerStore *self, gint64 retain_seconds)
{
    sqlite3_stmt *stmt = NULL;

    g_return_if_fail(CLAWT_IS_TRIGGER_STORE(self));

    if (retain_seconds <= 0)
        return;

    if (sqlite3_prepare_v2(self->db,
                           "DELETE FROM deliveries WHERE created_at < ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return;

    sqlite3_bind_int64(stmt, 1,
                       (g_get_real_time() / G_USEC_PER_SEC) - retain_seconds);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

/* BEGIN IMMEDIATE serializes both capacity checks and reservations with other
 * store connections. No task is created until every row commits successfully. */
gchar **
clawt_trigger_store_claim_batch(ClawtTriggerStore *self,
	const gchar *trigger_id, ClawtTriggerEvent *event, const gchar *key,
	const gchar * const *recipients, guint limit, GError **error)
{
	g_auto(GStrv) keys = NULL;
	g_autofree gchar *nonce = g_uuid_string_random();
	g_autofree gchar *snapshot = NULL;
	g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
	sqlite3_stmt *stmt = NULL;
	guint count = 0, i;
	gboolean ok = FALSE;

	while (recipients != NULL && recipients[count] != NULL) {
		if (*recipients[count] == '\0' || g_hash_table_contains(seen, recipients[count])) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
				"recipient ids must be nonempty and unique");
			return NULL;
		}
		g_hash_table_add(seen, (gpointer)recipients[count]);
		count++;
	}
	if (count == 0 || count > limit) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
			"recipient batch must contain 1 to %u unique agents", limit);
		return NULL;
	}
	keys = g_new0(gchar *, count + 1);
	keys[0] = key != NULL && *key != '\0' ? g_strdup(key) : g_strdup_printf("batch:%s", nonce);
	for (i = 1; i < count; i++)
		keys[i] = g_strdup_printf("recipient:%s:%u", nonce, i);
	if (sqlite3_exec(self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "beginning fan-out reservation");
		return NULL;
	}
	if (sqlite3_prepare_v2(self->db,
		"SELECT COUNT(*) FROM deliveries WHERE trigger_id = ? AND finished = 0",
		-1, &stmt, NULL) != SQLITE_OK)
		goto done;
	sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
	if (sqlite3_step(stmt) != SQLITE_ROW)
		goto done;
	if ((guint64)sqlite3_column_int64(stmt, 0) + count > limit) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
			"recipient batch does not fit the %u unfinished-run slots", limit);
		goto done;
	}
	sqlite3_finalize(stmt);
	stmt = NULL;
	snapshot = event_snapshot(event);
	if (sqlite3_prepare_v2(self->db,
		"INSERT INTO deliveries(trigger_id, delivery_id, agent_id, parent_key,"
		" event_json, event_name, repo, branch, actor, outcome, detail, finished, created_at)"
		" VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'reserved; outcome not yet recorded', 0, ?)",
		-1, &stmt, NULL) != SQLITE_OK)
		goto done;
	for (i = 0; i < count; i++) {
		sqlite3_reset(stmt);
		sqlite3_clear_bindings(stmt);
		sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 2, keys[i], -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 3, recipients[i], -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 4, i > 0 ? keys[0] : NULL, -1, SQLITE_TRANSIENT);
        /* A child or replay result must not masquerade as a new source
         * event. ID-less webhook and synthetic source events remain inspectable. */
        sqlite3_bind_text(stmt, 5, i == 0 && (key == NULL ||
            g_strcmp0(key, clawt_trigger_event_get_delivery_id(event)) == 0) ? snapshot : NULL,
			-1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 6, clawt_trigger_event_get_name(event), -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 7, clawt_trigger_event_get_repo(event), -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 8, clawt_trigger_event_get_branch(event), -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 9, clawt_trigger_event_get_actor(event), -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(stmt, 10, CLAWT_DELIVERY_FAILED);
		sqlite3_bind_int64(stmt, 11, g_get_real_time() / G_USEC_PER_SEC);
		if (sqlite3_step(stmt) != SQLITE_DONE)
			goto done;
	}
	ok = sqlite3_exec(self->db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK;
 done:
	if (!ok) {
		if (error == NULL || *error == NULL)
			set_sqlite_error(error, self->db, "reserving fan-out (duplicate key or store unavailable)");
		sqlite3_exec(self->db, "ROLLBACK", NULL, NULL, NULL);
	}
	if (stmt != NULL)
		sqlite3_finalize(stmt);
	return ok ? g_steal_pointer(&keys) : NULL;
}

gchar *
clawt_trigger_store_get_cursor(ClawtTriggerStore *self,
                               const gchar       *trigger_id)
{
    sqlite3_stmt *stmt = NULL;
    gchar *cursor = NULL;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), NULL);
    g_return_val_if_fail(trigger_id != NULL, NULL);

    if (sqlite3_prepare_v2(self->db,
                           "SELECT cursor FROM cursors WHERE trigger_id = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        cursor = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));

    sqlite3_finalize(stmt);

    return cursor;
}

gboolean
clawt_trigger_store_set_cursor(ClawtTriggerStore  *self,
                               const gchar        *trigger_id,
                               const gchar        *cursor,
                               GError            **error)
{
    sqlite3_stmt *stmt = NULL;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_TRIGGER_STORE(self), FALSE);
    g_return_val_if_fail(trigger_id != NULL, FALSE);
    g_return_val_if_fail(cursor != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db,
                           "INSERT INTO cursors(trigger_id, cursor, updated_at)"
                           " VALUES (?, ?, ?) ON CONFLICT(trigger_id) DO"
                           " UPDATE SET cursor = excluded.cursor,"
                           " updated_at = excluded.updated_at",
                           -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "saving a feed cursor");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, trigger_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, cursor, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, g_get_real_time() / G_USEC_PER_SEC);

    ok = sqlite3_step(stmt) == SQLITE_DONE;

    if (!ok)
        set_sqlite_error(error, self->db, "saving a feed cursor");

    sqlite3_finalize(stmt);

    return ok;
}
