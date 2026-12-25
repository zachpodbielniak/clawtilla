/*
 * clawt-inbox-store.c - What arrived in agents' inboxes, and when to wake
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "inbox/clawt-inbox-store.h"

#include <glib/gstdio.h>
#include <sqlite3.h>

/*
 * WAL and a busy timeout because the tick writes while a client lists.
 * Timestamps are microseconds, like every other in the tree.
 */
static const gchar SCHEMA_SQL[] =
	"PRAGMA journal_mode=WAL;"
	"PRAGMA synchronous=NORMAL;"
	"CREATE TABLE IF NOT EXISTS arrivals ("
	"  agent_id     TEXT NOT NULL,"
	"  label        TEXT NOT NULL,"
	"  message_id   TEXT NOT NULL,"
	"  from_address TEXT,"
	"  subject      TEXT,"
	"  received_at  INTEGER NOT NULL DEFAULT 0,"
	"  state        INTEGER NOT NULL,"
	"  wake_at      INTEGER NOT NULL DEFAULT 0,"
	"  attempts     INTEGER NOT NULL DEFAULT 0,"
	"  created_at   INTEGER NOT NULL,"
	"  updated_at   INTEGER NOT NULL,"
	"  PRIMARY KEY (agent_id, label, message_id)"
	");"
	"CREATE INDEX IF NOT EXISTS arrivals_by_wake ON arrivals(state, wake_at);"
	"CREATE INDEX IF NOT EXISTS arrivals_by_time"
	"  ON arrivals(agent_id, label, received_at);"
	"CREATE TABLE IF NOT EXISTS cursors ("
	"  agent_id   TEXT NOT NULL,"
	"  label      TEXT NOT NULL,"
	"  cursor     TEXT NOT NULL,"
	"  updated_at INTEGER NOT NULL,"
	"  PRIMARY KEY (agent_id, label)"
	");"
	"CREATE TABLE IF NOT EXISTS wakes ("
	"  agent_id TEXT NOT NULL,"
	"  label    TEXT NOT NULL,"
	"  at       INTEGER NOT NULL"
	");"
	"CREATE INDEX IF NOT EXISTS wakes_by_inbox ON wakes(agent_id, label, at);"
	/* which mailbox the rows above are about, since a label can be reused */
	"CREATE TABLE IF NOT EXISTS sources ("
	"  agent_id TEXT NOT NULL,"
	"  label    TEXT NOT NULL,"
	"  source   TEXT NOT NULL,"
	"  PRIMARY KEY (agent_id, label)"
	");";

#define BUSY_TIMEOUT_MS (5000)

struct _ClawtInboxStore {
	GObject  parent_instance;
	sqlite3 *db;
	gchar   *path;
	guint    fail_records;  /* tests: refuse this many records */
};

G_DEFINE_FINAL_TYPE(ClawtInboxStore, clawt_inbox_store, G_TYPE_OBJECT)

void
clawt_inbox_due_free(
	ClawtInboxDue *due
){
	if (due == NULL)
		return;

	g_free(due->agent_id);
	g_free(due->label);
	g_free(due->message_id);
	g_free(due);
}

static void
set_sqlite_error(
	GError      **error,
	sqlite3      *db,
	const gchar  *what
){
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "%s: %s", what,
	            db != NULL ? sqlite3_errmsg(db) : "no database");
}

static void
clawt_inbox_store_dispose(
	GObject *object
){
	ClawtInboxStore *self = CLAWT_INBOX_STORE(object);

	/* _v2: the plain form refuses with SQLITE_BUSY and leaks the handle. */
	if (self->db != NULL) {
		sqlite3_close_v2(self->db);
		self->db = NULL;
	}
	g_clear_pointer(&self->path, g_free);

	G_OBJECT_CLASS(clawt_inbox_store_parent_class)->dispose(object);
}

