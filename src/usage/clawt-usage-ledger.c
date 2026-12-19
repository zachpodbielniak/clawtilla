/*
 * clawt-usage-ledger.c - What the fleet spent, by model, by origin, by day
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * libreclaw writes one `token_usage` row per AI turn: when, which model,
 * the tokens and the cost.  What it cannot write is *why* the turn
 * happened -- the operator, a peer, a routine at six in the morning --
 * because that is clawtilla's knowledge, held in the turn state of the
 * agent that ran it.  So the cost stays in libreclaw's database and
 * clawtilla keeps a tag per row in a file of its own beside it.  A
 * report reads `token_usage` itself, read-only, and does not create
 * tables.  The tag file is WAL, so that read does not block a tag write.
 * The two are joined on the row id; a row with no tag is reported as
 * untagged rather than guessed at.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

#include "usage/clawt-usage-ledger.h"
#include "usage/clawt-usage-private.h"

/* ── Origins ─────────────────────────────────────────────────────── */

/* No `default:`: a kind added later is a -Wswitch warning here. */
const gchar *
clawt_usage_origin_kind_nick(
	ClawtUsageOriginKind kind
){
	switch (kind) {
	case CLAWT_USAGE_ORIGIN_UNKNOWN:
		return "untagged";
	case CLAWT_USAGE_ORIGIN_OPERATOR:
		return "operator";
	case CLAWT_USAGE_ORIGIN_AGENT:
		return "agent";
	case CLAWT_USAGE_ORIGIN_ROUTINE:
		return "routine";
	case CLAWT_USAGE_ORIGIN_TRIGGER:
		return "trigger";
	case CLAWT_USAGE_ORIGIN_TASK:
		return "task";
	case CLAWT_USAGE_ORIGIN_CHANNEL:
		return "channel";
	case CLAWT_USAGE_ORIGIN_OTHER:
		return "other";
	case CLAWT_USAGE_ORIGIN_REHEARSAL:
		return "rehearsal";
	}
	return "untagged";
}

ClawtUsageOriginKind
clawt_usage_origin_kind_from_nick(
	const gchar *nick
){
	gint kind;

	if (nick == NULL)
		return CLAWT_USAGE_ORIGIN_UNKNOWN;

	/* walked from the nick function, so the two cannot disagree */
	for (kind = (gint)CLAWT_USAGE_ORIGIN_UNKNOWN;
	     kind <= (gint)CLAWT_USAGE_ORIGIN_REHEARSAL; kind++) {
		if (g_strcmp0(nick, clawt_usage_origin_kind_nick(
				(ClawtUsageOriginKind)kind)) == 0)
			return (ClawtUsageOriginKind)kind;
	}

	return CLAWT_USAGE_ORIGIN_UNKNOWN;
}

static gboolean
is_set(
	const gchar *value
){
	return value != NULL && *value != '\0';
}

ClawtUsageOriginKind
clawt_usage_origin_classify(
	const gchar  *sender,
	gboolean      sender_is_agent,
	const gchar  *task_id,
	const gchar  *routine_id,
	const gchar  *trigger_id,
	const gchar  *channel,
	const gchar **out_id
){
	const gchar *id = NULL;
	ClawtUsageOriginKind kind;

	/*
	 * The run that began the work wins over whoever delivered this
	 * turn of it: a routine that delegates to three agents is one bill,
	 * and charged to the delegating agent it would vanish from the
	 * answer to "which routine costs me most".
	 */
	if (is_set(routine_id)) {
		kind = CLAWT_USAGE_ORIGIN_ROUTINE;
		id = routine_id;
	} else if (is_set(trigger_id)) {
		kind = CLAWT_USAGE_ORIGIN_TRIGGER;
		id = trigger_id;
	} else if (!is_set(sender)) {
		/*
		 * No delivery set this turn up.  A turn on one of the agent's
		 * own channels never went through the router, and saying which
		 * channel is an answer; on clawtilla's own it is a turn the
		 * state lost, and a guess would be worse than "untagged".
		 */
		if (is_set(channel) && g_strcmp0(channel, "clawtilla") != 0) {
			kind = CLAWT_USAGE_ORIGIN_CHANNEL;
			id = channel;
		} else {
			kind = CLAWT_USAGE_ORIGIN_UNKNOWN;
		}
	} else if (g_strcmp0(sender, "user") == 0) {
		kind = CLAWT_USAGE_ORIGIN_OPERATOR;
	} else if (sender_is_agent) {
		kind = CLAWT_USAGE_ORIGIN_AGENT;
		id = sender;
	} else if (is_set(task_id)) {
		/* "routine" or "trigger" whose run the daemon no longer knows */
		kind = CLAWT_USAGE_ORIGIN_TASK;
		id = task_id;
	} else {
		kind = CLAWT_USAGE_ORIGIN_OTHER;
		id = sender;
	}

	if (out_id != NULL)
		*out_id = id;

	return kind;
}

gchar *
clawt_usage_origin_label(
	ClawtUsageOriginKind kind,
	const gchar         *id
){
	if (kind == CLAWT_USAGE_ORIGIN_OPERATOR || kind == CLAWT_USAGE_ORIGIN_UNKNOWN ||
	    !is_set(id))
		return g_strdup(clawt_usage_origin_kind_nick(kind));

	return g_strdup_printf("%s:%s", clawt_usage_origin_kind_nick(kind), id);
}

ClawtUsageOrigin *
clawt_usage_origin_new(
	ClawtUsageOriginKind kind,
	const gchar         *id
){
	ClawtUsageOrigin *self;

	self = g_new0(ClawtUsageOrigin, 1);
	self->kind = kind;
	self->id = g_strdup(id);

	return self;
}

ClawtUsageOrigin *
clawt_usage_origin_copy(
	const ClawtUsageOrigin *self
){
	ClawtUsageOrigin *copy;

	g_return_val_if_fail(self != NULL, NULL);

	copy = clawt_usage_origin_new(self->kind, self->id);
	copy->sender = g_strdup(self->sender);
	copy->task_id = g_strdup(self->task_id);
	copy->provider = g_strdup(self->provider);
	copy->model = g_strdup(self->model);
	copy->tags = g_strdupv(self->tags);
	copy->turn = g_strdup(self->turn);

	return copy;
}

void
clawt_usage_origin_free(
	ClawtUsageOrigin *self
){
	if (self == NULL)
		return;

	g_free(self->id);
	g_free(self->sender);
	g_free(self->task_id);
	g_free(self->provider);
	g_free(self->model);
	g_strfreev(self->tags);
	g_free(self->turn);
	g_free(self);
}

G_DEFINE_BOXED_TYPE(ClawtUsageOrigin, clawt_usage_origin,
		    clawt_usage_origin_copy, clawt_usage_origin_free)

static gint
compare_names(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(*(const gchar *const *)a, *(const gchar *const *)b);
}

gchar **
clawt_usage_tag_set_new(
	const gchar *const *tags
){
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	GPtrArray *set;
	guint i;

	for (i = 0; tags != NULL && tags[i] != NULL; i++) {
		gchar *name = g_strstrip(g_strdup(tags[i]));

		if (*name != '\0')
			g_ptr_array_add(names, name);
		else
			g_free(name);
	}

	if (names->len == 0)
		return NULL;

	g_ptr_array_sort(names, compare_names);

	set = g_ptr_array_new();
	for (i = 0; i < names->len; i++) {
		const gchar *name = g_ptr_array_index(names, i);

		if (set->len == 0 ||
		    g_strcmp0(g_ptr_array_index(set, set->len - 1), name) != 0)
			g_ptr_array_add(set, g_strdup(name));
	}
	g_ptr_array_add(set, NULL);

	return (gchar **)g_ptr_array_free(set, FALSE);
}

gchar **
clawt_usage_tag_set_parse(
	const gchar *text
){
	g_auto(GStrv) names = NULL;

	if (text == NULL)
		return NULL;

	names = g_strsplit(text, ",", -1);

	return clawt_usage_tag_set_new((const gchar *const *)names);
}

gchar *
clawt_usage_tag_set_label(
	const gchar *const *tags
){
	if (tags == NULL || tags[0] == NULL)
		return g_strdup(CLAWT_USAGE_UNTAGGED);

	return g_strjoinv("+", (gchar **)tags);
}

/* ── Prices ──────────────────────────────────────────────────────── */

gboolean
clawt_usage_turn_is_priced(
	gint64 cost_micros,
	gint64 input_tokens,
	gint64 output_tokens
){
	if (cost_micros < 0)
		return FALSE;

	/*
	 * libreclaw writes 0 for a turn whose provider reported no cost when
	 * it has no price table to estimate from.  A turn that moved tokens
	 * and recorded nothing is one nobody priced, not one that was free.
	 */
	if (cost_micros == 0 && (input_tokens > 0 || output_tokens > 0))
		return FALSE;

	return TRUE;
}

/* ── The ledger file ─────────────────────────────────────────────── */

#define LEDGER_FILE "clawtilla-ledger.db"

gchar *
clawt_usage_ledger_path_beside(
	const gchar *db_path
){
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(db_path != NULL, NULL);

	dir = g_path_get_dirname(db_path);
	return g_build_filename(dir, LEDGER_FILE, NULL);
}

gchar *
clawt_usage_ledger_path(
	const gchar *state_dir
){
	g_autofree gchar *db_path = NULL;

	g_return_val_if_fail(state_dir != NULL, NULL);

	db_path = clawt_usage_database_path(state_dir);
	return clawt_usage_ledger_path_beside(db_path);
}

static void
set_sqlite_error(
	GError     **error,
	sqlite3     *db,
	const gchar *doing
){
	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "usage ledger: %s: %s",
		    doing, db != NULL ? sqlite3_errmsg(db) : "out of memory");
}

