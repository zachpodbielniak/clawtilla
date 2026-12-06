/*
 * clawt-session-store.c - Named conversations with one agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <sqlite3.h>
#include <string.h>

#include "clawtilla.h"
#include "chat/clawt-session-store.h"

static const gchar *SCHEMA_SQL =
	"CREATE TABLE IF NOT EXISTS sessions ("
	"  sid TEXT NOT NULL,"
	"  agent TEXT NOT NULL,"
	"  name TEXT NOT NULL,"
	"  room TEXT NOT NULL,"
	"  created INTEGER NOT NULL,"
	"  last_ts INTEGER NOT NULL DEFAULT 0,"
	"  archived INTEGER NOT NULL DEFAULT 0,"
	"  archived_at INTEGER NOT NULL DEFAULT 0,"
	"  forked_from TEXT,"
	"  dropped_at INTEGER NOT NULL DEFAULT 0,"
	"  deleted INTEGER NOT NULL DEFAULT 0,"
	"  PRIMARY KEY (agent, sid)"
	");";

static const gchar *ROW_COLUMNS =
	"sid, agent, name, room, created, last_ts, archived, "
	"archived_at, forked_from, dropped_at, deleted";

struct _ClawtSessionStore {
	GObject  parent_instance;
	sqlite3 *db;
	gchar   *path;
};

G_DEFINE_FINAL_TYPE(ClawtSessionStore, clawt_session_store, G_TYPE_OBJECT)

static void
set_sqlite_error(GError **error, sqlite3 *db, const gchar *what)
{
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		    "%s: %s", what, sqlite3_errmsg(db));
}

static gboolean
part_ok(const gchar *part)
{
	return part != NULL && part[0] != '\0' &&
	       strchr(part, ':') == NULL;
}

static gint64
now_seconds(void)
{
	return g_get_real_time() / G_USEC_PER_SEC;
}

static gboolean session_column_exists(sqlite3 *db, const gchar *name);

ClawtSessionRow *
clawt_session_row_copy(const ClawtSessionRow *row)
{
	ClawtSessionRow *copy;

	g_return_val_if_fail(row != NULL, NULL);

	copy = g_new0(ClawtSessionRow, 1);
	copy->sid = g_strdup(row->sid);
	copy->agent = g_strdup(row->agent);
	copy->name = g_strdup(row->name);
	copy->room = g_strdup(row->room);
	copy->created = row->created;
	copy->last_ts = row->last_ts;
	copy->archived = row->archived;
	copy->archived_at = row->archived_at;
	copy->forked_from = g_strdup(row->forked_from);
	copy->dropped_at = row->dropped_at;
	copy->deleted = row->deleted;

	return copy;
}

void
clawt_session_row_free(ClawtSessionRow *row)
{
	if (row == NULL)
		return;

	g_free(row->sid);
	g_free(row->agent);
	g_free(row->name);
	g_free(row->room);
	g_free(row->forked_from);
	g_free(row);
}

G_DEFINE_BOXED_TYPE(ClawtSessionRow, clawt_session_row,
		    clawt_session_row_copy, clawt_session_row_free)

gchar *
clawt_session_room_id(const gchar *agent, const gchar *sid)
{
	if (!part_ok(agent) || !part_ok(sid))
		return NULL;

	return g_strdup_printf("session:%s:%s", agent, sid);
}

gboolean
clawt_session_parse(const gchar *room_id, gchar **agent, gchar **sid)
{
	g_auto(GStrv) parts = NULL;

	if (agent != NULL)
		*agent = NULL;

	if (sid != NULL)
		*sid = NULL;

	if (room_id == NULL || !g_str_has_prefix(room_id, "session:"))
		return FALSE;

	parts = g_strsplit(room_id, ":", 3);

	if (g_strv_length(parts) != 3 || !part_ok(parts[1]) ||
	    !part_ok(parts[2]))
		return FALSE;

	if (agent != NULL)
		*agent = g_strdup(parts[1]);

	if (sid != NULL)
		*sid = g_strdup(parts[2]);

	return TRUE;
}

gboolean
clawt_session_room_is(const gchar *room_id)
{
	return clawt_session_parse(room_id, NULL, NULL);
}

gchar *
clawt_session_key_for_room(const gchar *room_id)
{
	if (!clawt_session_room_is(room_id))
		return NULL;

	return g_strdup_printf("clawtilla:%s:%s", room_id,
			       CLAWT_SESSION_OPERATOR);
}

gchar *
clawt_session_drop_message(const gchar *reason,
			   gboolean     dropped,
			   const gchar *detail)
{
	if (dropped)
		return NULL;

	if (g_strcmp0(reason, "absent") == 0)
		return NULL;

	if (g_strcmp0(reason, "busy") == 0)
		return g_strdup("That session is mid-turn. Nothing was "
				"cleared. Ask again after the turn.");

	if (reason == NULL || g_strcmp0(reason, "unsupported") == 0)
		return g_strdup("the agent's libreclaw is too old");

	if (g_strcmp0(reason, "invalid") == 0)
		return g_strdup("That session key is not one this agent "
				"can drop.");

	if (detail != NULL && detail[0] != '\0')
		return g_strdup(detail);

	return g_strdup("the session could not be dropped");
}

void
clawt_session_add_object(JsonBuilder           *builder,
			 const ClawtSessionRow *row,
			 guint                  unread)
{
	g_return_if_fail(JSON_IS_BUILDER(builder));
	g_return_if_fail(row != NULL);

	json_builder_begin_object(builder);

	json_builder_set_member_name(builder, "agent");
	json_builder_add_string_value(builder, row->agent);
	json_builder_set_member_name(builder, "sid");
	json_builder_add_string_value(builder, row->sid);
	json_builder_set_member_name(builder, "name");
	json_builder_add_string_value(builder, row->name);
	json_builder_set_member_name(builder, "room");
	json_builder_add_string_value(builder, row->room);
	json_builder_set_member_name(builder, "last_ts");
	json_builder_add_int_value(builder, row->last_ts);
	json_builder_set_member_name(builder, "unread");
	json_builder_add_int_value(builder, (gint64)unread);
	json_builder_set_member_name(builder, "archived");
	json_builder_add_boolean_value(builder, row->archived);
	json_builder_set_member_name(builder, "forked_from");
	json_builder_add_null_value(builder);

	json_builder_end_object(builder);
}

static void
clawt_session_store_dispose(GObject *object)
{
	ClawtSessionStore *self = CLAWT_SESSION_STORE(object);

	if (self->db != NULL) {
		sqlite3_close_v2(self->db);
		self->db = NULL;
	}

	g_clear_pointer(&self->path, g_free);

	G_OBJECT_CLASS(clawt_session_store_parent_class)->dispose(object);
}

static void
clawt_session_store_class_init(ClawtSessionStoreClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = clawt_session_store_dispose;
}

static void
clawt_session_store_init(ClawtSessionStore *self)
{
	(void)self;
}

ClawtSessionStore *
clawt_session_store_new(const gchar *path, GError **error)
{
	g_autoptr(ClawtSessionStore) self = NULL;
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(path != NULL, NULL);

	self = g_object_new(CLAWT_TYPE_SESSION_STORE, NULL);
	self->path = g_strdup(path);
	dir = g_path_get_dirname(path);

	if (!clawt_ensure_dir(dir, 0700, error))
		return NULL;

	if (sqlite3_open(path, &self->db) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "could not open the session store: %s",
			    sqlite3_errmsg(self->db));
		return NULL;
	}

	sqlite3_exec(self->db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
	sqlite3_exec(self->db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL);

	if (sqlite3_exec(self->db, SCHEMA_SQL, NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "creating the session schema");
		return NULL;
	}

	/*
	 * CREATE TABLE IF NOT EXISTS does not add a column to a store
	 * opened by an older daemon. A missing `deleted` is the tombstone
	 * column, and every read below selects it.
	 */
	if (!session_column_exists(self->db, "deleted")) {
		if (sqlite3_exec(self->db,
				 "ALTER TABLE sessions ADD COLUMN "
				 "deleted INTEGER NOT NULL DEFAULT 0",
				 NULL, NULL, NULL) != SQLITE_OK) {
			set_sqlite_error(error, self->db,
					 "adding sessions.deleted");
			return NULL;
		}
	}

	return g_steal_pointer(&self);
}