static void
clawt_inbox_store_class_init(
	ClawtInboxStoreClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = clawt_inbox_store_dispose;
}

static void
clawt_inbox_store_init(
	ClawtInboxStore *self
){
	(void)self;
}

ClawtInboxStore *
clawt_inbox_store_new(
	const gchar  *path,
	GError      **error
){
	ClawtInboxStore *self;
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(path != NULL, NULL);

	dir = g_path_get_dirname(path);
	if (!clawt_ensure_dir(dir, 0700, error))
		return NULL;

	self = g_object_new(CLAWT_TYPE_INBOX_STORE, NULL);
	self->path = g_strdup(path);

	/*
	 * sqlite3_open() leaves a usable handle even when it fails, so the
	 * object is dropped and dispose closes it, rather than reopened into
	 * the same pointer.
	 */
	if (sqlite3_open(self->path, &self->db) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "opening the inbox database");
		g_object_unref(self);
		return NULL;
	}

	sqlite3_busy_timeout(self->db, BUSY_TIMEOUT_MS);

	if (sqlite3_exec(self->db, SCHEMA_SQL, NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "creating the inbox schema");
		g_object_unref(self);
		return NULL;
	}

	/* who wrote to whom, and when: nobody else reads it */
	g_chmod(self->path, 0600);

	return self;
}

static void
bind_text(
	sqlite3_stmt *stmt,
	gint          column,
	const gchar  *value
){
	if (value == NULL)
		sqlite3_bind_null(stmt, column);
	else
		sqlite3_bind_text(stmt, column, value, -1, SQLITE_TRANSIENT);
}

/*
 * Prepares @sql and binds the account's three-part key to the first
 * three parameters, the shape most statements here share.
 */
static sqlite3_stmt *
prepare_keyed(
	ClawtInboxStore *self,
	const gchar     *sql,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *message_id
){
	sqlite3_stmt *stmt = NULL;

	if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK)
		return NULL;

	bind_text(stmt, 1, agent_id);
	bind_text(stmt, 2, label);
	if (message_id != NULL)
		bind_text(stmt, 3, message_id);

	return stmt;
}

gboolean
clawt_inbox_store_record(
	ClawtInboxStore    *self,
	const gchar        *agent_id,
	const gchar        *label,
	ClawtInboxMessage  *message,
	ClawtInboxState     state,
	gint64              wake_at,
	gboolean           *inserted,
	GError            **error
){
	sqlite3_stmt *stmt;
	gint64 now = g_get_real_time();
	gint rc;

	if (inserted != NULL)
		*inserted = FALSE;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);
	g_return_val_if_fail(agent_id != NULL && label != NULL, FALSE);
	g_return_val_if_fail(message != NULL, FALSE);

	if (self->fail_records > 0) {
		self->fail_records--;
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "recording an arrival: refused by the test");
		return FALSE;
	}

	/*
	 * OR IGNORE: the first sighting decided what this message does.  A
	 * push and the fallback poll both report it, and the second must not
	 * reschedule a wake the first already set, nor revive one the agent
	 * has since read.
	 */
	stmt = prepare_keyed(self,
		"INSERT OR IGNORE INTO arrivals(agent_id, label, message_id,"
		" from_address, subject, received_at, state, wake_at, attempts,"
		" created_at, updated_at) VALUES (?,?,?,?,?,?,?,?,0,?,?)",
		agent_id, label, clawt_inbox_message_get_id(message));
	if (stmt == NULL) {
		set_sqlite_error(error, self->db, "recording an arrival");
		return FALSE;
	}

	bind_text(stmt, 4, clawt_inbox_message_get_from_address(message));
	bind_text(stmt, 5, clawt_inbox_message_get_subject(message));
	sqlite3_bind_int64(stmt, 6, clawt_inbox_message_get_received_at(message));
	sqlite3_bind_int(stmt, 7, (gint)state);
	sqlite3_bind_int64(stmt, 8, wake_at);
	sqlite3_bind_int64(stmt, 9, now);
	sqlite3_bind_int64(stmt, 10, now);

	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);

	if (rc != SQLITE_DONE) {
		set_sqlite_error(error, self->db, "recording an arrival");
		return FALSE;
	}

	if (inserted != NULL)
		*inserted = sqlite3_changes(self->db) > 0;

	return TRUE;
}