static gboolean
open_ledger_write(const gchar *path, sqlite3 **db, GError **error)
{
	if (sqlite3_open(path, db) != SQLITE_OK) {
		set_sqlite_error(error, *db, "opening");
		return FALSE;
	}

	sqlite3_busy_timeout(*db, 2000);
	if (sqlite3_exec(*db, "PRAGMA journal_mode=WAL", NULL, NULL, NULL) !=
	    SQLITE_OK) {
		set_sqlite_error(error, *db, "setting WAL");
		sqlite3_close(*db);
		*db = NULL;
		return FALSE;
	}

	return TRUE;
}

static gboolean
has_column(
	sqlite3     *db,
	const gchar *column
){
	sqlite3_stmt *stmt = NULL;
	gboolean found = FALSE;

	if (sqlite3_prepare_v2(db, "PRAGMA table_info(turn_origin)", -1, &stmt,
			       NULL) != SQLITE_OK)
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
 * The table, and the columns that bring an older file up to it.
 *
 * The key columns are created with the table and everything else is
 * added if missing, one ALTER at a time -- the same additive shape the
 * mailbox uses -- because a CREATE TABLE IF NOT EXISTS does nothing to a
 * file that already has the table, and a column a fleet's existing
 * files lack would fail their first write.
 */
static gboolean
apply_schema(
	sqlite3 *db,
	GError **error
){
	static const gchar *const columns[] = {
		"room", "origin_id", "sender", "task_id", "provider", "model",
		"tags", "turn_id"
	};
	guint i;

	if (sqlite3_exec(db,
			 "CREATE TABLE IF NOT EXISTS turn_origin ("
			 "  usage_id    INTEGER PRIMARY KEY,"
			 "  recorded_at INTEGER NOT NULL,"
			 "  origin_kind TEXT NOT NULL)",
			 NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "creating the table");
		return FALSE;
	}

	for (i = 0; i < G_N_ELEMENTS(columns); i++) {
		g_autofree gchar *sql = NULL;

		if (has_column(db, columns[i]))
			continue;

		sql = g_strdup_printf("ALTER TABLE turn_origin ADD COLUMN %s TEXT",
				      columns[i]);
		if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) {
			set_sqlite_error(error, db, "adding a column");
			return FALSE;
		}
	}

	return TRUE;
}

static void
bind_text_or_null(
	sqlite3_stmt *stmt,
	gint          index,
	const gchar  *value
){
	if (value != NULL)
		sqlite3_bind_text(stmt, index, value, -1, SQLITE_TRANSIENT);
	else
		sqlite3_bind_null(stmt, index);
}

/* One INSERT OR REPLACE on an open connection. */
static gboolean
write_tag(
	sqlite3                *db,
	gint64                  usage_id,
	gint64                  recorded_at,
	const gchar            *room,
	const ClawtUsageOrigin *origin,
	GError                **error
){
	sqlite3_stmt *stmt = NULL;
	g_autofree gchar *tags = NULL;
	gboolean ok = FALSE;

	if (origin->tags != NULL && origin->tags[0] != NULL)
		tags = g_strjoinv(",", origin->tags);

	if (sqlite3_prepare_v2(db,
			       "INSERT OR REPLACE INTO turn_origin"
			       " (usage_id, recorded_at, origin_kind, room,"
			       "  origin_id, sender, task_id, provider, model,"
			       "  tags, turn_id)"
			       " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
			       -1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "preparing a write");
		goto out;
	}

	sqlite3_bind_int64(stmt, 1, usage_id);
	sqlite3_bind_int64(stmt, 2, recorded_at);
	sqlite3_bind_text(stmt, 3, clawt_usage_origin_kind_nick(origin->kind), -1,
			  SQLITE_STATIC);
	bind_text_or_null(stmt, 4, room);
	bind_text_or_null(stmt, 5, origin->id);
	bind_text_or_null(stmt, 6, origin->sender);
	bind_text_or_null(stmt, 7, origin->task_id);
	bind_text_or_null(stmt, 8, origin->provider);
	bind_text_or_null(stmt, 9, origin->model);
	bind_text_or_null(stmt, 10, tags);
	bind_text_or_null(stmt, 11, origin->turn);

	if (sqlite3_step(stmt) != SQLITE_DONE) {
		set_sqlite_error(error, db, "writing a tag");
		goto out;
	}

	ok = TRUE;

out:
	if (stmt != NULL)
		sqlite3_finalize(stmt);
	return ok;
}

gboolean
clawt_usage_ledger_record(
	const gchar            *ledger_path,
	gint64                  usage_id,
	gint64                  recorded_at,
	const gchar            *room,
	const ClawtUsageOrigin *origin,
	GError                **error
){
	sqlite3 *db = NULL;
	gboolean ok = FALSE;

	g_return_val_if_fail(ledger_path != NULL, FALSE);
	g_return_val_if_fail(origin != NULL, FALSE);

	if (!open_ledger_write(ledger_path, &db, error))
		goto out;

	if (!apply_schema(db, error))
		goto out;

	ok = write_tag(db, usage_id, recorded_at, room, origin, error);

out:
	if (db != NULL)
		sqlite3_close(db);
	return ok;
}

/* ── The writer thread (VENTURE #212) ──────────────────────────────── */

typedef struct {
	gchar            *ledger_path;
	gint64            usage_id;
	gint64            recorded_at;
	gchar            *room;
	ClawtUsageOrigin *origin;
} QueuedTag;

/* A connection the writer keeps, and which file it was opened on. */
typedef struct {
	sqlite3 *db;
	dev_t    dev;
	ino_t    ino;
} WriterDb;

static GThreadPool *ledger_writer = NULL;
static GMutex       ledger_lock;
static GCond        ledger_idle;
static guint        ledger_pending = 0;
static guint        ledger_delay_ms = 0;
static GHashTable  *ledger_dbs = NULL;   /* writer thread only */

/*
 * The stop's bound (VENTURE #728), as the store writer's (#719): a
 * limit in seconds, 0 for none; every finished tag counted, so a flush
 * can tell a stuck writer from a slow one; and where the last give-up
 * left the count.  All under ledger_lock.
 */
static guint        ledger_flush_limit_s = 0;
static guint64      ledger_completed = 0;
static gboolean     ledger_gave_up = FALSE;
static guint64      ledger_gave_up_at = 0;

/* A test's hold on the writer, before each tag (clawt-usage-private.h). */
static GFunc        ledger_write_hook = NULL;
static gpointer     ledger_write_hook_data = NULL;

static void
writer_db_free(
	gpointer data
){
	WriterDb *entry = data;

	if (entry->db != NULL)
		sqlite3_close(entry->db);
	g_free(entry);
}

/*
 * The writer's connection to @path, opened once and kept -- unless the
 * file is no longer the one it was opened on: /reset moves the sessions
 * directory aside, and a connection kept to the old inode would write
 * the new database's tags into the old one.
 */
static sqlite3 *
writer_db_for(
	const gchar  *path,
	GError      **error
){
	WriterDb *entry;
	GStatBuf st;
	gboolean exists;

	if (ledger_dbs == NULL)
		ledger_dbs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		                                   writer_db_free);

	exists = g_stat(path, &st) == 0;
	entry = g_hash_table_lookup(ledger_dbs, path);

	if (entry != NULL &&
	    (!exists || entry->dev != st.st_dev || entry->ino != st.st_ino)) {
		g_hash_table_remove(ledger_dbs, path);
		entry = NULL;
	}

	if (entry != NULL)
		return entry->db;

	entry = g_new0(WriterDb, 1);
	if (!open_ledger_write(path, &entry->db, error)) {
		writer_db_free(entry);
		return NULL;
	}

	/*
	 * NORMAL rather than FULL: the tags are a report, rebuilt by
	 * nothing, and a lost last commit on a power cut costs a label.
	 */
	sqlite3_exec(entry->db, "PRAGMA synchronous=NORMAL", NULL, NULL, NULL);

	if (!apply_schema(entry->db, error)) {
		writer_db_free(entry);
		return NULL;
	}

	if (g_stat(path, &st) == 0) {
		entry->dev = st.st_dev;
		entry->ino = st.st_ino;
	}

	g_hash_table_replace(ledger_dbs, g_strdup(path), entry);

	return entry->db;
}

static gboolean
write_tag(
	sqlite3                *db,
	gint64                  usage_id,
	gint64                  recorded_at,
	const gchar            *room,
	const ClawtUsageOrigin *origin,
	GError                **error
);

static void
queued_tag_free(
	QueuedTag *tag
){
	g_free(tag->ledger_path);
	g_free(tag->room);
	clawt_usage_origin_free(tag->origin);
	g_free(tag);
}

/* On the writer thread: one tag, in the order it was queued. */
static void
write_queued(
	gpointer data,
	gpointer user_data
){
	QueuedTag *tag = data;
	g_autoptr(GError) error = NULL;
	sqlite3 *db;
	guint delay;
	GFunc hook;
	gpointer hook_data;

	(void)user_data;

	g_mutex_lock(&ledger_lock);
	delay = ledger_delay_ms;
	hook = ledger_write_hook;
	hook_data = ledger_write_hook_data;
	g_mutex_unlock(&ledger_lock);

	if (hook != NULL)
		hook(tag, hook_data);

	if (delay > 0)
		g_usleep((gulong)delay * 1000);

	db = writer_db_for(tag->ledger_path, &error);
	if (db == NULL ||
	    !write_tag(db, tag->usage_id, tag->recorded_at, tag->room,
	               tag->origin, &error))
		g_warning("usage: turn %" G_GINT64_FORMAT " is untagged in %s: %s",
		          tag->usage_id, tag->ledger_path,
		          error != NULL ? error->message : "unknown error");

	queued_tag_free(tag);

	/*
	 * Every finished tag wakes the waiters, not only the last: a bounded
	 * flush (VENTURE #728) has to see that the writer is moving.
	 */
	g_mutex_lock(&ledger_lock);
	ledger_pending--;
	ledger_completed++;
	g_cond_broadcast(&ledger_idle);
	g_mutex_unlock(&ledger_lock);
}

static gpointer
make_writer(
	gpointer data
){
	(void)data;

	/* One thread, exclusive: the queue's order is the write order. */
	return g_thread_pool_new(write_queued, NULL, 1, TRUE, NULL);
}