static gboolean
session_column_exists(sqlite3 *db, const gchar *name)
{
	sqlite3_stmt *stmt = NULL;
	gboolean found = FALSE;

	if (sqlite3_prepare_v2(db, "PRAGMA table_info(sessions)", -1, &stmt,
			       NULL) != SQLITE_OK)
		return FALSE;

	while (sqlite3_step(stmt) == SQLITE_ROW) {
		const gchar *column = (const gchar *)sqlite3_column_text(stmt,
									  1);

		if (g_strcmp0(column, name) == 0)
			found = TRUE;
	}

	sqlite3_finalize(stmt);

	return found;
}

static ClawtSessionRow *
row_from_stmt(sqlite3_stmt *stmt)
{
	ClawtSessionRow *row = g_new0(ClawtSessionRow, 1);

	row->sid = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
	row->agent = g_strdup((const gchar *)sqlite3_column_text(stmt, 1));
	row->name = g_strdup((const gchar *)sqlite3_column_text(stmt, 2));
	row->room = g_strdup((const gchar *)sqlite3_column_text(stmt, 3));
	row->created = sqlite3_column_int64(stmt, 4);
	row->last_ts = sqlite3_column_int64(stmt, 5);
	row->archived = sqlite3_column_int(stmt, 6) != 0;
	row->archived_at = sqlite3_column_int64(stmt, 7);

	if (sqlite3_column_type(stmt, 8) != SQLITE_NULL)
		row->forked_from = g_strdup(
			(const gchar *)sqlite3_column_text(stmt, 8));

	row->dropped_at = sqlite3_column_int64(stmt, 9);
	row->deleted = sqlite3_column_int(stmt, 10) != 0;

	return row;
}