/*
 * A number the enum does not have is read as recorded, never as a
 * state that wakes anybody: a row from a newer build must not start a
 * turn this build cannot describe.
 */
static ClawtInboxState
state_from_int(
	gint value
){
	GEnumClass *klass = g_type_class_ref(CLAWT_TYPE_INBOX_STATE);
	gboolean known = g_enum_get_value(klass, value) != NULL;

	g_type_class_unref(klass);
	return known ? (ClawtInboxState)value : CLAWT_INBOX_STATE_RECORDED;
}

gboolean
clawt_inbox_store_get_state(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *message_id,
	ClawtInboxState *state
){
	sqlite3_stmt *stmt;
	gboolean found = FALSE;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);
	g_return_val_if_fail(state != NULL, FALSE);

	stmt = prepare_keyed(self,
		"SELECT state FROM arrivals"
		" WHERE agent_id = ? AND label = ? AND message_id = ?",
		agent_id, label, message_id);
	if (stmt == NULL)
		return FALSE;

	if (sqlite3_step(stmt) == SQLITE_ROW) {
		*state = state_from_int(sqlite3_column_int(stmt, 0));
		found = TRUE;
	}
	sqlite3_finalize(stmt);

	return found;
}

ClawtInboxMessage *
clawt_inbox_store_get_message(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *message_id
){
	sqlite3_stmt *stmt;
	ClawtInboxMessage *message = NULL;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), NULL);

	stmt = prepare_keyed(self,
		"SELECT from_address, subject, received_at FROM arrivals"
		" WHERE agent_id = ? AND label = ? AND message_id = ?",
		agent_id, label, message_id);
	if (stmt == NULL)
		return NULL;

	if (sqlite3_step(stmt) == SQLITE_ROW) {
		message = clawt_inbox_message_new(message_id);
		clawt_inbox_message_set_from(message,
			(const gchar *)sqlite3_column_text(stmt, 0));
		clawt_inbox_message_set_subject(message,
			(const gchar *)sqlite3_column_text(stmt, 1));
		clawt_inbox_message_set_received_at(message,
			sqlite3_column_int64(stmt, 2));
	}
	sqlite3_finalize(stmt);

	return message;
}

/* Runs a keyed UPDATE whose fourth parameter is the new state. */
static gboolean
update_state(
	ClawtInboxStore  *self,
	const gchar      *sql,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	ClawtInboxState   state,
	const gchar      *what,
	GError          **error
){
	sqlite3_stmt *stmt;
	gint rc;

	stmt = prepare_keyed(self, sql, agent_id, label, message_id);
	if (stmt == NULL) {
		set_sqlite_error(error, self->db, what);
		return FALSE;
	}

	sqlite3_bind_int(stmt, 4, (gint)state);
	sqlite3_bind_int64(stmt, 5, g_get_real_time());

	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);

	if (rc != SQLITE_DONE) {
		set_sqlite_error(error, self->db, what);
		return FALSE;
	}

	return TRUE;
}

gboolean
clawt_inbox_store_set_state(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	ClawtInboxState   state,
	GError          **error
){
	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);

	return update_state(self,
		"UPDATE arrivals SET state = ?4, updated_at = ?5"
		" WHERE agent_id = ?1 AND label = ?2 AND message_id = ?3",
		agent_id, label, message_id, state, "moving an arrival", error);
}