void
clawt_usage_ledger_record_queued(
	const gchar            *ledger_path,
	gint64                  usage_id,
	gint64                  recorded_at,
	const gchar            *room,
	const ClawtUsageOrigin *origin
){
	static GOnce once = G_ONCE_INIT;
	QueuedTag *tag;

	g_return_if_fail(ledger_path != NULL);
	g_return_if_fail(origin != NULL);

	ledger_writer = g_once(&once, make_writer, NULL);

	tag = g_new0(QueuedTag, 1);
	tag->ledger_path = g_strdup(ledger_path);
	tag->usage_id = usage_id;
	tag->recorded_at = recorded_at;
	tag->room = g_strdup(room);
	tag->origin = clawt_usage_origin_copy(origin);

	/*
	 * Count the tag before the pool can run it.  The writer decrements
	 * as soon as it finishes, and a decrement that wins the race turns
	 * the count over and clawt_usage_ledger_flush() never returns.
	 * A tag the pool refuses is counted back off: flush waits while the
	 * count is above zero, and clawt_daemon_stop() would otherwise wait
	 * for a write that is not coming.
	 */
	if (ledger_writer == NULL) {
		g_warning("usage: the ledger writer refused a tag for %s",
			  ledger_path);
		queued_tag_free(tag);
		return;
	}

	g_mutex_lock(&ledger_lock);
	ledger_pending++;
	g_mutex_unlock(&ledger_lock);

	if (!g_thread_pool_push(ledger_writer, tag, NULL)) {
		g_warning("usage: the ledger writer refused a tag for %s",
			  ledger_path);
		queued_tag_free(tag);
		g_mutex_lock(&ledger_lock);
		ledger_pending--;
		if (ledger_pending == 0)
			g_cond_broadcast(&ledger_idle);
		g_mutex_unlock(&ledger_lock);
	}
}

void
clawt_usage_ledger_flush(void)
{
	gint64 deadline;
	guint pending;

	g_mutex_lock(&ledger_lock);

	if (ledger_flush_limit_s == 0) {
		while (ledger_pending > 0)
			g_cond_wait(&ledger_idle, &ledger_lock);
		g_mutex_unlock(&ledger_lock);
		return;
	}

	/*
	 * Bounded (VENTURE #728).  Still stuck on the tag an earlier flush
	 * gave up on: no second wait for the same one.
	 */
	if (ledger_pending > 0 && ledger_gave_up &&
	    ledger_completed == ledger_gave_up_at) {
		g_mutex_unlock(&ledger_lock);
		return;
	}

	deadline = g_get_monotonic_time() +
	           (gint64)ledger_flush_limit_s * G_USEC_PER_SEC;

	while (ledger_pending > 0)
		if (!g_cond_wait_until(&ledger_idle, &ledger_lock, deadline))
			break;

	if (ledger_pending == 0) {
		ledger_gave_up = FALSE;
		g_mutex_unlock(&ledger_lock);
		return;
	}

	ledger_gave_up = TRUE;
	ledger_gave_up_at = ledger_completed;
	pending = ledger_pending;
	g_mutex_unlock(&ledger_lock);

	g_warning("usage: %u ledger tag%s still queued after %u s; not waiting "
	          "any longer -- %s, as in a crash", pending,
	          pending == 1 ? "" : "s", ledger_flush_limit_s,
	          pending == 1 ? "that turn stays untagged"
	                       : "those turns stay untagged");
}

void
clawt_usage_ledger_set_flush_limit(
	guint seconds
){
	g_mutex_lock(&ledger_lock);
	ledger_flush_limit_s = seconds;
	ledger_gave_up = FALSE;
	g_mutex_unlock(&ledger_lock);
}

void
clawt_usage_ledger_set_write_hook(
	GFunc    hook,
	gpointer user_data
){
	g_mutex_lock(&ledger_lock);
	ledger_write_hook = hook;
	ledger_write_hook_data = user_data;
	g_mutex_unlock(&ledger_lock);
}

void
clawt_usage_ledger_set_write_delay(
	guint milliseconds
){
	g_mutex_lock(&ledger_lock);
	ledger_delay_ms = milliseconds;
	g_mutex_unlock(&ledger_lock);
}

/* One row's tag, as the reader needs it. */
typedef struct {
	gchar  *label;
	gchar  *model;
	gchar **tags;
	gchar  *task_id;
	gchar  *room;
	gchar  *turn_id;
} Tag;

static void
tag_free(
	gpointer data
){
	Tag *tag = data;

	g_free(tag->label);
	g_free(tag->model);
	g_strfreev(tag->tags);
	g_free(tag->task_id);
	g_free(tag->room);
	g_free(tag->turn_id);
	g_free(tag);
}

/*
 * The tags for rows recorded at or after @since, by row id.
 *
 * A file that is not there is no tags and is not created: opening one
 * to answer a question about spending would leave a file behind every
 * agent that has never run, exactly as the libreclaw database reader
 * refuses to.
 */
static GHashTable *
read_tags(
	const gchar *ledger_path,
	gint64       since,
	GError     **error
){
	g_autoptr(GHashTable) tags = NULL;
	g_autofree gchar *sql = NULL;
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	gint rc;

	tags = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, tag_free);

	/* What is still queued for the writer belongs in the answer. */
	clawt_usage_ledger_flush();

	if (!g_file_test(ledger_path, G_FILE_TEST_EXISTS))
		return (GHashTable *)g_steal_pointer(&tags);

	if (sqlite3_open_v2(ledger_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "opening to read");
		sqlite3_close(db);
		return NULL;
	}

	sqlite3_busy_timeout(db, 2000);

	/* a file older than a column reads it as absent rather than failing */
	sql = g_strdup_printf("SELECT usage_id, origin_kind, origin_id, %s, %s, "
			      "%s, %s, %s FROM turn_origin WHERE recorded_at >= ?",
			      has_column(db, "model") ? "model" : "NULL",
			      has_column(db, "tags") ? "tags" : "NULL",
			      has_column(db, "task_id") ? "task_id" : "NULL",
			      has_column(db, "room") ? "room" : "NULL",
			      has_column(db, "turn_id") ? "turn_id" : "NULL");
	if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "preparing a read");
		sqlite3_close(db);
		return NULL;
	}

	sqlite3_bind_int64(stmt, 1, since);

	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		gint64 *key = g_new(gint64, 1);
		Tag *tag = g_new0(Tag, 1);
		ClawtUsageOriginKind kind = clawt_usage_origin_kind_from_nick(
			(const gchar *)sqlite3_column_text(stmt, 1));

		*key = sqlite3_column_int64(stmt, 0);
		tag->label = clawt_usage_origin_label(
			kind, (const gchar *)sqlite3_column_text(stmt, 2));
		tag->model = g_strdup((const gchar *)sqlite3_column_text(stmt, 3));
		tag->tags = clawt_usage_tag_set_parse(
			(const gchar *)sqlite3_column_text(stmt, 4));
		tag->task_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 5));
		tag->room = g_strdup((const gchar *)sqlite3_column_text(stmt, 6));
		tag->turn_id = g_strdup((const gchar *)sqlite3_column_text(stmt, 7));
		g_hash_table_replace(tags, key, tag);
	}

	if (rc != SQLITE_DONE) {
		set_sqlite_error(error, db, "reading");
		sqlite3_finalize(stmt);
		sqlite3_close(db);
		return NULL;
	}

	sqlite3_finalize(stmt);
	sqlite3_close(db);

	return (GHashTable *)g_steal_pointer(&tags);
}

/* ── Grouping ────────────────────────────────────────────────────── */

static const struct {
	const gchar *nick;
	const gchar *label;
} usage_groups[] = {
	{ "agent",  "Agent" },
	{ "model",  "Model" },
	{ "origin", "Origin" },
	{ "day",    "Day" },
	{ "tag",    "Tag" }
};

guint
clawt_usage_group_count(void)
{
	return G_N_ELEMENTS(usage_groups);
}

const gchar *
clawt_usage_group_nth(
	guint n
){
	return usage_groups[MIN(n, G_N_ELEMENTS(usage_groups) - 1)].nick;
}

const gchar *
clawt_usage_group_label(
	guint n
){
	return usage_groups[MIN(n, G_N_ELEMENTS(usage_groups) - 1)].label;
}

gint
clawt_usage_group_index(
	const gchar *nick
){
	guint i;

	for (i = 0; nick != NULL && i < G_N_ELEMENTS(usage_groups); i++)
		if (g_strcmp0(usage_groups[i].nick, nick) == 0)
			return (gint)i;

	return -1;
}

/*
 * The groupings that are not a single dimension, and so are not in the
 * *Group by* table above: tags per agent (0.84.0), and a second
 * dimension per day for the Spend page's trend (0.86.0).
 */
static const gchar *const usage_cross_groups[] = {
	"agent,tag", "day,tag", "day,agent", NULL
};

gboolean
clawt_usage_ledger_by_is_known(
	const gchar *by
){
	return clawt_usage_group_index(by) >= 0 ||
	       (by != NULL && g_strv_contains(usage_cross_groups, by));
}

gboolean
clawt_usage_ledger_by_reads_tags(
	const gchar *by
){
	return g_strcmp0(by, "tag") == 0 || g_strcmp0(by, "agent,tag") == 0 ||
	       g_strcmp0(by, "day,tag") == 0;
}

static gboolean
by_counts_tags(const gchar *by)
{
	return clawt_usage_ledger_by_reads_tags(by);
}

/* day,tag and day,agent: a `days` array beside the window's groups */
static gboolean
by_is_daily(const gchar *by)
{
	return g_strcmp0(by, "day,tag") == 0 || g_strcmp0(by, "day,agent") == 0;
}

static const gchar *
canonical_by(const gchar *by)
{
	guint i;

	for (i = 0; usage_cross_groups[i] != NULL; i++)
		if (g_strcmp0(by, usage_cross_groups[i]) == 0)
			return usage_cross_groups[i];
	if (clawt_usage_group_index(by) >= 0)
		return by;

	return "agent";
}