static GPtrArray *
rows_from_query(ClawtSessionStore *self,
		const gchar       *sql,
		const gchar       *agent,
		gint64             arg_a,
		gint64             arg_b,
		gint               n_bind)
{
	sqlite3_stmt *stmt = NULL;
	GPtrArray *rows;

	rows = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_session_row_free);

	if (self->db == NULL)
		return rows;

	if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK)
		return rows;

	if (n_bind >= 1 && agent != NULL)
		sqlite3_bind_text(stmt, 1, agent, -1, SQLITE_TRANSIENT);
	else if (n_bind >= 1)
		sqlite3_bind_int64(stmt, 1, arg_a);

	if (n_bind >= 2 && agent != NULL)
		sqlite3_bind_int64(stmt, 2, arg_a);
	else if (n_bind >= 2)
		sqlite3_bind_int64(stmt, 2, arg_b);

	if (n_bind >= 3)
		sqlite3_bind_int64(stmt, 3, arg_b);

	while (sqlite3_step(stmt) == SQLITE_ROW)
		g_ptr_array_add(rows, row_from_stmt(stmt));

	sqlite3_finalize(stmt);

	return rows;
}

ClawtSessionRow *
clawt_session_store_get(ClawtSessionStore *self,
			const gchar       *agent,
			const gchar       *sid)
{
	sqlite3_stmt *stmt = NULL;
	ClawtSessionRow *row = NULL;
	gchar *sql;

	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), NULL);

	if (agent == NULL || sid == NULL || self->db == NULL)
		return NULL;

	sql = g_strdup_printf("SELECT %s FROM sessions "
			      "WHERE agent = ?1 AND sid = ?2", ROW_COLUMNS);

	if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
		g_free(sql);
		return NULL;
	}

	g_free(sql);
	sqlite3_bind_text(stmt, 1, agent, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, sid, -1, SQLITE_TRANSIENT);

	if (sqlite3_step(stmt) == SQLITE_ROW)
		row = row_from_stmt(stmt);

	sqlite3_finalize(stmt);

	return row;
}