gboolean
clawt_inbox_store_mark_read(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	GError          **error
){
	g_autofree gchar *sql = NULL;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);

	/* only rows whose wake has not happened yet change */
	sql = g_strdup_printf(
		"UPDATE arrivals SET state = ?4, updated_at = ?5"
		" WHERE agent_id = ?1 AND label = ?2 AND message_id = ?3"
		" AND state IN (%d, %d, %d)",
		(gint)CLAWT_INBOX_STATE_RECORDED, (gint)CLAWT_INBOX_STATE_SCHEDULED,
		(gint)CLAWT_INBOX_STATE_DUE);

	return update_state(self, sql, agent_id, label, message_id,
	                    CLAWT_INBOX_STATE_READ, "marking an arrival read",
	                    error);
}

gboolean
clawt_inbox_store_claim(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	GError          **error
){
	g_autofree gchar *sql = NULL;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);

	sql = g_strdup_printf(
		"UPDATE arrivals SET state = ?4, updated_at = ?5"
		" WHERE agent_id = ?1 AND label = ?2 AND message_id = ?3"
		" AND state IN (%d, %d, %d)",
		(gint)CLAWT_INBOX_STATE_RECORDED, (gint)CLAWT_INBOX_STATE_SCHEDULED,
		(gint)CLAWT_INBOX_STATE_DUE);

	return update_state(self, sql, agent_id, label, message_id,
	                    CLAWT_INBOX_STATE_CLAIMED, "claiming an arrival",
	                    error);
}

GPtrArray *
clawt_inbox_store_take_due(
	ClawtInboxStore *self,
	gint64           now
){
	GPtrArray *due = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_inbox_due_free);
	sqlite3_stmt *stmt = NULL;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), due);

	/*
	 * One transaction, so a client listing between the two statements
	 * never sees a wake that is neither scheduled nor due.
	 */
	if (sqlite3_exec(self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
		g_warning("inbox: could not take due wakes: %s", sqlite3_errmsg(self->db));
		return due;
	}

	if (sqlite3_prepare_v2(self->db,
	        "UPDATE arrivals SET state = ?1, updated_at = ?2"
	        " WHERE state = ?3 AND wake_at <= ?2", -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int(stmt, 1, (gint)CLAWT_INBOX_STATE_DUE);
		sqlite3_bind_int64(stmt, 2, now);
		sqlite3_bind_int(stmt, 3, (gint)CLAWT_INBOX_STATE_SCHEDULED);
		sqlite3_step(stmt);
	}
	sqlite3_finalize(stmt);
	stmt = NULL;

	if (sqlite3_prepare_v2(self->db,
	        "SELECT agent_id, label, message_id, attempts FROM arrivals"
	        " WHERE state = ?1 ORDER BY wake_at, received_at", -1, &stmt,
	        NULL) == SQLITE_OK) {
		sqlite3_bind_int(stmt, 1, (gint)CLAWT_INBOX_STATE_DUE);
		while (sqlite3_step(stmt) == SQLITE_ROW) {
			ClawtInboxDue *row = g_new0(ClawtInboxDue, 1);

			row->agent_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
			row->label = g_strdup((const gchar *)sqlite3_column_text(stmt, 1));
			row->message_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 2));
			row->attempts = sqlite3_column_int(stmt, 3);
			g_ptr_array_add(due, row);
		}
	}
	sqlite3_finalize(stmt);

	sqlite3_exec(self->db, "COMMIT", NULL, NULL, NULL);

	return due;
}

gboolean
clawt_inbox_store_retry(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	gint64            next_at,
	GError          **error
){
	sqlite3_stmt *stmt;
	gint rc;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);

	stmt = prepare_keyed(self,
		"UPDATE arrivals SET state = ?4, wake_at = ?5, attempts = attempts + 1,"
		" updated_at = ?6"
		" WHERE agent_id = ?1 AND label = ?2 AND message_id = ?3",
		agent_id, label, message_id);
	if (stmt == NULL) {
		set_sqlite_error(error, self->db, "rescheduling an arrival");
		return FALSE;
	}

	sqlite3_bind_int(stmt, 4, (gint)CLAWT_INBOX_STATE_SCHEDULED);
	sqlite3_bind_int64(stmt, 5, next_at);
	sqlite3_bind_int64(stmt, 6, g_get_real_time());

	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);

	if (rc != SQLITE_DONE) {
		set_sqlite_error(error, self->db, "rescheduling an arrival");
		return FALSE;
	}

	return TRUE;
}