/* One group's running figures. */
typedef struct {
	gchar  *key;
	gint64  turns;
	gint64  unpriced_turns;
	gint64  input_tokens;
	gint64  output_tokens;
	gint64  cost_micros;
} Group;

static void
group_free(
	gpointer data
){
	Group *group = data;

	g_free(group->key);
	g_free(group);
}

/*
 * A key with its own total and a table of rows under it: an agent and
 * its tags, or a day and its tags or agents.  The total counts each turn
 * once; the rows may overlap (a turn is in each of its tags).
 */
typedef struct {
	gchar      *key;
	Group       total;
	GHashTable *tags;
} AgentBucket;

static void
agent_bucket_free(gpointer data)
{
	AgentBucket *bucket = data;

	g_hash_table_unref(bucket->tags);
	g_free(bucket->key);
	g_free(bucket);
}

typedef struct {
	gchar  *origin;
	gchar **tags;
} Rule;

static void
rule_free(
	gpointer data
){
	Rule *rule = data;

	g_free(rule->origin);
	g_strfreev(rule->tags);
	g_free(rule);
}

typedef struct {
	gchar  *id;
	gchar  *title;
	gchar  *prompt;
	gchar  *assignee;
	gchar  *task_origin;
	gchar  *parent_id;
	gchar **tags;
} NotedTask;

static void
noted_free(gpointer data)
{
	NotedTask *task = data;

	g_free(task->id);
	g_free(task->title);
	g_free(task->prompt);
	g_free(task->assignee);
	g_free(task->task_origin);
	g_free(task->parent_id);
	g_strfreev(task->tags);
	g_free(task);
}

struct _ClawtUsageLedger {
	GObject     parent_instance;
	gchar      *by;
	GHashTable *groups;
	GHashTable *tag_rows;
	GHashTable *agents;
	GHashTable *days;
	GPtrArray  *rules;
	GHashTable *tasks;
	gchar      *provenance;
	gboolean    work_rules;
	Group       total;
};

G_DEFINE_FINAL_TYPE(ClawtUsageLedger, clawt_usage_ledger, G_TYPE_OBJECT)

const gchar *
clawt_usage_ledger_get_by(
	ClawtUsageLedger *self
){
	g_return_val_if_fail(CLAWT_IS_USAGE_LEDGER(self), NULL);

	return self->by;
}

void
clawt_usage_ledger_add_tag_rule(
	ClawtUsageLedger   *self,
	const gchar        *origin,
	const gchar *const *tags
){
	Rule *rule;

	g_return_if_fail(CLAWT_IS_USAGE_LEDGER(self));
	g_return_if_fail(origin != NULL);

	rule = g_new0(Rule, 1);
	rule->origin = g_strdup(origin);
	rule->tags = clawt_usage_tag_set_new(tags);
	g_ptr_array_add(self->rules, rule);
}

void
clawt_usage_ledger_set_provenance(
	ClawtUsageLedger *self,
	const gchar      *path
){
	g_return_if_fail(CLAWT_IS_USAGE_LEDGER(self));

	g_free(self->provenance);
	self->provenance = g_strdup(path);
}

void
clawt_usage_ledger_set_work_rules(
	ClawtUsageLedger *self,
	gboolean          enabled
){
	g_return_if_fail(CLAWT_IS_USAGE_LEDGER(self));

	self->work_rules = enabled;
}

void
clawt_usage_ledger_note_task(
	ClawtUsageLedger   *self,
	const gchar        *id,
	const gchar        *title,
	const gchar        *prompt,
	const gchar        *assignee,
	const gchar        *task_origin,
	const gchar        *parent_id,
	const gchar *const *tags
){
	NotedTask *task;

	g_return_if_fail(CLAWT_IS_USAGE_LEDGER(self));
	g_return_if_fail(id != NULL);

	task = g_new0(NotedTask, 1);
	task->id = g_strdup(id);
	task->title = g_strdup(title);
	task->prompt = g_strdup(prompt);
	task->assignee = g_strdup(assignee);
	task->task_origin = g_strdup(task_origin);
	task->parent_id = g_strdup(parent_id);
	task->tags = clawt_usage_tag_set_new(tags);
	g_hash_table_replace(self->tasks, task->id, task);
}

static const gchar *
json_string(JsonObject *object, const gchar *name)
{
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;

	node = json_object_get_member(object, name);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	return json_node_get_string(node);
}

gboolean
clawt_usage_ledger_load_tasks(
	ClawtUsageLedger  *self,
	const gchar       *tasks_db,
	GError           **error
){
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;

	g_return_val_if_fail(CLAWT_IS_USAGE_LEDGER(self), FALSE);

	if (tasks_db == NULL || !g_file_test(tasks_db, G_FILE_TEST_EXISTS))
		return TRUE;

	if (sqlite3_open_v2(tasks_db, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", tasks_db,
			    db != NULL ? sqlite3_errmsg(db) : "cannot open");
		if (db != NULL)
			sqlite3_close(db);
		return FALSE;
	}

	sqlite3_busy_timeout(db, 2000);
	if (sqlite3_prepare_v2(db,
			       "SELECT id, title, assignee, origin, parent_id, data "
			       "FROM tasks", -1, &stmt, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", tasks_db, sqlite3_errmsg(db));
		sqlite3_close(db);
		return FALSE;
	}

	{
	gint rc;

	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		const gchar *id = (const gchar *)sqlite3_column_text(stmt, 0);
		const gchar *col_title = (const gchar *)sqlite3_column_text(stmt, 1);
		const gchar *col_assignee = (const gchar *)sqlite3_column_text(stmt, 2);
		const gchar *col_origin = (const gchar *)sqlite3_column_text(stmt, 3);
		const gchar *col_parent = (const gchar *)sqlite3_column_text(stmt, 4);
		const gchar *data = (const gchar *)sqlite3_column_text(stmt, 5);
		g_autoptr(JsonParser) parser = json_parser_new();
		JsonObject *object;
		JsonArray *tags;
		g_autoptr(GPtrArray) names = NULL;
		guint i;

		if (id == NULL)
			continue;

		object = NULL;
		if (data != NULL &&
		    json_parser_load_from_data(parser, data, -1, NULL) &&
		    JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
			object = json_node_get_object(json_parser_get_root(parser));

		tags = NULL;
		if (object != NULL && json_object_has_member(object, "tags") &&
		    JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, "tags")))
			tags = json_node_get_array(
				json_object_get_member(object, "tags"));

		names = g_ptr_array_new();
		for (i = 0; tags != NULL && i < json_array_get_length(tags); i++) {
			JsonNode *element = json_array_get_element(tags, i);

			if (element != NULL && JSON_NODE_HOLDS_VALUE(element) &&
			    json_node_get_value_type(element) == G_TYPE_STRING)
				g_ptr_array_add(names,
					(gpointer)json_node_get_string(element));
		}
		g_ptr_array_add(names, NULL);

		clawt_usage_ledger_note_task(
			self, id,
			is_set(col_title) ? col_title : json_string(object, "title"),
			json_string(object, "prompt"),
			is_set(col_assignee) ? col_assignee
					     : json_string(object, "assignee"),
			is_set(col_origin) ? col_origin
					   : json_string(object, "origin"),
			is_set(col_parent) ? col_parent
					   : json_string(object, "parent_id"),
			(const gchar *const *)names->pdata);
	}

	if (rc != SQLITE_DONE) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", tasks_db, sqlite3_errmsg(db));
		sqlite3_finalize(stmt);
		sqlite3_close(db);
		return FALSE;
	}
	}

	sqlite3_finalize(stmt);
	sqlite3_close(db);
	return TRUE;
}

static const gchar *const *
rule_tags_for(
	ClawtUsageLedger *self,
	const gchar      *origin_label
){
	guint i;

	for (i = 0; i < self->rules->len; i++) {
		Rule *rule = g_ptr_array_index(self->rules, i);

		if (g_pattern_match_simple(rule->origin, origin_label))
			return (const gchar *const *)rule->tags;
	}

	return NULL;
}

static Group *
group_in(
	GHashTable  *table,
	const gchar *key
){
	Group *group = g_hash_table_lookup(table, key);

	if (group == NULL) {
		group = g_new0(Group, 1);
		group->key = g_strdup(key);
		g_hash_table_insert(table, group->key, group);
	}

	return group;
}

ClawtUsageLedger *
clawt_usage_ledger_new(
	const gchar *by
){
	ClawtUsageLedger *self;

	self = g_object_new(CLAWT_TYPE_USAGE_LEDGER, NULL);
	self->by = g_strdup(canonical_by(by));

	/*
	 * Untagged is always a region, even at nothing, so the share nobody
	 * classified is never hidden.  Not for day,tag: its groups are a
	 * chart's series, and a series of nothing is a legend entry for a
	 * colour that is drawn nowhere.
	 */
	if (by_counts_tags(self->by) && !by_is_daily(self->by))
		group_in(self->groups, CLAWT_USAGE_UNTAGGED);

	return self;
}

static void
count_into(
	Group  *group,
	gint64  input_tokens,
	gint64  output_tokens,
	gint64  cost_micros
){
	group->turns += 1;
	group->input_tokens += MAX(input_tokens, 0);
	group->output_tokens += MAX(output_tokens, 0);

	/* counted, and kept out of the sum: unknown is never free */
	if (clawt_usage_turn_is_priced(cost_micros, input_tokens, output_tokens))
		group->cost_micros += cost_micros;
	else
		group->unpriced_turns += 1;
}

static AgentBucket *
bucket_in(
	GHashTable  *table,
	const gchar *key
){
	AgentBucket *bucket = g_hash_table_lookup(table, key);

	if (bucket == NULL) {
		bucket = g_new0(AgentBucket, 1);
		bucket->key = g_strdup(key);
		bucket->tags = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
						     group_free);
		g_hash_table_insert(table, bucket->key, bucket);
	}

	return bucket;
}

/* the person's day, not UTC's: "Tuesday" means their Tuesday */
static gchar *
day_key(
	gint64 recorded_at
){
	g_autoptr(GDateTime) at = g_date_time_new_from_unix_local(recorded_at);

	return (at != NULL) ? g_date_time_format(at, "%Y-%m-%d")
			    : g_strdup("(unknown)");
}