guint
clawt_session_store_count_open(ClawtSessionStore *self, const gchar *agent)
{
	sqlite3_stmt *stmt = NULL;
	guint count = 0;

	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), 0);

	if (agent == NULL || self->db == NULL)
		return 0;

	if (sqlite3_prepare_v2(self->db,
			       "SELECT COUNT(*) FROM sessions "
			       "WHERE agent = ?1 AND archived = 0 "
			       "AND deleted = 0",
			       -1, &stmt, NULL) != SQLITE_OK)
		return 0;

	sqlite3_bind_text(stmt, 1, agent, -1, SQLITE_TRANSIENT);

	if (sqlite3_step(stmt) == SQLITE_ROW)
		count = (guint)sqlite3_column_int(stmt, 0);

	sqlite3_finalize(stmt);

	return count;
}

ClawtSessionRow *
clawt_session_store_add(ClawtSessionStore *self,
			const gchar       *agent,
			const gchar       *sid,
			const gchar       *name,
			gint64             created,
			gint64             max_open,
			gboolean           enforce_cap,
			GError           **error)
{
	sqlite3_stmt *stmt = NULL;
	g_autofree gchar *room = NULL;
	g_autoptr(ClawtSessionRow) existing = NULL;
	const gchar *stored_name;
	gint rc;

	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), NULL);

	if (!part_ok(agent) || !part_ok(sid)) {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "a session needs an agent and a sid");
		return NULL;
	}

	room = clawt_session_room_id(agent, sid);
	existing = clawt_session_store_get(self, agent, sid);

	if (existing != NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
			    "session %s already exists for %s", sid, agent);
		return NULL;
	}

	if (enforce_cap) {
		guint open = clawt_session_store_count_open(self, agent);

		if (max_open <= 0 || (gint64)open >= max_open) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT,
				    "%s already has %u open sessions, which "
				    "is agents.sessions.max_open (%" G_GINT64_FORMAT
				    ")",
				    agent, open, max_open);
			return NULL;
		}
	}

	stored_name = (name != NULL && name[0] != '\0')
		? name : CLAWT_SESSION_DEFAULT_NAME;

	if (created <= 0)
		created = now_seconds();

	if (sqlite3_prepare_v2(self->db,
			       "INSERT INTO sessions "
			       "(sid, agent, name, room, created) "
			       "VALUES (?1, ?2, ?3, ?4, ?5)",
			       -1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "adding a session");
		return NULL;
	}

	sqlite3_bind_text(stmt, 1, sid, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, agent, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 3, stored_name, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 4, room, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 5, created);
	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);

	if (rc != SQLITE_DONE) {
		set_sqlite_error(error, self->db, "adding a session");
		return NULL;
	}

	return clawt_session_store_get(self, agent, sid);
}

GPtrArray *
clawt_session_store_list(ClawtSessionStore *self,
			 const gchar       *agent,
			 gboolean           include_archived)
{
	gchar *sql;
	GPtrArray *rows;

	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), NULL);

	sql = g_strdup_printf(
		"SELECT %s FROM sessions WHERE agent = ?1 AND deleted = 0 AND "
		"(?2 = 1 OR archived = 0) "
		"ORDER BY last_ts DESC, created DESC", ROW_COLUMNS);
	rows = rows_from_query(self, sql, agent,
			       include_archived ? 1 : 0, 0, 2);
	g_free(sql);

	return rows;
}

GPtrArray *
clawt_session_store_list_all(ClawtSessionStore *self)
{
	gchar *sql;
	GPtrArray *rows;

	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), NULL);

	sql = g_strdup_printf("SELECT %s FROM sessions WHERE deleted = 0 "
			      "ORDER BY agent, created", ROW_COLUMNS);
	rows = rows_from_query(self, sql, NULL, 0, 0, 0);
	g_free(sql);

	return rows;
}

static gboolean
exec_update(ClawtSessionStore *self,
	    const gchar       *sql,
	    const gchar       *agent,
	    const gchar       *sid,
	    const gchar       *text,
	    gint64             number,
	    GError           **error)
{
	sqlite3_stmt *stmt = NULL;
	gint rc;

	if (self->db == NULL)
		return FALSE;

	if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "updating a session");
		return FALSE;
	}

	sqlite3_bind_text(stmt, 1, agent, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, sid, -1, SQLITE_TRANSIENT);

	if (text != NULL)
		sqlite3_bind_text(stmt, 3, text, -1, SQLITE_TRANSIENT);
	else
		sqlite3_bind_int64(stmt, 3, number);

	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);

	if (rc != SQLITE_DONE) {
		set_sqlite_error(error, self->db, "updating a session");
		return FALSE;
	}

	return sqlite3_changes(self->db) > 0;
}