gboolean
clawt_inbox_store_defer(
	ClawtInboxStore  *self,
	const gchar      *agent_id,
	const gchar      *label,
	const gchar      *message_id,
	gint64            next_at,
	GError          **error
){
	sqlite3_stmt *stmt;
	gint rc;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);

	stmt = prepare_keyed(self,
		"UPDATE arrivals SET state = ?4, wake_at = ?5, updated_at = ?6"
		" WHERE agent_id = ?1 AND label = ?2 AND message_id = ?3",
		agent_id, label, message_id);
	if (stmt == NULL) {
		set_sqlite_error(error, self->db, "deferring an arrival");
		return FALSE;
	}

	sqlite3_bind_int(stmt, 4, (gint)CLAWT_INBOX_STATE_SCHEDULED);
	sqlite3_bind_int64(stmt, 5, next_at);
	sqlite3_bind_int64(stmt, 6, g_get_real_time());

	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);

	if (rc != SQLITE_DONE) {
		set_sqlite_error(error, self->db, "deferring an arrival");
		return FALSE;
	}

	return TRUE;
}

gint64
clawt_inbox_store_next_wake(
	ClawtInboxStore *self
){
	sqlite3_stmt *stmt = NULL;
	gint64 when = 0;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), 0);

	if (sqlite3_prepare_v2(self->db,
	        "SELECT MIN(wake_at) FROM arrivals WHERE state = ?1", -1, &stmt,
	        NULL) != SQLITE_OK)
		return 0;

	sqlite3_bind_int(stmt, 1, (gint)CLAWT_INBOX_STATE_SCHEDULED);
	if (sqlite3_step(stmt) == SQLITE_ROW &&
	    sqlite3_column_type(stmt, 0) != SQLITE_NULL)
		when = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);

	return when;
}

void
clawt_inbox_store_note_wake(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	gint64           at
){
	sqlite3_stmt *stmt;

	g_return_if_fail(CLAWT_IS_INBOX_STORE(self));

	stmt = prepare_keyed(self,
		"INSERT INTO wakes(agent_id, label, at) VALUES (?1, ?2, ?3)",
		agent_id, label, NULL);
	if (stmt == NULL)
		return;

	sqlite3_bind_int64(stmt, 3, at);
	sqlite3_step(stmt);
	sqlite3_finalize(stmt);
}

guint
clawt_inbox_store_wakes_since(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	gint64           since
){
	sqlite3_stmt *stmt;
	guint count = 0;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), 0);

	stmt = prepare_keyed(self,
		"SELECT COUNT(*) FROM wakes WHERE agent_id = ?1 AND label = ?2"
		" AND at >= ?3", agent_id, label, NULL);
	if (stmt == NULL)
		return 0;

	sqlite3_bind_int64(stmt, 3, since);
	if (sqlite3_step(stmt) == SQLITE_ROW)
		count = (guint)sqlite3_column_int(stmt, 0);
	sqlite3_finalize(stmt);

	return count;
}

gchar *
clawt_inbox_store_get_cursor(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label
){
	sqlite3_stmt *stmt;
	gchar *cursor = NULL;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), NULL);

	stmt = prepare_keyed(self,
		"SELECT cursor FROM cursors WHERE agent_id = ?1 AND label = ?2",
		agent_id, label, NULL);
	if (stmt == NULL)
		return NULL;

	if (sqlite3_step(stmt) == SQLITE_ROW)
		cursor = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
	sqlite3_finalize(stmt);

	return cursor;
}