/*
 * One turn into its day and into the window's rows, for day,tag and
 * day,agent.  By tag it counts under each of its tags, or untagged, so
 * a day's rows (and the window's) overlap exactly as the tag rows do;
 * the day's total counts it once.
 */
static void
count_daily(
	ClawtUsageLedger    *self,
	const gchar         *agent_id,
	gint64               recorded_at,
	const gchar *const  *tags,
	gint64               input_tokens,
	gint64               output_tokens,
	gint64               cost_micros
){
	g_autofree gchar *day = day_key(recorded_at);
	AgentBucket *bucket = bucket_in(self->days, day);
	guint i;

	count_into(&bucket->total, input_tokens, output_tokens, cost_micros);

	if (g_strcmp0(self->by, "day,agent") == 0) {
		const gchar *id = is_set(agent_id) ? agent_id : "(unknown)";

		count_into(group_in(bucket->tags, id), input_tokens,
			   output_tokens, cost_micros);
		count_into(group_in(self->groups, id), input_tokens,
			   output_tokens, cost_micros);
		return;
	}

	if (tags == NULL || tags[0] == NULL) {
		count_into(group_in(bucket->tags, CLAWT_USAGE_UNTAGGED),
			   input_tokens, output_tokens, cost_micros);
		count_into(group_in(self->groups, CLAWT_USAGE_UNTAGGED),
			   input_tokens, output_tokens, cost_micros);
		return;
	}

	for (i = 0; tags[i] != NULL; i++) {
		count_into(group_in(bucket->tags, tags[i]), input_tokens,
			   output_tokens, cost_micros);
		count_into(group_in(self->groups, tags[i]), input_tokens,
			   output_tokens, cost_micros);
	}
}

static void
count_agent(
	ClawtUsageLedger    *self,
	const gchar         *agent_id,
	const gchar *const  *tags,
	gint64               input_tokens,
	gint64               output_tokens,
	gint64               cost_micros
){
	const gchar *id = is_set(agent_id) ? agent_id : "(unknown)";
	AgentBucket *bucket = bucket_in(self->agents, id);
	gboolean any = FALSE;
	guint i;

	count_into(&bucket->total, input_tokens, output_tokens, cost_micros);
	for (i = 0; tags != NULL && tags[i] != NULL; i++) {
		any = TRUE;
		count_into(group_in(bucket->tags, tags[i]), input_tokens,
			   output_tokens, cost_micros);
	}
	if (!any)
		count_into(group_in(bucket->tags, CLAWT_USAGE_UNTAGGED),
			   input_tokens, output_tokens, cost_micros);
}

void
clawt_usage_ledger_add_turn(
	ClawtUsageLedger *self,
	const gchar      *agent_id,
	gint64            recorded_at,
	const gchar      *model,
	const gchar      *origin_label,
	const gchar *const *tags,
	gint64            input_tokens,
	gint64            output_tokens,
	gint64            cost_micros
){
	g_autofree gchar *key = NULL;
	Group *group;

	g_return_if_fail(CLAWT_IS_USAGE_LEDGER(self));

	if (!is_set(origin_label))
		origin_label = clawt_usage_origin_kind_nick(CLAWT_USAGE_ORIGIN_UNKNOWN);

	if (by_counts_tags(self->by) && (tags == NULL || tags[0] == NULL))
		tags = rule_tags_for(self, origin_label);

	if (by_is_daily(self->by)) {
		count_daily(self, agent_id, recorded_at, tags, input_tokens,
			    output_tokens, cost_micros);
		count_into(&self->total, input_tokens, output_tokens, cost_micros);
		return;
	}

	if (by_counts_tags(self->by)) {
		guint i;

		key = clawt_usage_tag_set_label(tags);
		for (i = 0; tags != NULL && tags[i] != NULL; i++)
			count_into(group_in(self->tag_rows, tags[i]), input_tokens,
				   output_tokens, cost_micros);
		count_agent(self, agent_id, tags, input_tokens, output_tokens,
			    cost_micros);
	} else if (g_strcmp0(self->by, "model") == 0) {
		key = g_strdup(is_set(model) ? model : "(unknown)");
	} else if (g_strcmp0(self->by, "origin") == 0) {
		key = g_strdup(origin_label);
	} else if (g_strcmp0(self->by, "day") == 0) {
		key = day_key(recorded_at);
	} else {
		key = g_strdup(is_set(agent_id) ? agent_id : "(unknown)");
	}

	group = group_in(self->groups, key);

	count_into(group, input_tokens, output_tokens, cost_micros);
	count_into(&self->total, input_tokens, output_tokens, cost_micros);
}

/* One provenance answer, kept until the agent's turns are counted. */
typedef struct {
	gchar    *task;
	gboolean  ambiguous;
} ProvHit;

static void
prov_hit_free(
	gpointer data
){
	ProvHit *hit = data;

	g_free(hit->task);
	g_free(hit);
}

/*
 * The rows libreclaw stored.  The column order is lc_db_token_usage_new(),
 * the same list sqlite_query_token_usage() reads, so a libreclaw schema
 * change has to be copied here.  A file with no token_usage table is no
 * history: opening it through lc_database_open() used to create the table.
 */
static GPtrArray *
read_token_usage(const gchar *db_path, gint64 since, GError **error)
{
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	GPtrArray *rows;
	const gchar *sql;
	gint rc;

	if (!g_file_test(db_path, G_FILE_TEST_EXISTS))
		return g_ptr_array_new_with_free_func(
			(GDestroyNotify)lc_db_token_usage_free);

	if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", db_path,
			    db != NULL ? sqlite3_errmsg(db) : "cannot open");
		if (db != NULL)
			sqlite3_close(db);
		return NULL;
	}

	sqlite3_busy_timeout(db, 2000);
	sql = since > 0
		? "SELECT id, recorded_at, session_key, channel, room, provider, "
		  "model, input_tokens, output_tokens, cost_usd_micros "
		  "FROM token_usage WHERE recorded_at >= ? "
		  "ORDER BY recorded_at DESC"
		: "SELECT id, recorded_at, session_key, channel, room, provider, "
		  "model, input_tokens, output_tokens, cost_usd_micros "
		  "FROM token_usage ORDER BY recorded_at DESC";
	if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
		if (sqlite3_errcode(db) == SQLITE_ERROR &&
		    strstr(sqlite3_errmsg(db), "no such table") != NULL) {
			sqlite3_close(db);
			return g_ptr_array_new_with_free_func(
				(GDestroyNotify)lc_db_token_usage_free);
		}

		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", db_path, sqlite3_errmsg(db));
		sqlite3_close(db);
		return NULL;
	}

	if (since > 0)
		sqlite3_bind_int64(stmt, 1, since);

	rows = g_ptr_array_new_with_free_func((GDestroyNotify)lc_db_token_usage_free);
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
		g_ptr_array_add(rows, lc_db_token_usage_new(
			sqlite3_column_int64(stmt, 0),
			sqlite3_column_int64(stmt, 1),
			(const gchar *)sqlite3_column_text(stmt, 2),
			(const gchar *)sqlite3_column_text(stmt, 3),
			(const gchar *)sqlite3_column_text(stmt, 4),
			(const gchar *)sqlite3_column_text(stmt, 5),
			(const gchar *)sqlite3_column_text(stmt, 6),
			sqlite3_column_int64(stmt, 7),
			sqlite3_column_int64(stmt, 8),
			sqlite3_column_int64(stmt, 9)));

	if (rc != SQLITE_DONE) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			    "reading %s: %s", db_path, sqlite3_errmsg(db));
		sqlite3_finalize(stmt);
		sqlite3_close(db);
		g_ptr_array_unref(rows);
		return NULL;
	}

	sqlite3_finalize(stmt);
	sqlite3_close(db);
	return rows;
}

/* One of the agent's databases, read, with the tags in the ledger beside it. */
typedef struct {
	GHashTable *tags;
	GPtrArray  *rows;
	GHashTable *prov_hits;
} DatabaseRead;

static void
database_read_free(
	gpointer data
){
	DatabaseRead *read = data;

	g_clear_pointer(&read->tags, g_hash_table_unref);
	g_clear_pointer(&read->rows, g_ptr_array_unref);
	g_clear_pointer(&read->prov_hits, g_hash_table_unref);
	g_free(read);
}

/* %NULL with @error unset is a database that is not there: no history. */
static DatabaseRead *
read_database(
	ClawtUsageLedger *self,
	const gchar      *db_path,
	gint64            since,
	GError          **error
){
	g_autofree gchar *ledger_path = NULL;
	g_autoptr(GHashTable) tags = NULL;
	g_autoptr(GHashTable) prov_hits = NULL;
	DatabaseRead *read;
	GPtrArray *rows;
	guint i;

	ledger_path = clawt_usage_ledger_path_beside(db_path);

	if (!g_file_test(db_path, G_FILE_TEST_EXISTS))
		return NULL;

	tags = read_tags(ledger_path, since, error);
	if (tags == NULL)
		return NULL;

	rows = read_token_usage(db_path, since, error);
	if (rows == NULL)
		return NULL;

	/*
	 * Read every provenance task before any turn is counted.  A failure
	 * returns with this agent absent from the ledger: the daemon keeps
	 * the rest of the fleet, and a half-counted agent would look like a
	 * smaller bill.
	 */
	if (by_counts_tags(self->by) && self->provenance != NULL) {
		prov_hits = g_hash_table_new_full(g_str_hash, g_str_equal,
						   g_free, prov_hit_free);

		for (i = 0; i < rows->len; i++) {
			LcDbTokenUsage *row = g_ptr_array_index(rows, i);
			Tag *tag = g_hash_table_lookup(tags, &row->id);
			g_autoptr(GError) prov_error = NULL;
			gboolean ambiguous = FALSE;
			gchar *task;
			ProvHit *hit;

			if (tag == NULL ||
			    (tag->tags != NULL && tag->tags[0] != NULL) ||
			    is_set(tag->task_id) || !is_set(tag->turn_id) ||
			    g_hash_table_contains(prov_hits, tag->turn_id))
				continue;

			task = clawt_usage_provenance_task(self->provenance,
							   tag->turn_id,
							   &ambiguous,
							   &prov_error);
			if (prov_error != NULL) {
				g_propagate_error(error,
						  g_steal_pointer(&prov_error));
				g_ptr_array_unref(rows);
				return NULL;
			}

			hit = g_new0(ProvHit, 1);
			hit->task = task;
			hit->ambiguous = ambiguous;
			g_hash_table_insert(prov_hits, g_strdup(tag->turn_id), hit);
		}
	}

	read = g_new0(DatabaseRead, 1);
	read->tags = g_steal_pointer(&tags);
	read->rows = rows;
	read->prov_hits = g_steal_pointer(&prov_hits);
	return read;
}