gboolean
clawt_session_store_rename(ClawtSessionStore *self,
			   const gchar       *agent,
			   const gchar       *sid,
			   const gchar       *name,
			   GError           **error)
{
	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), FALSE);

	if (name == NULL || name[0] == '\0') {
		g_set_error_literal(error, CLAWT_ERROR,
				    CLAWT_ERROR_INVALID_ARGUMENT,
				    "a session needs a name");
		return FALSE;
	}

	return exec_update(self,
			   "UPDATE sessions SET name = ?3 "
			   "WHERE agent = ?1 AND sid = ?2",
			   agent, sid, name, 0, error);
}

gboolean
clawt_session_store_archive(ClawtSessionStore *self,
			    const gchar       *agent,
			    const gchar       *sid,
			    gint64             now,
			    GError           **error)
{
	g_autoptr(ClawtSessionRow) row = NULL;

	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), FALSE);

	row = clawt_session_store_get(self, agent, sid);

	if (row == NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			    "no session %s for %s", sid, agent);
		return FALSE;
	}

	if (row->archived)
		return TRUE;

	if (now <= 0)
		now = now_seconds();

	return exec_update(self,
			   "UPDATE sessions SET archived = 1, "
			   "archived_at = ?3 "
			   "WHERE agent = ?1 AND sid = ?2",
			   agent, sid, NULL, now, error);
}

gboolean
clawt_session_store_touch(ClawtSessionStore *self,
			  const gchar       *agent,
			  const gchar       *sid,
			  gint64             last_ts)
{
	g_autoptr(ClawtSessionRow) row = NULL;

	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), FALSE);

	row = clawt_session_store_get(self, agent, sid);

	if (row == NULL)
		return FALSE;

	if (last_ts <= row->last_ts)
		return TRUE;

	return exec_update(self,
			   "UPDATE sessions SET last_ts = ?3 "
			   "WHERE agent = ?1 AND sid = ?2",
			   agent, sid, NULL, last_ts, NULL);
}

gboolean
clawt_session_store_mark_dropped(ClawtSessionStore *self,
				 const gchar       *agent,
				 const gchar       *sid,
				 gint64             when)
{
	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), FALSE);

	if (when <= 0)
		when = now_seconds();

	return exec_update(self,
			   "UPDATE sessions SET dropped_at = ?3 "
			   "WHERE agent = ?1 AND sid = ?2",
			   agent, sid, NULL, when, NULL);
}

gboolean
clawt_session_store_mark_deleted(ClawtSessionStore *self,
				 const gchar       *agent,
				 const gchar       *sid)
{
	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), FALSE);

	return exec_update(self,
			   "UPDATE sessions SET deleted = ?3 "
			   "WHERE agent = ?1 AND sid = ?2",
			   agent, sid, NULL, 1, NULL);
}

gboolean
clawt_session_store_remove(ClawtSessionStore *self,
			   const gchar       *agent,
			   const gchar       *sid)
{
	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), FALSE);

	return exec_update(self,
			   "DELETE FROM sessions "
			   "WHERE agent = ?1 AND sid = ?2",
			   agent, sid, "", 0, NULL);
}

GPtrArray *
clawt_session_store_due(ClawtSessionStore *self, gint64 days, gint64 now)
{
	gchar *sql;
	GPtrArray *rows;
	gint64 span;

	g_return_val_if_fail(CLAWT_IS_SESSION_STORE(self), NULL);

	if (days < 0)
		days = 0;

	span = days * (gint64)86400;

	sql = g_strdup_printf(
		"SELECT %s FROM sessions WHERE dropped_at = 0 AND ("
		"deleted = 1 OR (archived = 1 AND deleted = 0 AND "
		"archived_at + ?1 <= ?2))", ROW_COLUMNS);
	rows = rows_from_query(self, sql, NULL, span, now, 2);
	g_free(sql);

	return rows;
}