void
clawt_inbox_store_test_fail_records(
	ClawtInboxStore *self,
	guint            count
){
	g_return_if_fail(CLAWT_IS_INBOX_STORE(self));

	self->fail_records = count;
}

void
clawt_inbox_store_set_cursor(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *cursor
){
	sqlite3_stmt *stmt;

	g_return_if_fail(CLAWT_IS_INBOX_STORE(self));
	g_return_if_fail(cursor != NULL);

	stmt = prepare_keyed(self,
		"INSERT INTO cursors(agent_id, label, cursor, updated_at)"
		" VALUES (?1, ?2, ?3, ?4)"
		" ON CONFLICT(agent_id, label) DO UPDATE SET cursor = excluded.cursor,"
		" updated_at = excluded.updated_at",
		agent_id, label, cursor);
	if (stmt == NULL)
		return;

	sqlite3_bind_int64(stmt, 4, g_get_real_time());

	/*
	 * Said, not dropped: a cursor that did not move only means the next
	 * poll brings the same arrivals back, which the dedupe absorbs -- but
	 * an inbox that never moves its cursor should not look healthy.
	 */
	if (sqlite3_step(stmt) != SQLITE_DONE)
		g_warning("inbox: %s/%s: the cursor was not kept, so the next poll "
		          "reads the same arrivals again: %s", agent_id, label,
		          sqlite3_errmsg(self->db));
	sqlite3_finalize(stmt);
}

/* `%text%` for LIKE, with the LIKE metacharacters in @text escaped. */
static gchar *
like_pattern(
	const gchar *text
){
	GString *out = g_string_new("%");
	const gchar *p;

	for (p = text; *p != '\0'; p++) {
		if (*p == '%' || *p == '_' || *p == '\\')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);
	}
	g_string_append_c(out, '%');

	return g_string_free(out, FALSE);
}

JsonObject *
clawt_inbox_store_find(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *from,
	const gchar     *subject,
	gint64           since
){
	sqlite3_stmt *stmt = NULL;
	g_autofree gchar *from_like = NULL;
	g_autofree gchar *subject_like = NULL;
	JsonObject *found = NULL;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);

	/* LIKE is case-insensitive for ASCII, which is what addresses are */
	from_like = from != NULL && *from != '\0' ? like_pattern(from) : NULL;
	subject_like = subject != NULL && *subject != '\0'
		? like_pattern(subject) : NULL;

	if (sqlite3_prepare_v2(self->db,
	        "SELECT label, message_id, from_address, subject FROM arrivals"
	        " WHERE agent_id = ?1 AND (?2 IS NULL OR label = ?2)"
	        " AND state != ?3 AND received_at >= ?4"
	        " AND (?5 IS NULL OR from_address LIKE ?5 ESCAPE '\\')"
	        " AND (?6 IS NULL OR subject LIKE ?6 ESCAPE '\\')"
	        " ORDER BY received_at DESC LIMIT 1", -1, &stmt, NULL) != SQLITE_OK)
		return NULL;

	bind_text(stmt, 1, agent_id);
	bind_text(stmt, 2, label);
	sqlite3_bind_int(stmt, 3, (gint)CLAWT_INBOX_STATE_IGNORED);
	sqlite3_bind_int64(stmt, 4, since);
	bind_text(stmt, 5, from_like);
	bind_text(stmt, 6, subject_like);

	if (sqlite3_step(stmt) == SQLITE_ROW) {
		const gchar *subject_text = (const gchar *)sqlite3_column_text(stmt, 3);
		const gchar *from_text = (const gchar *)sqlite3_column_text(stmt, 2);

		found = json_object_new();
		json_object_set_string_member(found, "inbox",
			(const gchar *)sqlite3_column_text(stmt, 0));
		json_object_set_string_member(found, "id",
			(const gchar *)sqlite3_column_text(stmt, 1));
		json_object_set_string_member(found, "from_address",
			from_text != NULL ? from_text : "");
		json_object_set_string_member(found, "subject",
			subject_text != NULL ? subject_text : "");
	}
	sqlite3_finalize(stmt);

	return found;
}