static void
count_database(
	ClawtUsageLedger   *self,
	const gchar        *agent_id,
	const DatabaseRead *read
){
	GHashTable *tags = read->tags;
	GHashTable *prov_hits = read->prov_hits;
	GPtrArray *rows = read->rows;
	guint i;

	for (i = 0; i < rows->len; i++) {
		LcDbTokenUsage *row = g_ptr_array_index(rows, i);
		Tag *tag = g_hash_table_lookup(tags, &row->id);
		const gchar *model = row->model;
		const gchar *const *turn_tags = NULL;
		const gchar *origin_label = NULL;
		g_auto(GStrv) worked = NULL;
		gboolean by_tag = by_counts_tags(self->by);
		gboolean ambiguous = FALSE;

		if (!is_set(model) && tag != NULL)
			model = tag->model;

		if (tag != NULL)
			origin_label = tag->label;

		if (!by_tag) {
			turn_tags = tag != NULL ? (const gchar *const *)tag->tags
						: NULL;
		} else if (tag != NULL && tag->tags != NULL && tag->tags[0] != NULL) {
			turn_tags = (const gchar *const *)tag->tags;
		} else {
			const gchar *task_id = NULL;
			const gchar *room = NULL;
			NotedTask *noted = NULL;
			NotedTask *parent = NULL;
			ClawtUsageWork work;

			if (!is_set(origin_label))
				origin_label = clawt_usage_origin_kind_nick(
					CLAWT_USAGE_ORIGIN_UNKNOWN);

			if (tag != NULL && is_set(tag->task_id))
				task_id = tag->task_id;
			else if (prov_hits != NULL && tag != NULL &&
				 is_set(tag->turn_id)) {
				ProvHit *hit = g_hash_table_lookup(prov_hits,
								   tag->turn_id);

				if (hit != NULL) {
					ambiguous = hit->ambiguous;
					task_id = hit->task;
				}
			}

			if (is_set(task_id))
				noted = g_hash_table_lookup(self->tasks, task_id);

			if (tag != NULL && is_set(tag->room))
				room = tag->room;
			else
				room = row->room;

			if (noted != NULL && noted->tags != NULL &&
			    noted->tags[0] != NULL) {
				turn_tags = (const gchar *const *)noted->tags;
			} else if (rule_tags_for(self, origin_label) != NULL) {
				turn_tags = NULL;
			} else if (self->work_rules && !ambiguous) {
				memset(&work, 0, sizeof work);
				if (noted != NULL && is_set(noted->parent_id))
					parent = g_hash_table_lookup(self->tasks,
								     noted->parent_id);
				work.title = noted != NULL ? noted->title : NULL;
				work.prompt = noted != NULL ? noted->prompt : NULL;
				work.assignee = noted != NULL ? noted->assignee : NULL;
				work.agent_id = agent_id;
				work.origin_label = origin_label;
				work.room = room;
				work.task_origin = noted != NULL ? noted->task_origin
								: NULL;
				work.has_task = is_set(task_id);
				if (parent != NULL) {
					work.parent_title = parent->title;
					work.parent_prompt = parent->prompt;
					work.parent_assignee = parent->assignee;
					work.parent_task_origin = parent->task_origin;
				}
				worked = clawt_usage_work_tags(&work);
				turn_tags = (const gchar *const *)worked;
			}
		}

		clawt_usage_ledger_add_turn(self, agent_id, row->recorded_at, model,
					    tag != NULL ? tag->label : NULL,
					    turn_tags,
					    row->input_tokens, row->output_tokens,
					    row->cost_usd_micros);
	}
}

gboolean
clawt_usage_ledger_add_agent(
	ClawtUsageLedger *self,
	const gchar      *agent_id,
	const gchar      *state_dir,
	gint64            since,
	GError          **error
){
	g_autoptr(GPtrArray) paths = NULL;
	g_autoptr(GPtrArray) reads = NULL;
	guint i;

	g_return_val_if_fail(CLAWT_IS_USAGE_LEDGER(self), FALSE);
	g_return_val_if_fail(agent_id != NULL, FALSE);
	g_return_val_if_fail(state_dir != NULL, FALSE);

	paths = clawt_usage_database_paths(state_dir, error);
	if (paths == NULL)
		return FALSE;

	/* Every database read before any is counted, as for provenance above. */
	reads = g_ptr_array_new_with_free_func(database_read_free);
	for (i = 0; i < paths->len; i++) {
		g_autoptr(GError) local = NULL;
		DatabaseRead *read = read_database(self,
						   g_ptr_array_index(paths, i),
						   since, &local);

		if (local != NULL) {
			g_propagate_error(error, g_steal_pointer(&local));
			return FALSE;
		}
		if (read != NULL)
			g_ptr_array_add(reads, read);
	}

	for (i = 0; i < reads->len; i++)
		count_database(self, agent_id, g_ptr_array_index(reads, i));

	return TRUE;
}

static gint
group_by_cost(
	gconstpointer a,
	gconstpointer b
){
	const Group *x = *(const Group *const *)a;
	const Group *y = *(const Group *const *)b;

	if (x->cost_micros != y->cost_micros)
		return x->cost_micros > y->cost_micros ? -1 : 1;
	/* an all-unpriced group is not cheap, it is unknown: keep it in view */
	if (x->unpriced_turns != y->unpriced_turns)
		return x->unpriced_turns > y->unpriced_turns ? -1 : 1;
	return g_strcmp0(x->key, y->key);
}

static gint
group_by_key(
	gconstpointer a,
	gconstpointer b
){
	const Group *x = *(const Group *const *)a;
	const Group *y = *(const Group *const *)b;

	return g_strcmp0(x->key, y->key);
}

static void
add_figures(
	JsonBuilder *builder,
	const Group *group
){
	json_builder_set_member_name(builder, "turns");
	json_builder_add_int_value(builder, group->turns);
	json_builder_set_member_name(builder, "unpriced_turns");
	json_builder_add_int_value(builder, group->unpriced_turns);
	json_builder_set_member_name(builder, "input_tokens");
	json_builder_add_int_value(builder, group->input_tokens);
	json_builder_set_member_name(builder, "output_tokens");
	json_builder_add_int_value(builder, group->output_tokens);
	json_builder_set_member_name(builder, "cost_micros");
	json_builder_add_int_value(builder, group->cost_micros);
}

static void
add_groups(
	JsonBuilder  *builder,
	GHashTable   *table,
	GCompareFunc  order
){
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_hash_table_iter_init(&iter, table);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(sorted, value);

	g_ptr_array_sort(sorted, order);

	json_builder_begin_array(builder);
	for (i = 0; i < sorted->len; i++) {
		const Group *group = g_ptr_array_index(sorted, i);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "key");
		json_builder_add_string_value(builder, group->key);
		add_figures(builder, group);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
}

static gint
region_order(
	gconstpointer a,
	gconstpointer b
){
	const Group *x = *(const Group *const *)a;
	const Group *y = *(const Group *const *)b;
	gboolean x_untagged = g_strcmp0(x->key, CLAWT_USAGE_UNTAGGED) == 0;
	gboolean y_untagged = g_strcmp0(y->key, CLAWT_USAGE_UNTAGGED) == 0;

	if (x_untagged != y_untagged)
		return x_untagged ? 1 : -1;
	return group_by_cost(a, b);
}

static gint
bucket_by_cost(
	gconstpointer a,
	gconstpointer b
){
	const AgentBucket *x = *(const AgentBucket *const *)a;
	const AgentBucket *y = *(const AgentBucket *const *)b;

	if (x->total.cost_micros != y->total.cost_micros)
		return x->total.cost_micros > y->total.cost_micros ? -1 : 1;
	if (x->total.unpriced_turns != y->total.unpriced_turns)
		return x->total.unpriced_turns > y->total.unpriced_turns ? -1 : 1;
	return g_strcmp0(x->key, y->key);
}

static gint
bucket_by_key(
	gconstpointer a,
	gconstpointer b
){
	const AgentBucket *x = *(const AgentBucket *const *)a;
	const AgentBucket *y = *(const AgentBucket *const *)b;

	return g_strcmp0(x->key, y->key);
}

/* day,tag and day,agent: each day oldest first, its rows most spent first */
static void
add_days(
	JsonBuilder *builder,
	GHashTable  *table
){
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_hash_table_iter_init(&iter, table);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(sorted, value);

	g_ptr_array_sort(sorted, bucket_by_key);

	json_builder_begin_array(builder);
	for (i = 0; i < sorted->len; i++) {
		const AgentBucket *bucket = g_ptr_array_index(sorted, i);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "key");
		json_builder_add_string_value(builder, bucket->key);
		json_builder_set_member_name(builder, "total");
		json_builder_begin_object(builder);
		add_figures(builder, &bucket->total);
		json_builder_end_object(builder);
		json_builder_set_member_name(builder, "groups");
		add_groups(builder, bucket->tags, group_by_cost);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
}

static void
add_agents(
	JsonBuilder *builder,
	GHashTable  *table
){
	g_autoptr(GPtrArray) sorted = g_ptr_array_new();
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_hash_table_iter_init(&iter, table);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_ptr_array_add(sorted, value);

	g_ptr_array_sort(sorted, bucket_by_cost);

	json_builder_begin_array(builder);
	for (i = 0; i < sorted->len; i++) {
		const AgentBucket *bucket = g_ptr_array_index(sorted, i);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "key");
		json_builder_add_string_value(builder, bucket->key);
		add_figures(builder, &bucket->total);
		json_builder_set_member_name(builder, "tags");
		add_groups(builder, bucket->tags, region_order);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
}

JsonNode *
clawt_usage_ledger_to_json(
	ClawtUsageLedger *self
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	gboolean by_tag;
	GCompareFunc order;

	g_return_val_if_fail(CLAWT_IS_USAGE_LEDGER(self), NULL);

	by_tag = by_counts_tags(self->by) && !by_is_daily(self->by);

	/*
	 * A calendar reads oldest first; everything else, most spent first.
	 * day,tag and day,agent are the window's series, most spent first,
	 * untagged among them by what it cost; their days follow.
	 */
	if (g_strcmp0(self->by, "day") == 0)
		order = group_by_key;
	else if (by_tag)
		order = region_order;
	else
		order = group_by_cost;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "by");
	json_builder_add_string_value(builder, self->by);
	json_builder_set_member_name(builder, "groups");
	add_groups(builder, self->groups, order);

	if (by_tag) {
		json_builder_set_member_name(builder, "tags");
		add_groups(builder, self->tag_rows, group_by_cost);
		json_builder_set_member_name(builder, "agents");
		add_agents(builder, self->agents);
	}

	if (by_is_daily(self->by)) {
		json_builder_set_member_name(builder, "days");
		add_days(builder, self->days);
	}

	json_builder_set_member_name(builder, "total");
	json_builder_begin_object(builder);
	add_figures(builder, &self->total);
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

static void
clawt_usage_ledger_finalize(
	GObject *object
){
	ClawtUsageLedger *self = CLAWT_USAGE_LEDGER(object);

	g_clear_pointer(&self->by, g_free);
	g_clear_pointer(&self->groups, g_hash_table_unref);
	g_clear_pointer(&self->tag_rows, g_hash_table_unref);
	g_clear_pointer(&self->agents, g_hash_table_unref);
	g_clear_pointer(&self->days, g_hash_table_unref);
	g_clear_pointer(&self->rules, g_ptr_array_unref);
	g_clear_pointer(&self->tasks, g_hash_table_unref);
	g_clear_pointer(&self->provenance, g_free);

	G_OBJECT_CLASS(clawt_usage_ledger_parent_class)->finalize(object);
}

static void
clawt_usage_ledger_class_init(
	ClawtUsageLedgerClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = clawt_usage_ledger_finalize;
}

static void
clawt_usage_ledger_init(
	ClawtUsageLedger *self
){
	/* the Group owns its key; the table borrows it */
	self->groups = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
					     group_free);
	self->tag_rows = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
					       group_free);
	self->agents = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
					     agent_bucket_free);
	self->days = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
					   agent_bucket_free);
	self->rules = g_ptr_array_new_with_free_func(rule_free);
	self->tasks = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
					   noted_free);
}

/* ── The reply, as every client reads it ─────────────────────────── */

JsonNode *
clawt_usage_ledger_payload(
	gint64       since,
	const gchar *by,
	const gchar *agent
){
	g_autoptr(JsonBuilder) builder = json_builder_new();

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "since");
	json_builder_add_int_value(builder, since);
	json_builder_set_member_name(builder, "by");
	json_builder_add_string_value(builder, canonical_by(by));
	if (is_set(agent)) {
		json_builder_set_member_name(builder, "agent");
		json_builder_add_string_value(builder, agent);
	}
	json_builder_end_object(builder);

	return json_builder_get_root(builder);
}

/* A member that is an array, or NULL -- a type check is not a pointer check */
static JsonArray *
member_array(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;
	node = json_object_get_member(object, name);
	return JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static JsonObject *
member_object(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, name))
		return NULL;
	node = json_object_get_member(object, name);
	return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

gchar *
clawt_usage_ledger_cost_label(
	JsonObject *group
){
	gint64 turns = clawt_ipc_payload_int(group, "turns", 0);
	gint64 unpriced = clawt_ipc_payload_int(group, "unpriced_turns", 0);

	if (unpriced > 0 && unpriced >= turns)
		return g_strdup("unpriced");

	return clawt_usage_format_cost(clawt_ipc_payload_int(group, "cost_micros", 0));
}

gchar *
clawt_usage_grouped_digits(
	gint64 value
){
	g_autofree gchar *plain = g_strdup_printf("%" G_GINT64_FORMAT, ABS(value));
	GString *out = g_string_new(value < 0 ? "-" : "");
	gsize len = strlen(plain);
	gsize i;

	for (i = 0; i < len; i++) {
		if (i > 0 && (len - i) % 3 == 0)
			g_string_append_c(out, ',');
		g_string_append_c(out, plain[i]);
	}

	return g_string_free(out, FALSE);
}

gchar *
clawt_usage_ledger_row_subtitle(
	JsonObject *group
){
	gint64 turns = clawt_ipc_payload_int(group, "turns", 0);
	gint64 unpriced = clawt_ipc_payload_int(group, "unpriced_turns", 0);
	g_autofree gchar *out_tokens = clawt_usage_grouped_digits(
		clawt_ipc_payload_int(group, "output_tokens", 0));
	GString *out = g_string_new(NULL);

	g_string_append_printf(out, "%" G_GINT64_FORMAT " turn%s", turns,
			       turns == 1 ? "" : "s");
	if (unpriced > 0)
		g_string_append_printf(out, " \xc2\xb7 %" G_GINT64_FORMAT " unpriced",
				       unpriced);
	g_string_append_printf(out, " \xc2\xb7 %s tokens out", out_tokens);

	return g_string_free(out, FALSE);
}

gchar *
clawt_usage_ledger_unpriced_line(
	JsonObject *reply
){
	gint64 unpriced = clawt_ipc_payload_int(member_object(reply, "total"),
						"unpriced_turns", 0);

	if (unpriced <= 0)
		return NULL;

	return g_strdup_printf("%" G_GINT64_FORMAT " turn%s no recorded price and "
			       "%s not in the total -- unknown, not free",
			       unpriced, unpriced == 1 ? " has" : "s have",
			       unpriced == 1 ? "is" : "are");
}

gchar *
clawt_usage_ledger_media_line(
	JsonObject *reply
){
	JsonObject *media = member_object(reply, "media");
	gint64 calls = clawt_ipc_payload_int(media, "calls", 0);
	gint64 micros = clawt_ipc_payload_int(media, "micro_usd", 0);
	gint64 unpriced = clawt_ipc_payload_int(media, "unpriced_credits", 0);

	if (calls <= 0)
		return NULL;

	if (unpriced > 0)
		return g_strdup_printf("Paid media: $%.2f over %" G_GINT64_FORMAT
				       " call%s, on top of the total, and %"
				       G_GINT64_FORMAT " Meshy credits with no dollar "
				       "price set (orchestration.meshy_credit_micros)",
				       (gdouble)micros / 1e6, calls,
				       calls == 1 ? "" : "s", unpriced);

	return g_strdup_printf("Paid media: $%.2f over %" G_GINT64_FORMAT
			       " call%s, on top of the total",
			       (gdouble)micros / 1e6, calls, calls == 1 ? "" : "s");
}

gchar *
clawt_usage_ledger_notes(
	JsonObject *reply
){
	g_autofree gchar *unpriced = clawt_usage_ledger_unpriced_line(reply);
	g_autofree gchar *media = clawt_usage_ledger_media_line(reply);

	if (unpriced != NULL && media != NULL)
		return g_strdup_printf("%s\n%s", unpriced, media);
	if (unpriced != NULL)
		return g_steal_pointer(&unpriced);

	return g_steal_pointer(&media);
}

gchar *
clawt_usage_csv_cell(
	const gchar *value
){
	GString *cell;
	gboolean quote;
	const gchar *p;
	gsize len;

	if (value == NULL)
		value = "";

	cell = g_string_new(NULL);

	/*
	 * A spreadsheet evaluates a cell that opens like a formula, and a
	 * model name, a routine id or a channel is text somebody else chose.
	 * The apostrophe is what every spreadsheet reads as "this is text".
	 */
	if (strchr("=+-@\t\r", value[0]) != NULL && value[0] != '\0')
		g_string_append_c(cell, '\'');
	g_string_append(cell, value);

	len = strlen(value);
	quote = strpbrk(value, ",\"\r\n") != NULL ||
		(len > 0 && (value[0] == ' ' || value[len - 1] == ' '));

	if (!quote)
		return g_string_free(cell, FALSE);

	{
		GString *quoted = g_string_new("\"");

		for (p = cell->str; *p != '\0'; p++) {
			if (*p == '"')
				g_string_append_c(quoted, '"');
			g_string_append_c(quoted, *p);
		}
		g_string_append_c(quoted, '"');
		g_string_free(cell, TRUE);

		return g_string_free(quoted, FALSE);
	}
}

/* micro-dollars as a plain decimal, without a float's rounding */
static gchar *
dollars_exact(
	gint64 micros
){
	gint64 whole = ABS(micros) / 1000000;
	gint64 frac = ABS(micros) % 1000000;

	return g_strdup_printf("%s%" G_GINT64_FORMAT ".%06" G_GINT64_FORMAT,
			       micros < 0 ? "-" : "", whole, frac);
}

static void
csv_figures(
	GString    *out,
	JsonObject *group
){
	gint64 turns = clawt_ipc_payload_int(group, "turns", 0);
	gint64 unpriced = clawt_ipc_payload_int(group, "unpriced_turns", 0);
	gboolean wholly_unpriced = unpriced > 0 && unpriced >= turns;
	g_autofree gchar *cost = wholly_unpriced
		? g_strdup("")
		: dollars_exact(clawt_ipc_payload_int(group, "cost_micros", 0));

	g_string_append_printf(out, ",%" G_GINT64_FORMAT ",%" G_GINT64_FORMAT
			       ",%" G_GINT64_FORMAT ",%" G_GINT64_FORMAT ",%s\r\n",
			       turns, unpriced,
			       clawt_ipc_payload_int(group, "input_tokens", 0),
			       clawt_ipc_payload_int(group, "output_tokens", 0),
			       cost);
}