/* The state's nick, for a client. */
static const gchar *
state_nick(
	ClawtInboxState state
){
	GEnumClass *klass = g_type_class_ref(CLAWT_TYPE_INBOX_STATE);
	GEnumValue *value = g_enum_get_value(klass, (gint)state);
	const gchar *nick = value != NULL ? value->value_nick : "recorded";

	g_type_class_unref(klass);
	return nick;
}

JsonNode *
clawt_inbox_store_list(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	guint            limit
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	sqlite3_stmt *stmt = NULL;

	json_builder_begin_array(builder);

	if (CLAWT_IS_INBOX_STORE(self) && agent_id != NULL &&
	    sqlite3_prepare_v2(self->db,
	        "SELECT label, message_id, from_address, subject, received_at,"
	        " state, wake_at FROM arrivals"
	        " WHERE agent_id = ?1 AND (?2 IS NULL OR label = ?2)"
	        " ORDER BY received_at DESC, created_at DESC LIMIT ?3",
	        -1, &stmt, NULL) == SQLITE_OK) {
		bind_text(stmt, 1, agent_id);
		bind_text(stmt, 2, label);
		sqlite3_bind_int(stmt, 3, (gint)MAX(limit, 1));

		while (sqlite3_step(stmt) == SQLITE_ROW) {
			const gchar *from = (const gchar *)sqlite3_column_text(stmt, 2);
			const gchar *subject = (const gchar *)sqlite3_column_text(stmt, 3);

			json_builder_begin_object(builder);
			json_builder_set_member_name(builder, "label");
			json_builder_add_string_value(builder,
				(const gchar *)sqlite3_column_text(stmt, 0));
			json_builder_set_member_name(builder, "id");
			json_builder_add_string_value(builder,
				(const gchar *)sqlite3_column_text(stmt, 1));
			json_builder_set_member_name(builder, "from_address");
			json_builder_add_string_value(builder, from != NULL ? from : "");
			json_builder_set_member_name(builder, "subject");
			json_builder_add_string_value(builder, subject != NULL ? subject : "");
			json_builder_set_member_name(builder, "received");
			json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 4));
			json_builder_set_member_name(builder, "state");
			json_builder_add_string_value(builder,
				state_nick(state_from_int(sqlite3_column_int(stmt, 5))));
			json_builder_set_member_name(builder, "wake_at");
			json_builder_add_int_value(builder, sqlite3_column_int64(stmt, 6));
			json_builder_end_object(builder);
		}
	}
	sqlite3_finalize(stmt);

	json_builder_end_array(builder);
	return json_builder_get_root(builder);
}

void
clawt_inbox_store_forget(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label
){
	static const gchar *const statements[] = {
		"DELETE FROM arrivals WHERE agent_id = ?1 AND label = ?2",
		"DELETE FROM cursors WHERE agent_id = ?1 AND label = ?2",
		"DELETE FROM wakes WHERE agent_id = ?1 AND label = ?2",
		"DELETE FROM sources WHERE agent_id = ?1 AND label = ?2",
	};
	guint i;

	g_return_if_fail(CLAWT_IS_INBOX_STORE(self));

	for (i = 0; i < G_N_ELEMENTS(statements); i++) {
		sqlite3_stmt *stmt = prepare_keyed(self, statements[i], agent_id,
		                                   label, NULL);

		if (stmt == NULL)
			continue;
		sqlite3_step(stmt);
		sqlite3_finalize(stmt);
	}
}

gboolean
clawt_inbox_store_set_source(
	ClawtInboxStore *self,
	const gchar     *agent_id,
	const gchar     *label,
	const gchar     *source
){
	sqlite3_stmt *stmt;
	g_autofree gchar *held = NULL;
	gboolean other;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);
	g_return_val_if_fail(agent_id != NULL && label != NULL, FALSE);
	g_return_val_if_fail(source != NULL, FALSE);

	stmt = prepare_keyed(self,
		"SELECT source FROM sources WHERE agent_id = ?1 AND label = ?2",
		agent_id, label, NULL);
	if (stmt != NULL && sqlite3_step(stmt) == SQLITE_ROW)
		held = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
	sqlite3_finalize(stmt);

	if (g_strcmp0(held, source) == 0)
		return FALSE;

	/* no record is a database older than this table: its rows are kept */
	other = held != NULL;
	if (other)
		clawt_inbox_store_forget(self, agent_id, label);

	stmt = prepare_keyed(self,
		"INSERT OR REPLACE INTO sources(agent_id, label, source)"
		" VALUES (?1, ?2, ?3)", agent_id, label, source);
	if (stmt == NULL || sqlite3_step(stmt) != SQLITE_DONE)
		g_warning("inbox: %s/%s: which mailbox it reads was not kept: %s",
		          agent_id, label, sqlite3_errmsg(self->db));
	sqlite3_finalize(stmt);

	return other;
}

void
clawt_inbox_store_prune(
	ClawtInboxStore *self,
	gint64           before
){
	sqlite3_stmt *stmt = NULL;

	g_return_if_fail(CLAWT_IS_INBOX_STORE(self));

	if (sqlite3_prepare_v2(self->db,
	        "DELETE FROM arrivals WHERE updated_at < ?1"
	        " AND state NOT IN (?2, ?3)", -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, before);
		sqlite3_bind_int(stmt, 2, (gint)CLAWT_INBOX_STATE_SCHEDULED);
		sqlite3_bind_int(stmt, 3, (gint)CLAWT_INBOX_STATE_DUE);
		sqlite3_step(stmt);
	}
	sqlite3_finalize(stmt);
	stmt = NULL;

	if (sqlite3_prepare_v2(self->db, "DELETE FROM wakes WHERE at < ?1", -1,
	                       &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, before);
		sqlite3_step(stmt);
	}
	sqlite3_finalize(stmt);
}

gboolean
clawt_inbox_store_rename_agent(
	ClawtInboxStore  *self,
	const gchar      *from,
	const gchar      *to,
	GError          **error
){
	static const gchar *const statements[] = {
		"UPDATE OR REPLACE arrivals SET agent_id = ?2 WHERE agent_id = ?1",
		"UPDATE OR REPLACE cursors SET agent_id = ?2 WHERE agent_id = ?1",
		"UPDATE wakes SET agent_id = ?2 WHERE agent_id = ?1",
		"UPDATE OR REPLACE sources SET agent_id = ?2 WHERE agent_id = ?1",
	};
	guint i;

	g_return_val_if_fail(CLAWT_IS_INBOX_STORE(self), FALSE);
	g_return_val_if_fail(from != NULL && to != NULL, FALSE);

	if (sqlite3_exec(self->db, "BEGIN IMMEDIATE", NULL, NULL,
	                 NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "renaming an agent's inboxes");
		return FALSE;
	}

	for (i = 0; i < G_N_ELEMENTS(statements); i++) {
		sqlite3_stmt *stmt = prepare_keyed(self, statements[i], from, to,
		                                   NULL);
		gint rc = stmt != NULL ? sqlite3_step(stmt) : SQLITE_ERROR;

		sqlite3_finalize(stmt);

		if (rc != SQLITE_DONE)
			goto failed;
	}

	if (sqlite3_exec(self->db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK)
		return TRUE;

failed:
	set_sqlite_error(error, self->db, "renaming an agent's inboxes");
	sqlite3_exec(self->db, "ROLLBACK", NULL, NULL, NULL);
	return FALSE;
}