gchar *
clawt_usage_ledger_csv(
	JsonObject *reply
){
	JsonArray *groups = member_array(reply, "groups");
	const gchar *by = clawt_ipc_payload_string(reply, "by");
	GString *out = g_string_new(NULL);
	g_autofree gchar *head = NULL;
	guint i;

	if (g_strcmp0(by, "agent,tag") == 0) {
		JsonArray *agents = member_array(reply, "agents");

		g_string_append(out, "bot,tag,turns,unpriced_turns,input_tokens,"
				"output_tokens,cost_usd\r\n");
		for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
			JsonObject *agent = json_array_get_object_element(agents, i);
			JsonArray *tags = member_array(agent, "tags");
			g_autofree gchar *bot = clawt_usage_csv_cell(
				clawt_ipc_payload_string(agent, "key"));
			guint t;

			for (t = 0; tags != NULL && t < json_array_get_length(tags);
			     t++) {
				JsonObject *tag = json_array_get_object_element(tags, t);
				g_autofree gchar *name = clawt_usage_csv_cell(
					clawt_ipc_payload_string(tag, "key"));

				g_string_append(out, bot);
				g_string_append_c(out, ',');
				g_string_append(out, name);
				csv_figures(out, tag);
			}
		}

		return g_string_free(out, FALSE);
	}

	/* day,tag and day,agent: a line per day per series */
	if (by_is_daily(by)) {
		JsonArray *days = member_array(reply, "days");

		g_string_append_printf(out, "day,%s,turns,unpriced_turns,"
				       "input_tokens,output_tokens,cost_usd\r\n",
				       g_strcmp0(by, "day,tag") == 0 ? "tag" : "agent");
		for (i = 0; days != NULL && i < json_array_get_length(days); i++) {
			JsonObject *day = json_array_get_object_element(days, i);
			JsonArray *rows = member_array(day, "groups");
			g_autofree gchar *date = clawt_usage_csv_cell(
				clawt_ipc_payload_string(day, "key"));
			guint r;

			for (r = 0; rows != NULL && r < json_array_get_length(rows);
			     r++) {
				JsonObject *row = json_array_get_object_element(rows, r);
				g_autofree gchar *name = clawt_usage_csv_cell(
					clawt_ipc_payload_string(row, "key"));

				g_string_append(out, date);
				g_string_append_c(out, ',');
				g_string_append(out, name);
				csv_figures(out, row);
			}
		}

		return g_string_free(out, FALSE);
	}

	head = clawt_usage_csv_cell(clawt_usage_group_index(by) >= 0 ? by : "agent");

	g_string_append_printf(out, "%s,turns,unpriced_turns,input_tokens,"
			       "output_tokens,cost_usd\r\n", head);

	for (i = 0; groups != NULL && i < json_array_get_length(groups); i++) {
		JsonObject *group = json_array_get_object_element(groups, i);
		g_autofree gchar *key = clawt_usage_csv_cell(
			clawt_ipc_payload_string(group, "key"));

		g_string_append(out, key);
		csv_figures(out, group);
	}

	return g_string_free(out, FALSE);
}

static void
table_row(
	GString     *out,
	const gchar *key,
	JsonObject  *group
){
	g_autofree gchar *cost = clawt_usage_ledger_cost_label(group);

	g_string_append_printf(out, "%-28s %8" G_GINT64_FORMAT " %9" G_GINT64_FORMAT
			       " %12" G_GINT64_FORMAT " %12" G_GINT64_FORMAT " %12s\n",
			       key,
			       clawt_ipc_payload_int(group, "turns", 0),
			       clawt_ipc_payload_int(group, "unpriced_turns", 0),
			       clawt_ipc_payload_int(group, "input_tokens", 0),
			       clawt_ipc_payload_int(group, "output_tokens", 0),
			       cost);
}

static void
table_heading(
	GString     *out,
	const gchar *name
){
	g_autofree gchar *heading = g_ascii_strup(name, -1);

	g_string_append_printf(out, "%-28s %8s %9s %12s %12s %12s\n", heading,
			       "TURNS", "UNPRICED", "IN", "OUT", "COST");
}

static void
table_rows(
	GString     *out,
	JsonArray   *rows,
	const gchar *skip
){
	guint i;

	for (i = 0; rows != NULL && i < json_array_get_length(rows); i++) {
		JsonObject *row = json_array_get_object_element(rows, i);
		const gchar *key = clawt_ipc_payload_string(row, "key");

		if (g_strcmp0(key, skip) != 0)
			table_row(out, key != NULL ? key : "?", row);
	}
}

static void
agent_tag_table(
	GString    *out,
	JsonObject *reply
){
	JsonArray *agents = member_array(reply, "agents");
	guint i;

	table_heading(out, "bot");
	for (i = 0; agents != NULL && i < json_array_get_length(agents); i++) {
		JsonObject *agent = json_array_get_object_element(agents, i);
		JsonArray *tags = member_array(agent, "tags");
		const gchar *key = clawt_ipc_payload_string(agent, "key");
		guint t;

		table_row(out, key != NULL ? key : "?", agent);
		for (t = 0; tags != NULL && t < json_array_get_length(tags); t++) {
			JsonObject *tag = json_array_get_object_element(tags, t);
			const gchar *name = clawt_ipc_payload_string(tag, "key");
			g_autofree gchar *line = g_strdup_printf("  %s",
				name != NULL ? name : "?");

			table_row(out, line, tag);
		}
	}
	g_string_append(out, "(a tag line counts the whole turn, so a bot's tag "
			"lines overlap; the bot row is the turn once)\n");
}

/* day,tag and day,agent: each day once, then its series under it */
static void
daily_table(
	GString    *out,
	JsonObject *reply
){
	JsonArray *days = member_array(reply, "days");
	const gchar *by = clawt_ipc_payload_string(reply, "by");
	guint i;

	table_heading(out, "day");
	for (i = 0; days != NULL && i < json_array_get_length(days); i++) {
		JsonObject *day = json_array_get_object_element(days, i);
		JsonArray *rows = member_array(day, "groups");
		const gchar *key = clawt_ipc_payload_string(day, "key");
		guint r;

		table_row(out, key != NULL ? key : "?", member_object(day, "total"));
		for (r = 0; rows != NULL && r < json_array_get_length(rows); r++) {
			JsonObject *row = json_array_get_object_element(rows, r);
			const gchar *name = clawt_ipc_payload_string(row, "key");
			g_autofree gchar *line = g_strdup_printf("  %s",
				name != NULL ? name : "?");

			table_row(out, line, row);
		}
	}
	if (g_strcmp0(by, "day,tag") == 0)
		g_string_append(out, "(a tag line counts the whole turn, so a day's "
				"tag lines overlap; the day row is the turn once)\n");
}

static void
tag_table(
	GString    *out,
	JsonObject *reply
){
	JsonArray *groups = member_array(reply, "groups");
	guint i;

	table_heading(out, "tag");
	table_rows(out, member_array(reply, "tags"), NULL);
	g_string_append(out, "(a turn counts under every tag it has, so these "
			"rows overlap and do not add up to the total)\n\n");

	table_heading(out, "tags");
	table_rows(out, groups, CLAWT_USAGE_UNTAGGED);
	g_string_append_c(out, '\n');

	for (i = 0; groups != NULL && i < json_array_get_length(groups); i++) {
		JsonObject *group = json_array_get_object_element(groups, i);

		if (g_strcmp0(clawt_ipc_payload_string(group, "key"),
			      CLAWT_USAGE_UNTAGGED) == 0)
			table_row(out, CLAWT_USAGE_UNTAGGED, group);
	}
}

gchar *
clawt_usage_ledger_table(
	JsonObject *reply
){
	JsonObject *total = member_object(reply, "total");
	const gchar *by = clawt_ipc_payload_string(reply, "by");
	GString *out = g_string_new(NULL);
	g_autofree gchar *notes = NULL;

	if (!clawt_usage_ledger_by_is_known(by))
		by = "agent";

	if (clawt_ipc_payload_int(total, "turns", 0) == 0) {
		table_heading(out, g_strcmp0(by, "agent,tag") == 0 ? "bot"
				   : by_is_daily(by) ? "day" : by);
		g_string_append(out, "(nothing recorded)\n");
		return g_string_free(out, FALSE);
	}

	if (g_strcmp0(by, "agent,tag") == 0) {
		agent_tag_table(out, reply);
	} else if (by_is_daily(by)) {
		daily_table(out, reply);
	} else if (g_strcmp0(by, "tag") == 0) {
		tag_table(out, reply);
	} else {
		table_heading(out, by);
		table_rows(out, member_array(reply, "groups"), NULL);
	}

	table_row(out, "total", total);

	notes = clawt_usage_ledger_notes(reply);
	if (notes != NULL)
		g_string_append_printf(out, "\n%s.\n", notes);

	return g_string_free(out, FALSE);
}

gchar *
clawt_usage_ledger_csv_name(
	JsonObject *reply,
	gint64      now
){
	const gchar *by = clawt_ipc_payload_string(reply, "by");
	const gchar *nick = g_strcmp0(by, "agent,tag") == 0 ? "agent-tag"
		: g_strcmp0(by, "day,tag") == 0 ? "day-tag"
		: g_strcmp0(by, "day,agent") == 0 ? "day-agent"
		: clawt_usage_group_nth((guint)MAX(clawt_usage_group_index(by), 0));
	g_autoptr(GDateTime) at = g_date_time_new_from_unix_local(now);
	g_autofree gchar *date = (at != NULL) ? g_date_time_format(at, "%Y-%m-%d")
					      : g_strdup("export");

	return g_strdup_printf("clawtilla-spending-by-%s-%s.csv", nick, date);
}
