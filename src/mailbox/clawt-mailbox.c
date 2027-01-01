/*
 * clawt-mailbox.c - An agent's durable message queue
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "mailbox/clawt-mailbox.h"
#include "mailbox/clawt-mailbox-private.h"
#include "clawt-store-writer.h"

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

enum {
    SIGNAL_ITEM_ADDED,
    SIGNAL_ITEM_LEASED,
    SIGNAL_ITEM_ACKED,
    SIGNAL_ITEM_DEAD_LETTERED,
    SIGNAL_DEPTH_CHANGED,
    SIGNAL_OPENED,
    SIGNAL_ITEMS_DUE,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

/*
 * The mailbox file, as the store writer holds it (VENTURE #361).
 *
 * Touched only on the writer thread once the mailbox is open: the jobs
 * that write through it and the one that closes it run there, in the
 * order they were pushed, so nothing is written after the close.
 * @fail_writes is the one exception: a test hook, set from the caller's
 * thread and read atomically on the writer.
 */
typedef struct {
    sqlite3 *db;
    gchar   *agent_id;
    gint     fail_writes;
} MailboxFile;

/*
 * The files whose close is still queued on the writer (VENTURE #416):
 * expanded path -> how many closes.  A mailbox going away no longer
 * waits for the writer to reach its close, so for a moment its file is
 * still open there with writes ahead of the close.  A mailbox opened on
 * the writer (clawt_mailbox_new_deferred()) is ordered behind those
 * writes anyway; one opened on the calling thread (clawt_mailbox_new())
 * would read the file before they land, so it asks this table and
 * waits for the writer only when the same file is still closing --
 * an agent removed and added again at once, never a delivery.
 */
static GMutex      closing_lock;
static GHashTable *closing_paths;

/* The close job's data: the file, and the path it is closing for. */
typedef struct {
    MailboxFile *file;
    gchar       *path;
} MailboxClose;

static void
closing_note(
	const gchar *path
){
	guint count;

	g_mutex_lock(&closing_lock);
	if (closing_paths == NULL)
		closing_paths = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                      g_free, NULL);
	count = GPOINTER_TO_UINT(g_hash_table_lookup(closing_paths, path));
	g_hash_table_replace(closing_paths, g_strdup(path),
	                     GUINT_TO_POINTER(count + 1));
	g_mutex_unlock(&closing_lock);
}

static void
closing_done(
	const gchar *path
){
	guint count;

	g_mutex_lock(&closing_lock);
	count = (closing_paths != NULL)
		? GPOINTER_TO_UINT(g_hash_table_lookup(closing_paths, path)) : 0;
	if (count <= 1) {
		if (closing_paths != NULL)
			g_hash_table_remove(closing_paths, path);
	} else {
		g_hash_table_replace(closing_paths, g_strdup(path),
		                     GUINT_TO_POINTER(count - 1));
	}
	g_mutex_unlock(&closing_lock);
}

static gboolean
closing_pending(
	const gchar *path
){
	gboolean pending;

	g_mutex_lock(&closing_lock);
	pending = closing_paths != NULL &&
	          g_hash_table_contains(closing_paths, path);
	g_mutex_unlock(&closing_lock);

	return pending;
}

/*
 * Held posts (VENTURE #361 follow-up): see clawt-mailbox-private.h.
 *
 * One entry per post the file does not have yet.  The writer thread sets
 * @state when the post's write job has run; the main context, when that
 * news arrives, takes the entry out, releases or rolls back the item and
 * answers @waiters.  Shared by the mailbox and the jobs in flight, with
 * its own lock and reference count, so a job that lands after the
 * mailbox has gone still has somewhere to say how it went.
 */
typedef enum {
	HELD_WAITING,
	HELD_LANDED,
	HELD_REFUSED
} HeldState;

typedef struct {
	HeldState  state;
	gchar     *error;     /* why the file refused it, when it did */
	GSList    *waiters;   /* GTask *, owned; answered on the main context */
} HeldPost;

typedef struct {
	gint        ref_count;
	GMutex      lock;
	GHashTable *posts;    /* item id -> HeldPost * */
} HeldTable;

struct _ClawtMailbox {
    GObject parent_instance;

    gchar   *agent_id;
    gchar   *db_path;

    /*
     * What every read and write on the caller's thread goes to.  For a
     * mailbox with a file of its own, an in-memory copy of it, loaded
     * when the mailbox opens; the writes made to the copy are replayed
     * on the file by the store writer (see "The copy and the file"
     * below).  For an in-memory mailbox, the only database there is.
     */
    sqlite3 *db;

    MailboxFile *file;    /* NULL for an in-memory mailbox */
    GPtrArray   *batch;   /* expanded SQL written since the last commit */

    /*
     * Posts the file does not have yet, and the context their news comes
     * back to: the one the mailbox was opened on (the daemon's).
     */
    HeldTable    *held;
    GMainContext *context;

    /*
     * A mailbox opened with clawt_mailbox_new_deferred() (VENTURE #416):
     * its file is opened, migrated and read on the store writer, and
     * until that lands the copy holds only what was written to it since.
     * @writes_pushed counts the commits sent to the file, so a snapshot
     * of the file can tell whether the copy moved on while it was taken.
     */
    gboolean      loading;
    gboolean      unopened;    /* its file would not open: takes nothing */
    gint          writes_pushed;

    guint               max_depth;
    ClawtOverflowPolicy overflow;
    guint               max_attempts;
    guint               lease_seconds;
    guint               backoff_seconds;
    guint               default_ttl_seconds;

    /*
     * When an item made pending again falls due, on @context, and the
     * time it was armed for (seconds; VENTURE #755).
     */
    GSource            *due_source;
    gint64              due_at;
};

G_DEFINE_FINAL_TYPE(ClawtMailbox, clawt_mailbox, G_TYPE_OBJECT)

/*
 * The schema.
 *
 * One index, on (state, priority, created_at), because that is exactly the
 * ordering every read uses: pending items, highest band first, oldest
 * first within a band.  The id sorts by time already, so created_at is
 * there for readability rather than necessity.
 */
static const gchar *SCHEMA_SQL =
    "PRAGMA journal_mode=WAL;"
    "PRAGMA synchronous=NORMAL;"
    "CREATE TABLE IF NOT EXISTS items ("
    "  id TEXT PRIMARY KEY,"
    "  sender TEXT,"
    "  recipient TEXT,"
    "  body TEXT NOT NULL,"
    "  room TEXT,"
    "  task_id TEXT,"
    "  reply_to TEXT,"
	"  request_room TEXT,"
	"  request_origin TEXT,"
	"  request_task TEXT,"
    "  model TEXT,"
    "  subject TEXT,"
    "  idempotency_key TEXT,"
    "  last_error TEXT,"
    "  priority INTEGER NOT NULL DEFAULT 1,"
    "  state INTEGER NOT NULL DEFAULT 0,"
    "  depth INTEGER NOT NULL DEFAULT 0,"
    "  attempts INTEGER NOT NULL DEFAULT 0,"
    "  invites_reply INTEGER NOT NULL DEFAULT 1,"
	"  composed INTEGER NOT NULL DEFAULT 0,"
	"  one_way INTEGER NOT NULL DEFAULT 0,"
	"  consult INTEGER NOT NULL DEFAULT 0,"
	"  room_round INTEGER NOT NULL DEFAULT 0,"
	"  chain TEXT,"
	"  message_id TEXT,"
	"  operator_typed INTEGER NOT NULL DEFAULT 0,"
	"  stuck_since INTEGER NOT NULL DEFAULT 0,"
	"  review_of INTEGER NOT NULL DEFAULT 0,"
	"  brief INTEGER NOT NULL DEFAULT 0,"
	"  to_forward INTEGER NOT NULL DEFAULT 0,"
    "  created_at INTEGER NOT NULL,"
    "  not_before INTEGER NOT NULL DEFAULT 0,"
    "  expires_at INTEGER NOT NULL DEFAULT 0,"
    "  lease_expires_at INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_delivery"
    "  ON items(state, priority DESC, created_at ASC);"
    "CREATE INDEX IF NOT EXISTS idx_expiry ON items(expires_at);"
    /*
     * Unique only where a key was actually given.  A plain UNIQUE column
     * would make every keyless item collide with every other, since SQLite
     * treats NULLs as distinct but an empty string as equal.
     */
    "CREATE UNIQUE INDEX IF NOT EXISTS idx_idempotency"
    "  ON items(idempotency_key) WHERE idempotency_key IS NOT NULL;"
	/*
	 * The turn records: one row per delivery the agent was handed and
	 * has not finished, and the items it carried.  In this file rather
	 * than in memory because the question they answer -- "was this turn
	 * cut, and had it already acted outward?" -- is asked by the *next*
	 * daemon as often as by this one.  See clawt_mailbox_turn_open().
	 */
	"CREATE TABLE IF NOT EXISTS turns ("
	"  id INTEGER PRIMARY KEY AUTOINCREMENT,"
	"  room TEXT,"
	"  replays INTEGER NOT NULL DEFAULT 0,"
	"  outward TEXT,"
	"  opened_at INTEGER NOT NULL,"
	"  cli_session TEXT"
	");"
	"CREATE TABLE IF NOT EXISTS turn_items ("
	"  turn INTEGER NOT NULL,"
	"  item TEXT NOT NULL,"
	"  position INTEGER NOT NULL"
	");"
	"CREATE INDEX IF NOT EXISTS idx_turn_items ON turn_items(turn);"
	"CREATE INDEX IF NOT EXISTS idx_turn_item_ids ON turn_items(item);";

static gint64
now_seconds(void)
{
    return g_get_real_time() / G_USEC_PER_SEC;
}

static void
set_sqlite_error(GError **error, sqlite3 *db, const gchar *what)
{
    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                "%s: %s", what, sqlite3_errmsg(db));
}

/*
 * Whether a column is already on the items table.
 *
 * Asked rather than inferred from a failed ALTER.  "Add it and ignore
 * the error" cannot tell a column that is already there from a database
 * that is unwritable, and the second one has to keep being an error --
 * a mailbox that silently declines to migrate would answer every read
 * with the column's default for ever.
 */
static gboolean
has_column(sqlite3 *db, const gchar *table, const gchar *column)
{
    g_autofree gchar *sql = NULL;
    sqlite3_stmt *stmt = NULL;
    gboolean found = FALSE;

    /*
     * PRAGMA takes no parameters, so the table name is spliced in.  It
     * is a literal at every call site below and never reaches here from
     * a config file or a message.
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
 * One function because there are two places a mailbox is opened -- the
 * ordinary path and the one that recreates a quarantined file -- and a
 * migration applied at only one of them is a migration that runs
 * whenever the file happens to be corrupt.
 *
 * CREATE TABLE IF NOT EXISTS covers a new file and does nothing to an
 * existing one, which is exactly why every column added after the first
 * release needs a line here as well.
 */
static gboolean
apply_schema(sqlite3 *db, GError **error)
{
	static const gchar *context_columns[] = {
		"request_room", "request_origin", "request_task"
	};
	guint i;

    if (db == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the mailbox database is not open");
        return FALSE;
    }

    if (sqlite3_exec(db, SCHEMA_SQL, NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, db, "creating the mailbox schema");
        return FALSE;
    }

    /*
     * Since 0.7.7: the model a delivery's turn runs on.  A fleet's
     * mailboxes predate it, and a column they lack would fail their
     * first read and quarantine the queue as corrupt.
     */
    if (!has_column(db, "items", "model") &&
        sqlite3_exec(db, "ALTER TABLE items ADD COLUMN model TEXT",
                     NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, db, "adding model to the mailbox");
        return FALSE;
    }

    /* Since 0.1.0: which items leave their recipient free to reply. */
    if (!has_column(db, "items", "invites_reply") &&
        sqlite3_exec(db,
                     "ALTER TABLE items ADD COLUMN invites_reply"
                     " INTEGER NOT NULL DEFAULT 1",
                     NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, db, "adding invites_reply to the mailbox");
        return FALSE;
    }

	/*
	 * Which bodies the daemon wrote itself.  Absent means every queued
	 * item reads as somebody else's text and is escaped whole at
	 * delivery -- the safe direction for a mailbox that predates it.
	 */
	if (!has_column(db, "items", "composed") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN composed"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding composed to the mailbox");
		return FALSE;
	}

	/*
	 * Since 0.16.0: `reply: none`.  Absent means every queued item
	 * wanted an answer, which is what each one meant when it was queued.
	 */
	if (!has_column(db, "items", "one_way") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN one_way"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding one_way to the mailbox");
		return FALSE;
	}

	/*
	 * Since 0.22.0: a consultation.  Absent means nothing queued was
	 * one, which is what each item meant when it was queued.
	 */
	if (!has_column(db, "items", "consult") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN consult"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding consult to the mailbox");
		return FALSE;
	}

	/*
	 * Since 0.18.0: a group room's round and thread of replies.  Absent
	 * means every queued item opens a fresh thread, which lets a mention
	 * through that a fresh mailbox would hold back -- once, with
	 * max_hops still behind it.
	 */
	if (!has_column(db, "items", "room_round") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN room_round"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding room_round to the mailbox");
		return FALSE;
	}

	if (!has_column(db, "items", "chain") &&
		sqlite3_exec(db, "ALTER TABLE items ADD COLUMN chain TEXT",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding chain to the mailbox");
		return FALSE;
	}

	/*
	 * Since the restart replay: how many times an item was handed back
	 * after a restart cut its turn.  Absent means never, which is what
	 * every item queued before it was.
	 */
	if (!has_column(db, "items", "replays") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN replays"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding replays to the mailbox");
		return FALSE;
	}

	/*
	 * Since 0.28.0: the room message an item delivers, so a steer's
	 * outcome can be drawn on it.  Absent means none, which only costs
	 * an older queued item its "steered" mark.
	 */
	if (!has_column(db, "items", "message_id") &&
		sqlite3_exec(db, "ALTER TABLE items ADD COLUMN message_id TEXT",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding message_id to the mailbox");
		return FALSE;
	}

	/*
	 * Since 0.83.2 (VENTURE #180): whether a person typed the item,
	 * the only kind delivered with $OVERRIDE( allowed.  Absent means
	 * no: an item queued before the upgrade loses an override it
	 * carried, which is the safe way round.
	 */
	if (!has_column(db, "items", "operator_typed") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN operator_typed"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding operator_typed to the mailbox");
		return FALSE;
	}

	/*
	 * Since 0.94.0 (VENTURE #457): the stall a stuck notice reports, a
	 * condition on its delivery.  Absent means none: an item queued
	 * before the upgrade is delivered as it was then.
	 */
	if (!has_column(db, "items", "stuck_since") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN stuck_since"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding stuck_since to the mailbox");
		return FALSE;
	}

	/*
	 * Since 0.99.0 (VENTURE #943): the review a review request asks for,
	 * the same kind of condition.  Absent means none, as above.
	 */
	if (!has_column(db, "items", "review_of") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN review_of"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding review_of to the mailbox");
		return FALSE;
	}

	/*
	 * Since 0.106.0 (VENTURE #1033): that an item is its task's brief,
	 * and for which owner.  Absent means unknown, and such an item is
	 * still judged by its text.
	 */
	if (!has_column(db, "items", "brief") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN brief"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding brief to the mailbox");
		return FALSE;
	}

	/* And that it waits for its task's new owner.  Absent means no. */
	if (!has_column(db, "items", "to_forward") &&
		sqlite3_exec(db,
			"ALTER TABLE items ADD COLUMN to_forward"
			" INTEGER NOT NULL DEFAULT 0",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding to_forward to the mailbox");
		return FALSE;
	}

	/*
	 * Since VENTURE #230: the CLI session a turn ran in, as its agent
	 * reported it, so a restart can resume that session rather than
	 * hand the message over again.  Absent means unknown, which is a
	 * replay -- what every turn opened before it got.
	 */
	if (!has_column(db, "turns", "cli_session") &&
		sqlite3_exec(db, "ALTER TABLE turns ADD COLUMN cli_session TEXT",
			NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "adding cli_session to the turn records");
		return FALSE;
	}

	/* Existing mailboxes must retain their queued work when upgraded. */
	for (i = 0; i < G_N_ELEMENTS(context_columns); i++) {
		g_autofree gchar *sql = NULL;

		if (has_column(db, "items", context_columns[i]))
			continue;
		sql = g_strdup_printf("ALTER TABLE items ADD COLUMN %s TEXT",
			context_columns[i]);
		if (sqlite3_exec(db, sql, NULL, NULL, NULL) != SQLITE_OK) {
			set_sqlite_error(error, db, "adding request context to the mailbox");
			return FALSE;
		}
	}

    return TRUE;
}

/* ── Row <-> item ────────────────────────────────────────────────── */

static const gchar *
column_text(sqlite3_stmt *stmt, gint column)
{
    return (const gchar *)sqlite3_column_text(stmt, column);
}

static ClawtMailboxItem *
item_from_row(sqlite3_stmt *stmt)
{
    ClawtMailboxItem *item;

    item = clawt_mailbox_item_new(column_text(stmt, 1),
                                  column_text(stmt, 2),
                                  column_text(stmt, 3));

    clawt_mailbox_item_set_id(item, column_text(stmt, 0));
    clawt_mailbox_item_set_room(item, column_text(stmt, 4));
    clawt_mailbox_item_set_task_id(item, column_text(stmt, 5));
    clawt_mailbox_item_set_reply_to(item, column_text(stmt, 6));
    clawt_mailbox_item_set_subject(item, column_text(stmt, 7));
    clawt_mailbox_item_set_idempotency_key(item, column_text(stmt, 8));
    clawt_mailbox_item_set_last_error(item, column_text(stmt, 9));

    clawt_mailbox_item_set_priority(item,
        (ClawtPriority)sqlite3_column_int(stmt, 10));
    clawt_mailbox_item_set_state(item,
        (ClawtMailboxState)sqlite3_column_int(stmt, 11));
    clawt_mailbox_item_set_depth(item, sqlite3_column_int(stmt, 12));
    clawt_mailbox_item_set_attempts(item, sqlite3_column_int(stmt, 13));
    clawt_mailbox_item_set_created_at(item, sqlite3_column_int64(stmt, 14));
    clawt_mailbox_item_set_not_before(item, sqlite3_column_int64(stmt, 15));
    clawt_mailbox_item_set_expires_at(item, sqlite3_column_int64(stmt, 16));
    clawt_mailbox_item_set_invites_reply(item,
        sqlite3_column_int(stmt, 17) != 0);
	clawt_mailbox_item_set_request_context(item, column_text(stmt, 18),
		column_text(stmt, 19), column_text(stmt, 20));
    clawt_mailbox_item_set_model(item, column_text(stmt, 21));
	clawt_mailbox_item_set_composed(item, sqlite3_column_int(stmt, 22) != 0);
	clawt_mailbox_item_set_one_way(item, sqlite3_column_int(stmt, 23) != 0);
	clawt_mailbox_item_set_consult(item, sqlite3_column_int(stmt, 24) != 0);
	clawt_mailbox_item_set_round_chain(item,
		(guint)MAX(sqlite3_column_int(stmt, 25), 0), column_text(stmt, 26));
	clawt_mailbox_item_set_replays(item,
		(guint)MAX(sqlite3_column_int(stmt, 27), 0));
	clawt_mailbox_item_set_message_id(item, column_text(stmt, 28));
	clawt_mailbox_item_set_operator_typed(item,
		sqlite3_column_int(stmt, 29) != 0);
	clawt_mailbox_item_set_stuck_since(item, sqlite3_column_int64(stmt, 30));
	clawt_mailbox_item_set_review_of(item,
		(guint)MAX(sqlite3_column_int(stmt, 31), 0));
	clawt_mailbox_item_set_brief(item,
		(guint)MAX(sqlite3_column_int(stmt, 32), 0));
	clawt_mailbox_item_set_to_forward(item,
		sqlite3_column_int(stmt, 33) != 0);

    return item;
}

#define SELECT_COLUMNS \
    "id, sender, recipient, body, room, task_id, reply_to, subject, " \
    "idempotency_key, last_error, priority, state, depth, attempts, " \
    "created_at, not_before, expires_at, invites_reply, " \
	"request_room, request_origin, request_task, model, composed, one_way, " \
	"consult, room_round, chain, replays, message_id, operator_typed, " \
	"stuck_since, review_of, brief, to_forward"

/* ── Depth ───────────────────────────────────────────────────────── */

static guint
count_state(ClawtMailbox *self, ClawtMailboxState state)
{
    sqlite3_stmt *stmt = NULL;
    guint count = 0;

    if (sqlite3_prepare_v2(self->db,
                           "SELECT COUNT(*) FROM items WHERE state = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_int(stmt, 1, (gint)state);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = (guint)sqlite3_column_int(stmt, 0);

    sqlite3_finalize(stmt);
    return count;
}

guint
clawt_mailbox_depth(ClawtMailbox *self)
{
    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), 0);

    /*
     * Pending and leased both count: a leased item has not been dealt with,
     * and if its lease expires it comes straight back.  Counting only
     * pending would make a mailbox look empty while an agent sat on all of
     * it.
     */
    return count_state(self, CLAWT_MAILBOX_PENDING) +
           count_state(self, CLAWT_MAILBOX_LEASED);
}

static void
emit_depth_changed(ClawtMailbox *self)
{
    g_signal_emit(self, signals[SIGNAL_DEPTH_CHANGED], 0,
                  clawt_mailbox_depth(self));
}

/* ── Items that fall due later (VENTURE #755) ───────────────────── */

static void schedule_due(ClawtMailbox *self, gint64 at);

/*
 * The earliest not_before among pending items that are not due yet, or
 * 0 when there is none.
 */
static gint64
next_not_before(ClawtMailbox *self)
{
    sqlite3_stmt *stmt = NULL;
    gint64 at = 0;

    if (self->db == NULL ||
        sqlite3_prepare_v2(self->db,
            "SELECT MIN(not_before) FROM items"
            " WHERE state = ? AND not_before > ?",
            -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_int64(stmt, 2, now_seconds());

    if (sqlite3_step(stmt) == SQLITE_ROW &&
        sqlite3_column_type(stmt, 0) != SQLITE_NULL)
        at = sqlite3_column_int64(stmt, 0);

    sqlite3_finalize(stmt);

    return at;
}

static gboolean
on_due(gpointer data)
{
    ClawtMailbox *self = data;
    gint64 later;

    g_clear_pointer(&self->due_source, g_source_unref);
    self->due_at = 0;

    g_signal_emit(self, signals[SIGNAL_ITEMS_DUE], 0);

    /* Another item may fall due after the one this fired for. */
    later = next_not_before(self);
    if (later > 0)
        schedule_due(self, later);

    return G_SOURCE_REMOVE;
}

/*
 * Arms ::items-due for @at (seconds since the epoch; 0 is now), unless it
 * is already armed for that or sooner.
 *
 * A nacked item waits out its backoff, an expired lease is reclaimed,
 * a dead letter is requeued -- and each is pending again with nothing to
 * say so.  The drain runs on a delivery, a connect or a turn's end, so an
 * item that fell due between those was never sent, and later messages
 * overtook it.  The mailbox knows when, and on which context, so the
 * timer is its own.  A second at the earliest, so a delivery that keeps
 * failing with no backoff cannot spin the loop.
 */
static void
schedule_due(ClawtMailbox *self, gint64 at)
{
    gint64 now = now_seconds();
    gint64 wait_ms;

    if (at < now + 1)
        at = now + 1;

    if (self->due_source != NULL) {
        if (self->due_at <= at)
            return;

        g_source_destroy(self->due_source);
        g_clear_pointer(&self->due_source, g_source_unref);
    }

    wait_ms = (at - now) * 1000;
    self->due_at = at;
    self->due_source = g_timeout_source_new((guint)MIN(wait_ms, G_MAXUINT));
    g_source_set_callback(self->due_source, on_due, self, NULL);
    g_source_attach(self->due_source, self->context);
}

/* Arms the timer for whatever is already waiting out a backoff. */
static void
schedule_next_due(ClawtMailbox *self)
{
    gint64 at = next_not_before(self);

    if (at > 0)
        schedule_due(self, at);
}

/* ── Opening ─────────────────────────────────────────────────────── */

/*
 * How long to wait for another writer before giving up.
 *
 * Without this, a lock held by anything else -- a backup, a checkpoint,
 * somebody running sqlite3 on the file -- makes every write fail
 * instantly.  Waiting briefly turns almost all of that into a short pause
 * rather than an error.
 */
#define BUSY_TIMEOUT_MS 5000

/*
 * How long an acknowledged message stays in the queue before the sweep
 * removes it.
 *
 * Long enough that anything inspecting a mailbox shortly after delivery
 * still sees what happened, short enough that the file does not grow
 * without bound.  The durable record is the transcript and the event log.
 */
#define ACKED_RETENTION_SECONDS (24 * 60 * 60)

static void
set_busy_timeout(sqlite3 *db)
{
    if (db != NULL)
        sqlite3_busy_timeout(db, BUSY_TIMEOUT_MS);
}

/*
 * Runs a mutating statement and confirms it actually happened.
 *
 * sqlite3_step() returning SQLITE_BUSY is not a rare event: a second
 * connection to the same file -- a backup, a checkpoint, somebody running
 * sqlite3 on the mailbox -- takes a lock and this write is refused.
 * Ignoring the return value meant the queue reported success while the
 * row was untouched, which showed up as the same message being leased
 * twice and as acknowledgements that did not stick.
 *
 * Returns: %TRUE if the statement ran to completion
 */
static gboolean
step_write(ClawtMailbox  *self,
           sqlite3_stmt  *stmt,
           const gchar   *what,
           GError       **error)
{
    gint status = sqlite3_step(stmt);

    sqlite3_finalize(stmt);

    if (status == SQLITE_DONE)
        return TRUE;

    set_sqlite_error(error, self->db, what);

    return FALSE;
}

/*
 * Whether the failure apply_schema() just reported says the file is
 * damaged.  Only SQLite's own verdict counts: a file that is not a
 * database, or one whose pages do not hold together.  A full disk, a
 * lock another connection held past the busy timeout, a read-only file
 * or an I/O error is "it could not say", and a healthy queue moved
 * aside for one of those lost every message in it (VENTURE #778).
 */
static gboolean
schema_failure_is_corruption(sqlite3 *db)
{
    gint code;

    if (db == NULL)
        return FALSE;

    code = sqlite3_errcode(db) & 0xff;

    return code == SQLITE_CORRUPT || code == SQLITE_NOTADB;
}

/*
 * A database that will not open is moved aside and recreated.
 *
 * A corrupt queue should cost the messages in it, not the agent: refusing
 * to start would leave an agent permanently dead because of one bad write
 * during a power cut.  The file is kept rather than deleted so it can be
 * looked at afterwards.
 */
static gboolean
file_quarantine_and_recreate(const gchar  *agent_id,
                             const gchar  *db_path,
                             sqlite3     **db,
                             GError      **error)
{
    /* The write-ahead log and its index, before the file they are of. */
    static const gchar *const parts[] = { "-wal", "-shm", "" };
    g_autofree gchar *quarantine = NULL;
    gint64 stamp = now_seconds();
    guint i;

    quarantine = g_strdup_printf("%s.corrupt-%" G_GINT64_FORMAT,
                                 db_path, stamp);

    g_warning("mailbox %s: the queue could not be opened; moving it to %s "
              "and starting a fresh one", agent_id, quarantine);

    /*
     * The failed handle is closed before reopening.  sqlite3_open leaves
     * a usable handle even when it fails -- that is how sqlite3_errmsg()
     * works on it -- so overwriting the pointer would strand the whole
     * connection, page cache included, for the life of the process.  And
     * before the files move: a close may still write to them, by name.
     */
    if (*db != NULL) {
        sqlite3_close_v2(*db);
        *db = NULL;
    }

    /*
     * All of it, or the damaged queue's log is found beside the fresh
     * file and replayed into it: a log is matched to its database by name
     * alone.  The log first, so a daemon killed in between finds the
     * damaged file still in place and does this again.
     */
    for (i = 0; i < G_N_ELEMENTS(parts); i++) {
        g_autofree gchar *from = g_strconcat(db_path, parts[i], NULL);
        g_autofree gchar *to = g_strconcat(quarantine, parts[i], NULL);

        if (g_rename(from, to) != 0 &&
            (errno != ENOENT || parts[i][0] == '\0')) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "could not move the unreadable mailbox aside: %s: %s",
                        from, g_strerror(errno));
            return FALSE;
        }
    }

    if (sqlite3_open(db_path, db) != SQLITE_OK) {
        set_sqlite_error(error, *db, "reopening the mailbox");
        return FALSE;
    }

    set_busy_timeout(*db);

    return apply_schema(*db, error);
}

static gboolean
quarantine_and_recreate(ClawtMailbox *self, GError **error)
{
    return file_quarantine_and_recreate(self->agent_id, self->db_path,
                                        &self->db, error);
}

/* ── The copy and the file (VENTURE #361) ───────────────────────── */

/*
 * The daemon's main context never waits on the mailbox file.
 *
 * A mailbox with a file of its own is loaded, when it opens, into an
 * in-memory SQLite database, and every read and write the mailbox makes
 * afterwards goes to that copy: the same statements, against the same
 * schema, so leasing, acknowledging, dead-lettering, expiry and delivery
 * order are the statements they always were.  No file, no lock, no
 * fsync -- a query on the copy is a walk over pages already in memory.
 *
 * What the copy is written, the file is written after, on the store
 * writer (clawt-store-writer.h): one thread, which runs jobs in the
 * order they were pushed.
 *
 *  - Every statement that writes is captured as it starts, as SQL with
 *    its bound values spelled out (sqlite3_expanded_sql()), by a trace
 *    callback on the copy.  Reads are not: sqlite3_stmt_readonly() says
 *    which is which.
 *  - A commit on the copy pushes what was captured since the last one as
 *    one job, which runs it on the file in one transaction.  A rollback
 *    on the copy throws it away.  So a transaction the mailbox opens
 *    (a turn record and its items) reaches the file whole or not at all,
 *    exactly as it reached the copy.
 *
 * Ordering follows from the one thread.  The copy changes in the order
 * the caller's thread made the calls; the jobs are pushed in that same
 * order; the writer runs them in that order.  So an acknowledgement and
 * a later lease of the same item reach the file in that order and never
 * the other way round, and the file goes through every state the copy
 * went through.  A read (a listing, a lease choosing its item) is
 * answered by the copy, which already holds every write before it -- a
 * listing never misses a write that was still queued.
 *
 * Closing pushes a job that closes the file, behind every write, and
 * does not wait for it (clawt_mailbox_finalize(), VENTURE #416): nothing
 * is written after the close, and a mailbox opened again on the same
 * file sees all of it -- on the writer because it is queued behind the
 * close, on the calling thread because clawt_mailbox_new() waits for the
 * writer while that file is still closing.
 *
 * What it costs: a write the writer has not run yet is not on disk.  A
 * process killed outright loses the writes still queued -- in practice
 * the last few milliseconds -- where it used to lose none.  A lost lease
 * or acknowledgement is a redelivery on the next start, as an expired
 * lease always was.  A lost post would be a message the sender was told
 * was queued, so a post somebody is told about is held until the file
 * has it (clawt_mailbox_post_held(), "Held posts" below) and confirmed
 * only then.  An orderly stop flushes the writer (clawt_daemon_stop()).
 */

/* Frees @file, closing its connection.  Writer thread, or before any job. */
static void
mailbox_file_free(
	gpointer data
){
	MailboxFile *file = data;
	gint status;

	if (file == NULL)
		return;

	if (file->db != NULL) {
		status = sqlite3_close_v2(file->db);
		if (status != SQLITE_OK)
			g_warning("mailbox %s: its file did not close cleanly: %s",
			          file->agent_id, sqlite3_errstr(status));
	}

	g_free(file->agent_id);
	g_free(file);
}

/* ── Held posts: the shared table ──────────────────────────────────── */

static HeldTable *
held_table_new(void)
{
	HeldTable *held = g_new0(HeldTable, 1);

	held->ref_count = 1;
	g_mutex_init(&held->lock);
	held->posts = g_hash_table_new(g_str_hash, g_str_equal);

	return held;
}

static HeldTable *
held_table_ref(
	HeldTable *held
){
	g_atomic_int_inc(&held->ref_count);
	return held;
}

/*
 * Frees one entry.  Its waiters must have been answered or handed on:
 * an entry freed with a waiter still on it would leave a sender with no
 * answer at all, which is the one outcome worse than a failure.
 */
static void
held_post_free(
	HeldPost *post
){
	if (post == NULL)
		return;

	g_warn_if_fail(post->waiters == NULL);
	g_slist_free_full(post->waiters, g_object_unref);
	g_free(post->error);
	g_free(post);
}

static void
held_table_unref(
	HeldTable *held
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	if (held == NULL || !g_atomic_int_dec_and_test(&held->ref_count))
		return;

	g_hash_table_iter_init(&iter, held->posts);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		g_free(key);
		held_post_free(value);
	}
	g_hash_table_unref(held->posts);
	g_mutex_clear(&held->lock);
	g_free(held);
}

/* Answers each of @waiters (GTask *, consumed) with how its post went. */
static void
held_answer(
	GSList      *waiters,
	HeldState    state,
	const gchar *error
){
	GSList *l;

	for (l = waiters; l != NULL; l = l->next) {
		GTask *task = l->data;

		if (state == HELD_LANDED)
			g_task_return_boolean(task, TRUE);
		else
			g_task_return_new_error(task, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                        "%s", error != NULL ? error
			                        : "the mailbox closed before the post "
			                          "was written to its file");
		g_object_unref(task);
	}
	g_slist_free(waiters);
}

/* held_answer(), from an idle on @context: for a mailbox going away. */
typedef struct {
	GSList    *waiters;
	HeldState  state;
	gchar     *error;
} HeldAnswer;

static void
held_answer_free(
	gpointer data
){
	HeldAnswer *answer = data;

	/* never ran (the context went first): answered as refused */
	held_answer(g_steal_pointer(&answer->waiters), HELD_REFUSED,
	            answer->error);
	g_free(answer->error);
	g_free(answer);
}

static gboolean
held_answer_run(
	gpointer data
){
	HeldAnswer *answer = data;

	held_answer(g_steal_pointer(&answer->waiters), answer->state,
	            answer->error);
	return G_SOURCE_REMOVE;
}

static void
held_answer_later(
	GMainContext *context,
	HeldPost     *post
){
	HeldAnswer *answer = g_new0(HeldAnswer, 1);

	answer->waiters = g_steal_pointer(&post->waiters);
	/* still waiting after the flush: the writer never ran its job */
	answer->state = post->state == HELD_WAITING ? HELD_REFUSED : post->state;
	answer->error = g_strdup(post->error);
	clawt_store_writer_return(context, held_answer_run, answer,
	                          held_answer_free);
}

/*
 * What a held post's write job sends back to the main context.  Built on
 * the caller's thread when the commit is pushed, so the writer never
 * takes a reference on the mailbox (and can never drop its last one).
 */
typedef struct {
	GPtrArray *ids;         /* gchar * */
	HeldTable *held;
	GWeakRef   mailbox;
} HeldLanding;

static void
held_landing_free(
	gpointer data
){
	HeldLanding *landing = data;

	guint i;

	if (landing == NULL)
		return;

	/*
	 * A landing that never reached the main context (the context went
	 * first) still owes its senders an answer.  held_landed() takes
	 * each post it answers out of the table, so anything left here was
	 * never told: refused, since nobody can say it landed.
	 */
	for (i = 0; i < landing->ids->len; i++) {
		gpointer key = NULL;
		gpointer value = NULL;
		gboolean found;

		g_mutex_lock(&landing->held->lock);
		found = g_hash_table_steal_extended(landing->held->posts,
		            g_ptr_array_index(landing->ids, i), &key, &value);
		g_mutex_unlock(&landing->held->lock);

		if (found) {
			HeldPost *post = value;

			held_answer(g_steal_pointer(&post->waiters), HELD_REFUSED,
			            post->error);
			g_free(key);
			held_post_free(post);
		}
	}

	g_ptr_array_unref(landing->ids);
	held_table_unref(landing->held);
	g_weak_ref_clear(&landing->mailbox);
	g_free(landing);
}

/* One commit's worth of writes, for the file. */
typedef struct {
	MailboxFile *file;      /* not owned: the close job comes after */
	GPtrArray   *sql;       /* gchar*, expanded statements */

	/*
	 * Set when the commit carried a held post: the news to send, and the
	 * mailbox's context to send it to.
	 */
	HeldLanding  *landing;
	GMainContext *context;
} MailboxWrite;

static void
mailbox_write_free(
	gpointer data
){
	MailboxWrite *write = data;

	g_ptr_array_unref(write->sql);
	g_clear_pointer(&write->landing, held_landing_free);
	g_clear_pointer(&write->context, g_main_context_unref);
	g_free(write);
}

static void held_release_row(ClawtMailbox *self, const gchar *id);
static void held_forget(ClawtMailbox *self, const gchar *id);

/*
 * On the main context: the file has answered for some held posts.
 *
 * Each entry is taken out of the table here and nowhere else, so a
 * lease never sees a post as released before the main context has
 * acted on the news.  A post the file has is released -- out of
 * temp.held, so a lease can take it -- and "item-added" says so.  A post
 * it refused is deleted from the copy: it was never leased, because a
 * held post cannot be, so nothing has been delivered of it, and nothing
 * will be.  Then its senders hear.
 */
static gboolean
held_landed(
	gpointer data
){
	HeldLanding *landing = data;
	g_autoptr(ClawtMailbox) self = g_weak_ref_get(&landing->mailbox);
	guint i;

	for (i = 0; i < landing->ids->len; i++) {
		const gchar *id = g_ptr_array_index(landing->ids, i);
		gpointer key = NULL;
		gpointer value = NULL;
		HeldPost *post;
		GSList *waiters;

		g_mutex_lock(&landing->held->lock);
		if (!g_hash_table_steal_extended(landing->held->posts, id,
		                                 &key, &value)) {
			/* the mailbox closed and answered for it already */
			g_mutex_unlock(&landing->held->lock);
			continue;
		}
		g_mutex_unlock(&landing->held->lock);

		post = value;
		waiters = g_steal_pointer(&post->waiters);

		if (self != NULL) {
			held_release_row(self, id);

			if (post->state == HELD_LANDED) {
				g_signal_emit(self, signals[SIGNAL_ITEM_ADDED], 0, id);
			} else {
				sqlite3_stmt *stmt = NULL;

				/* the refusal itself was warned of on the writer */
				g_message("mailbox %s: message %s was not written to the "
				          "mailbox file and is withdrawn: %s",
				          self->agent_id, id,
				          post->error != NULL ? post->error : "unknown");

				if (sqlite3_prepare_v2(self->db,
				        "DELETE FROM items WHERE id = ?", -1, &stmt,
				        NULL) == SQLITE_OK) {
					sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
					sqlite3_step(stmt);
				}
				sqlite3_finalize(stmt);
				emit_depth_changed(self);
			}
		}

		held_answer(waiters, post->state, post->error);
		g_free(key);
		held_post_free(post);
	}

	return G_SOURCE_REMOVE;
}

/*
 * On the writer, after a job that carried held posts: record how it went
 * on each entry and send the news to the main context.
 */
static void
held_report(
	MailboxWrite *write,
	gboolean      ok,
	const gchar  *why
){
	HeldLanding *landing = write->landing;
	guint i;

	if (landing == NULL)
		return;

	g_mutex_lock(&landing->held->lock);
	for (i = 0; i < landing->ids->len; i++) {
		HeldPost *post = g_hash_table_lookup(landing->held->posts,
		                     g_ptr_array_index(landing->ids, i));

		if (post == NULL)
			continue;
		post->state = ok ? HELD_LANDED : HELD_REFUSED;
		if (!ok)
			post->error = g_strdup_printf("the message was not written to "
			                              "%s's mailbox file: %s",
			                              write->file->agent_id,
			                              why != NULL ? why : "unknown error");
	}
	g_mutex_unlock(&landing->held->lock);

	clawt_store_writer_return(write->context, held_landed,
	                          g_steal_pointer(&write->landing),
	                          held_landing_free);
}

/*
 * On the writer: one commit of the copy, replayed on the file in one
 * transaction.
 *
 * A statement the file refuses is logged and the rest still run: the
 * copy has moved on, and the file's best approximation of it is every
 * other write.  It only happens when the file and the copy have already
 * parted -- a disk that filled, a lock held past the busy timeout -- and
 * the next start reads the file, so the warning says what was lost.
 *
 * A commit that carried a held post is stricter: all or nothing.  Its
 * sender is waiting to be told the post is on disk, so any statement
 * the file refuses rolls the whole commit back and the post is reported
 * refused (held_report()), rather than confirmed when it is not there.
 */
static void
mailbox_write_run(
	gpointer data
){
	MailboxWrite *write = data;
	sqlite3 *db = write->file->db;
	gboolean strict = write->landing != NULL;
	gboolean ok = TRUE;
	g_autofree gchar *why = NULL;
	gchar *message = NULL;
	guint i;

	if (db == NULL) {
		held_report(write, FALSE, "the file is closed");
		return;
	}

	/* the test hook: a disk that refuses this write before it starts */
	if (g_atomic_int_get(&write->file->fail_writes) > 0) {
		g_atomic_int_add(&write->file->fail_writes, -1);
		g_message("mailbox %s: %u write(s) refused by the test hook",
		          write->file->agent_id, write->sql->len);
		held_report(write, FALSE, "refused by the test hook");
		return;
	}

	if (sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, &message)
	    != SQLITE_OK) {
		why = g_strdup(message != NULL ? message : "cannot begin");
		g_warning("mailbox %s: %u write(s) did not reach the file: %s",
		          write->file->agent_id, write->sql->len, why);
		sqlite3_free(message);
		held_report(write, FALSE, why);
		return;
	}

	for (i = 0; i < write->sql->len; i++) {
		const gchar *sql = g_ptr_array_index(write->sql, i);

		if (sqlite3_exec(db, sql, NULL, NULL, &message) != SQLITE_OK) {
			g_warning("mailbox %s: a write did not reach the file: %s",
			          write->file->agent_id,
			          message != NULL ? message : "unknown error");
			if (why == NULL)
				why = g_strdup(message != NULL ? message : "unknown error");
			sqlite3_free(message);
			message = NULL;
			ok = FALSE;
			if (strict)
				break;
		}
	}

	if (strict && !ok) {
		sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
		held_report(write, FALSE, why);
		return;
	}

	if (sqlite3_exec(db, "COMMIT", NULL, NULL, &message) != SQLITE_OK) {
		g_clear_pointer(&why, g_free);
		why = g_strdup(message != NULL ? message : "cannot commit");
		g_warning("mailbox %s: %u write(s) did not reach the file: %s",
		          write->file->agent_id, write->sql->len, why);
		sqlite3_free(message);
		sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
		held_report(write, FALSE, why);
		return;
	}

	held_report(write, TRUE, NULL);
}

/* On the writer: the last job a mailbox file sees. */
static void
mailbox_close_run(
	gpointer data
){
	(void)data;
	/* the destroy notify, mailbox_close_free(), closes it */
}

static void mailbox_file_free(gpointer data);

/*
 * Closes the file, then says the path is free -- in that order, so a
 * mailbox opened on it after closing_pending() says no reads a closed
 * file with every write in it.
 */
static void
mailbox_close_free(
	gpointer data
){
	MailboxClose *close = data;

	mailbox_file_free(close->file);
	if (close->path != NULL)
		closing_done(close->path);
	g_free(close->path);
	g_free(close);
}

/*
 * The trace callback on the copy: each statement that writes, as it
 * starts, with its values in place.  Called with the copy's connection
 * mutex held, so the batch is never touched by two threads at once.
 */
static gint
on_copy_statement(
	guint    type,
	gpointer context,
	gpointer p,
	gpointer x
){
	ClawtMailbox *self = context;
	sqlite3_stmt *stmt = p;
	const gchar *text = x;
	gchar *expanded;

	if (type != SQLITE_TRACE_STMT || stmt == NULL ||
	    sqlite3_stmt_readonly(stmt))
		return 0;

	/*
	 * A trigger's statements are reported again for the same statement,
	 * as text starting with "--"; replaying the outer one runs them.
	 * The schema has no triggers today; this keeps one from being sent
	 * twice if it ever does.
	 */
	if (text != NULL && g_str_has_prefix(text, "--"))
		return 0;

	/*
	 * BEGIN counts as a write to sqlite3_stmt_readonly(); COMMIT and
	 * ROLLBACK do not.  The writer opens its own transaction per batch,
	 * so the caller's BEGIN is not copied.
	 */
	if (g_ascii_strncasecmp(sqlite3_sql(stmt), "BEGIN", 5) == 0)
		return 0;

	/*
	 * temp.held is the copy's own: which posts the file does not have
	 * yet.  It means nothing on the file, and every statement that
	 * touches it names it so.
	 */
	if (strstr(sqlite3_sql(stmt), "temp.held") != NULL)
		return 0;

	expanded = sqlite3_expanded_sql(stmt);
	if (expanded == NULL) {
		g_warning("mailbox %s: a write could not be copied for the file",
		          self->agent_id);
		return 0;
	}

	g_ptr_array_add(self->batch, g_strdup(expanded));
	sqlite3_free(expanded);

	return 0;
}

/*
 * The held post being written on this thread, if any: set by
 * post_item() around the INSERT's step, so the commit hook that step
 * runs knows the commit carries it.  Per thread, because the copy is
 * FULLMUTEX and another thread's commit (a turn's CLI session) must not
 * pick it up.
 */
typedef struct {
	ClawtMailbox *self;
	const gchar  *id;
	gboolean      taken;
} PostingHeld;

static GPrivate posting_held = G_PRIVATE_INIT(NULL);

/* A commit on the copy: what it wrote goes to the writer, as one job. */
static gint
on_copy_commit(
	gpointer context
){
	ClawtMailbox *self = context;
	PostingHeld *posting = g_private_get(&posting_held);
	MailboxWrite *write;

	if (self->batch->len == 0)
		return 0;

	write = g_new0(MailboxWrite, 1);
	write->file = self->file;
	write->sql = g_steal_pointer(&self->batch);
	self->batch = g_ptr_array_new_with_free_func(g_free);

	/* This commit is a held post's: the job says how it went. */
	if (posting != NULL && posting->self == self && !posting->taken) {
		HeldLanding *landing = g_new0(HeldLanding, 1);

		landing->ids = g_ptr_array_new_with_free_func(g_free);
		g_ptr_array_add(landing->ids, g_strdup(posting->id));
		landing->held = held_table_ref(self->held);
		g_weak_ref_init(&landing->mailbox, self);

		write->landing = landing;
		write->context = g_main_context_ref(self->context);
		posting->taken = TRUE;
	}

	g_atomic_int_inc(&self->writes_pushed);
	clawt_store_writer_push(mailbox_write_run, write, mailbox_write_free);

	return 0;   /* zero: the commit goes ahead */
}

/* A rollback on the copy: none of it happened, so none of it is sent. */
static void
on_copy_rollback(
	gpointer context
){
	ClawtMailbox *self = context;

	g_ptr_array_set_size(self->batch, 0);
}

/*
 * temp.held: the posts the file does not have yet, which a lease skips
 * (select_deliverable()).  On the connection every read goes to, and in
 * its temp schema, so it is never part of the file or of a backup of it.
 */
static gboolean
create_held_table(
	sqlite3  *db,
	GError  **error
){
	if (sqlite3_exec(db,
	        "CREATE TABLE IF NOT EXISTS temp.held (id TEXT PRIMARY KEY)",
	        NULL, NULL, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "making the mailbox's held list");
		return FALSE;
	}

	return TRUE;
}

/* Adds or removes @id in temp.held.  Never copied to the file. */
static gboolean
held_row(
	ClawtMailbox *self,
	const gchar  *id,
	gboolean      add
){
	sqlite3_stmt *stmt = NULL;
	gboolean ok;

	if (sqlite3_prepare_v2(self->db,
	        add ? "INSERT INTO temp.held (id) VALUES (?)"
	            : "DELETE FROM temp.held WHERE id = ?",
	        -1, &stmt, NULL) != SQLITE_OK)
		return FALSE;

	sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
	ok = sqlite3_step(stmt) == SQLITE_DONE;
	sqlite3_finalize(stmt);

	return ok;
}

/* A held post released, landed or withdrawn: leasable from now, if there. */
static void
held_release_row(
	ClawtMailbox *self,
	const gchar  *id
){
	if (!held_row(self, id, FALSE))
		g_warning("mailbox %s: message %s could not be released for "
		          "delivery: %s", self->agent_id, id, sqlite3_errmsg(self->db));
}

/*
 * Makes self->db the copy: its held list, and the trace and hooks that
 * send what it writes to the file.
 */
static gboolean
install_copy(
	ClawtMailbox  *self,
	GError       **error
){
	/* before the trace goes on, though the trace would skip it anyway */
	if (!create_held_table(self->db, error))
		return FALSE;

	if (self->batch == NULL)
		self->batch = g_ptr_array_new_with_free_func(g_free);
	sqlite3_trace_v2(self->db, SQLITE_TRACE_STMT,
	                 (gint (*)(guint, gpointer, gpointer, gpointer))
	                 on_copy_statement, self);
	sqlite3_commit_hook(self->db, (gint (*)(gpointer))on_copy_commit, self);
	sqlite3_rollback_hook(self->db, (void (*)(gpointer))on_copy_rollback,
	                      self);

	return TRUE;
}

/* A fresh in-memory database, for a copy or a snapshot of the file. */
static sqlite3 *
memory_db_new(
	GError **error
){
	sqlite3 *db = NULL;

	/*
	 * FULLMUTEX: clawt_mailbox_turn_set_cli_session() is documented as
	 * callable from any thread, and now writes through the copy.
	 */
	if (sqlite3_open_v2(":memory:", &db,
	                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
	                    SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
		set_sqlite_error(error, db, "making the mailbox's working copy");
		sqlite3_close_v2(db);
		return NULL;
	}

	return db;
}

/* The whole of @from, read into a fresh in-memory database. */
static sqlite3 *
snapshot_of(
	sqlite3  *from,
	GError  **error
){
	sqlite3 *copy = memory_db_new(error);
	sqlite3_backup *backup;
	gint status;

	if (copy == NULL)
		return NULL;

	backup = sqlite3_backup_init(copy, "main", from, "main");
	if (backup == NULL) {
		set_sqlite_error(error, copy, "loading the mailbox");
		sqlite3_close_v2(copy);
		return NULL;
	}
	sqlite3_backup_step(backup, -1);
	status = sqlite3_backup_finish(backup);
	if (status != SQLITE_OK) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "loading the mailbox: %s", sqlite3_errstr(status));
		sqlite3_close_v2(copy);
		return NULL;
	}

	return copy;
}

/*
 * Moves @self onto an in-memory copy of the file it has open.  The file's
 * connection goes to self->file, for the writer.
 */
static gboolean
open_copy(
	ClawtMailbox  *self,
	GError       **error
){
	sqlite3 *copy = snapshot_of(self->db, error);

	if (copy == NULL)
		return FALSE;

	self->file = g_new0(MailboxFile, 1);
	self->file->db = self->db;
	self->file->agent_id = g_strdup(self->agent_id);
	self->db = copy;

	return install_copy(self, error);
}

/* A mailbox with no file of its own has nothing to copy or write back. */
static gboolean
path_is_memory(
	const gchar *path
){
	return path == NULL || *path == '\0' || g_strcmp0(path, ":memory:") == 0 ||
	       g_str_has_prefix(path, "file::memory:");
}

ClawtMailbox *
clawt_mailbox_new(const gchar *agent_id, const gchar *db_path, GError **error)
{
    g_return_val_if_fail(agent_id != NULL, NULL);
    g_return_val_if_fail(db_path != NULL, NULL);

    return clawt_mailbox_new_on_context(agent_id, db_path, NULL, error);
}

ClawtMailbox *
clawt_mailbox_new_on_context(const gchar   *agent_id,
                             const gchar   *db_path,
                             GMainContext  *context,
                             GError       **error)
{
    ClawtMailbox *self;
    g_autofree gchar *dir = NULL;

    g_return_val_if_fail(agent_id != NULL, NULL);
    g_return_val_if_fail(db_path != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_MAILBOX, NULL);

    /*
     * The context its answers arrive on, when it is not this thread's:
     * a daemon starting opens its fleet's mailboxes on worker threads
     * (VENTURE #718), whose thread-default is the process default, and
     * an embedded daemon's loop is not that one.
     */
    if (context != NULL) {
        g_main_context_unref(self->context);
        self->context = g_main_context_ref(context);
    }

    self->agent_id = g_strdup(agent_id);
    self->db_path = clawt_expand_path(db_path);

    /*
     * The same file, still closing behind a mailbox that went away (an
     * agent removed and added again): its last writes are queued ahead
     * of the close, and reading the file now would miss them.  Waits
     * for the writer only then -- never on the writer itself, which
     * would wait for its own job.
     */
    if (closing_pending(self->db_path) && !clawt_store_writer_is_current())
        clawt_store_writer_flush();

    dir = g_path_get_dirname(self->db_path);
    if (!clawt_agent_store_ready(self->db_path, error) ||
        !clawt_ensure_dir(dir, 0700, error)) {
        g_object_unref(self);
        return NULL;
    }

    /*
     * Opened, checked and migrated on the calling thread, once, as
     * before: this is where a mailbox comes into being (an agent added),
     * not a delivery path.  Everything after reads and writes the copy.
     */
    if (sqlite3_open(self->db_path, &self->db) == SQLITE_OK)
        set_busy_timeout(self->db);

    {
        g_autoptr(GError) schema_error = NULL;

        if (!apply_schema(self->db, &schema_error)) {
            /*
             * Only a file SQLite calls damaged is moved aside.  Anything
             * else is refused with the reason and the file left as it
             * is, so the agent's queue is still there once the disk has
             * room or the other connection lets go.
             */
            if (!schema_failure_is_corruption(self->db)) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "the mailbox %s could not be opened, and "
                            "nothing says it is damaged, so it is left as "
                            "it is: %s", self->db_path,
                            schema_error != NULL ? schema_error->message
                                                 : "no reason given");
                g_object_unref(self);
                return NULL;
            }

            if (!quarantine_and_recreate(self, error)) {
                g_object_unref(self);
                return NULL;
            }
        }
    }

    /* Mailboxes hold conversations, so nobody else gets to read them. */
    g_chmod(self->db_path, 0600);

    if (!path_is_memory(self->db_path) && !open_copy(self, error)) {
        g_object_unref(self);
        return NULL;
    }

    /* A mailbox with no file never holds a post, but leases still ask. */
    if (self->file == NULL && !create_held_table(self->db, error)) {
        g_object_unref(self);
        return NULL;
    }

    /* What a previous daemon left waiting out a backoff. */
    schedule_next_due(self);

    return self;
}

/* ── Opening on the store writer (VENTURE #416) ─────────────────── */

/*
 * One step of a deferred open, on the writer and then back on the
 * mailbox's context.  The first is the open itself; a later one is
 * only a fresh snapshot of the file (see open_landed()).
 */
typedef struct {
	MailboxFile  *file;       /* not owned: the close job comes after */
	gchar        *db_path;
	gboolean      first;      /* the open, not a snapshot */
	gint          writes_at;  /* the copy's commits pushed before it */
	GWeakRef      mailbox;
	GMainContext *context;    /* owned */

	/* the answer */
	gboolean      ok;
	gchar        *error;
	gint64        rows;       /* in the file when it opened */
	sqlite3      *snapshot;   /* owned until taken */
} MailboxOpen;

static void
mailbox_open_free(
	gpointer data
){
	MailboxOpen *open = data;

	g_free(open->db_path);
	g_weak_ref_clear(&open->mailbox);
	g_clear_pointer(&open->context, g_main_context_unref);
	g_free(open->error);
	if (open->snapshot != NULL)
		sqlite3_close_v2(open->snapshot);
	g_free(open);
}

static gboolean open_landed(gpointer data);

/*
 * How much the file holds that a copy would have to be given: its rows,
 * and where the turn numbers have got to.  A closed turn's row is deleted
 * and its number is not used again, so a file with no rows left still has
 * that number; a copy starting from one gave a new turn an old turn's.
 */
static gint64
file_rows(
	sqlite3 *db
){
	sqlite3_stmt *stmt = NULL;
	gint64 rows = 0;

	if (sqlite3_prepare_v2(db,
	        "SELECT (SELECT COUNT(*) FROM items) +"
	        "       (SELECT COUNT(*) FROM turns) +"
	        "       COALESCE((SELECT seq FROM sqlite_sequence"
	        "                 WHERE name = 'turns'), 0)", -1, &stmt,
	        NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW)
		rows = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);

	return rows;
}

/*
 * On the writer: what clawt_mailbox_new() does on its caller's thread --
 * the directory, the open, the schema (or a quarantine), the mode -- and
 * a snapshot when the file holds anything.  Ahead of every write the
 * copy makes, because this job was pushed first.
 */
static void
mailbox_open_run(
	gpointer data
){
	MailboxOpen *open = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	sqlite3 *db = NULL;

	if (open->first) {
		dir = g_path_get_dirname(open->db_path);
		if (!clawt_agent_store_ready(open->db_path, &error) ||
		    !clawt_ensure_dir(dir, 0700, &error))
			goto refused;

		if (sqlite3_open(open->db_path, &db) == SQLITE_OK)
			set_busy_timeout(db);

		{
			g_autoptr(GError) schema_error = NULL;

			if (!apply_schema(db, &schema_error)) {
				/* Damaged is moved aside; "could not say" is refused. */
				if (!schema_failure_is_corruption(db)) {
					g_set_error(&error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
					            "the mailbox %s could not be opened, and "
					            "nothing says it is damaged, so it is "
					            "left as it is: %s", open->db_path,
					            schema_error != NULL
					            ? schema_error->message
					            : "no reason given");
					if (db != NULL)
						sqlite3_close_v2(db);
					goto refused;
				}

				if (!file_quarantine_and_recreate(open->file->agent_id,
				                                  open->db_path, &db,
				                                  &error)) {
					if (db != NULL)
						sqlite3_close_v2(db);
					goto refused;
				}
			}
		}

		/* Mailboxes hold conversations, so nobody else gets to read them. */
		g_chmod(open->db_path, 0600);

		/* the jobs behind this one write through it */
		open->file->db = db;
		open->rows = file_rows(db);
	}

	if (open->file->db == NULL) {
		g_set_error_literal(&error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		                    "the mailbox file is not open");
		goto refused;
	}

	if (!open->first || open->rows > 0) {
		open->snapshot = snapshot_of(open->file->db, &error);
		if (open->snapshot == NULL)
			goto refused;
	}

	open->ok = TRUE;
	clawt_store_writer_return(open->context, open_landed, open,
	                          mailbox_open_free);
	return;

refused:
	open->error = g_strdup(error != NULL ? error->message : "unknown error");
	clawt_store_writer_return(open->context, open_landed, open,
	                          mailbox_open_free);
}

static void
mailbox_open_push(
	ClawtMailbox *self,
	gboolean      first
){
	MailboxOpen *open = g_new0(MailboxOpen, 1);

	open->file = self->file;
	open->db_path = g_strdup(self->db_path);
	open->first = first;
	open->writes_at = g_atomic_int_get(&self->writes_pushed);
	g_weak_ref_init(&open->mailbox, self);
	open->context = g_main_context_ref(self->context);

	/* the destroy notify is the landing's: the job only hands it on */
	clawt_store_writer_push(mailbox_open_run, open, NULL);
}

/*
 * The copy replaced by @loaded, a snapshot of the file taken after
 * every write the copy had pushed: the same rows, plus what the file had
 * before.  The held list is the copy's own and moves across.
 */
static void
swap_copy(
	ClawtMailbox *self,
	sqlite3      *loaded
){
	sqlite3 *old = self->db;
	g_autoptr(GPtrArray) held = g_ptr_array_new_with_free_func(g_free);
	sqlite3_stmt *stmt = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	if (sqlite3_prepare_v2(old, "SELECT id FROM temp.held", -1, &stmt,
	                       NULL) == SQLITE_OK)
		while (sqlite3_step(stmt) == SQLITE_ROW)
			g_ptr_array_add(held, g_strdup(column_text(stmt, 0)));
	sqlite3_finalize(stmt);

	sqlite3_trace_v2(old, 0, NULL, NULL);
	sqlite3_commit_hook(old, NULL, NULL);
	sqlite3_rollback_hook(old, NULL, NULL);

	self->db = loaded;
	if (!install_copy(self, &error))
		g_warning("mailbox %s: its loaded copy has no held list: %s",
		          self->agent_id, error->message);
	for (i = 0; i < held->len; i++)
		held_row(self, g_ptr_array_index(held, i), TRUE);

	sqlite3_close_v2(old);
}

/* The pending items a copy that just gained the file's rows now holds. */
static void
announce_pending(
	ClawtMailbox *self
){
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	sqlite3_stmt *stmt = NULL;
	guint i;

	if (sqlite3_prepare_v2(self->db,
	        "SELECT id FROM items WHERE state = ?"
	        " ORDER BY priority DESC, created_at ASC", -1, &stmt,
	        NULL) == SQLITE_OK) {
		sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
		while (sqlite3_step(stmt) == SQLITE_ROW)
			g_ptr_array_add(ids, g_strdup(column_text(stmt, 0)));
	}
	sqlite3_finalize(stmt);

	emit_depth_changed(self);
	for (i = 0; i < ids->len; i++)
		g_signal_emit(self, signals[SIGNAL_ITEM_ADDED], 0,
		              g_ptr_array_index(ids, i));
}

/*
 * On the mailbox's context: a step of the open has answered.
 *
 * A file with nothing in it is exactly the copy, which started empty
 * with the same schema, so there is nothing to load.  One with rows is
 * loaded by swapping in a snapshot -- but only a snapshot taken after
 * every write the copy has pushed, or the swap would lose them.  When
 * the copy wrote meanwhile, another snapshot is asked for, behind those
 * writes; it converges as soon as one lands between two writes, which
 * for a mailbox nobody has started is at once.
 */
static gboolean
open_landed(
	gpointer data
){
	MailboxOpen *open = data;
	g_autoptr(ClawtMailbox) self = g_weak_ref_get(&open->mailbox);

	if (self == NULL)
		return G_SOURCE_REMOVE;

	if (!open->ok) {
		self->loading = FALSE;
		self->unopened = TRUE;
		g_warning("agent %s: its mailbox could not be opened: %s",
		          self->agent_id, open->error);
		g_signal_emit(self, signals[SIGNAL_OPENED], 0, FALSE, open->error);
		return G_SOURCE_REMOVE;
	}

	if (open->snapshot != NULL) {
		if (g_atomic_int_get(&self->writes_pushed) != open->writes_at) {
			mailbox_open_push(self, FALSE);
			return G_SOURCE_REMOVE;
		}

		swap_copy(self, g_steal_pointer(&open->snapshot));
		self->loading = FALSE;
		announce_pending(self);
		/* What a previous daemon left waiting out a backoff. */
		schedule_next_due(self);
	} else {
		self->loading = FALSE;
	}

	g_signal_emit(self, signals[SIGNAL_OPENED], 0, TRUE, NULL);
	return G_SOURCE_REMOVE;
}

ClawtMailbox *
clawt_mailbox_new_deferred(const gchar *agent_id, const gchar *db_path)
{
	ClawtMailbox *self;
	g_autoptr(GError) error = NULL;

	g_return_val_if_fail(agent_id != NULL, NULL);
	g_return_val_if_fail(db_path != NULL, NULL);

	/* nothing to defer: no file */
	if (path_is_memory(db_path))
		return clawt_mailbox_new(agent_id, db_path, NULL);

	self = g_object_new(CLAWT_TYPE_MAILBOX, NULL);
	self->agent_id = g_strdup(agent_id);
	self->db_path = clawt_expand_path(db_path);

	/*
	 * The copy, empty and with the schema, at once: in memory, so no
	 * disk is touched here.  The file it will be written to is opened
	 * on the writer, by the job pushed below -- ahead of the first write
	 * the copy sends there.
	 */
	self->db = memory_db_new(&error);
	if (self->db == NULL || !apply_schema(self->db, &error)) {
		g_warning("agent %s: its mailbox could not be made: %s", agent_id,
		          error != NULL ? error->message : "unknown");
		g_object_unref(self);
		return NULL;
	}

	self->file = g_new0(MailboxFile, 1);
	self->file->agent_id = g_strdup(agent_id);
	self->loading = TRUE;

	if (!install_copy(self, &error)) {
		g_warning("agent %s: its mailbox could not be made: %s", agent_id,
		          error->message);
		g_object_unref(self);
		return NULL;
	}

	mailbox_open_push(self, TRUE);

	return self;
}

gboolean
clawt_mailbox_is_loading(ClawtMailbox *self)
{
	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);

	return self->loading;
}

void
clawt_mailbox_set_policy(ClawtMailbox        *self,
                         guint                max_depth,
                         ClawtOverflowPolicy  overflow,
                         guint                max_attempts,
                         guint                lease_seconds,
                         guint                backoff_seconds,
                         guint                default_ttl_seconds)
{
    g_return_if_fail(CLAWT_IS_MAILBOX(self));

    self->max_depth = max_depth;
    self->overflow = overflow;
    self->max_attempts = max_attempts;
    self->lease_seconds = lease_seconds;
    self->backoff_seconds = backoff_seconds;
    self->default_ttl_seconds = default_ttl_seconds;
}

/* ── Posting ─────────────────────────────────────────────────────── */

static gboolean
drop_oldest_low_priority(ClawtMailbox *self)
{
    sqlite3_stmt *stmt = NULL;
    gboolean dropped = FALSE;

    /*
     * Lowest band first, then oldest.  Dropping the newest would discard
     * exactly the message somebody just sent and is waiting on.
     */
    if (sqlite3_prepare_v2(self->db,
            "DELETE FROM items WHERE id = ("
            "  SELECT id FROM items WHERE state = ?"
            "  ORDER BY priority ASC, created_at ASC LIMIT 1)",
            -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
    dropped = (sqlite3_step(stmt) == SQLITE_DONE) &&
              (sqlite3_changes(self->db) > 0);
    sqlite3_finalize(stmt);

    return dropped;
}

gboolean
clawt_mailbox_check_room(ClawtMailbox *self, GError **error)
{
    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);

    /*
     * What it took would be in memory only, for an agent that is a shadow
     * until the daemon starts again -- and that restart loses it.
     */
    if (self->unopened) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "%s's mailbox could not be opened, so the message was "
                    "not queued; the daemon's log says why", self->agent_id);
        return FALSE;
    }

    if (self->max_depth == 0)
        return TRUE;

    if (clawt_mailbox_depth(self) < self->max_depth)
        return TRUE;

    switch (self->overflow) {
    case CLAWT_OVERFLOW_DROP_OLDEST:
        /* Only a waiting item can be dropped, never one being worked on. */
        if (count_state(self, CLAWT_MAILBOX_PENDING) > 0)
            return TRUE;
        break;

    case CLAWT_OVERFLOW_BLOCK_SENDER:
        /*
         * A different error from reject, deliberately.  Nothing here
         * blocks a thread -- a daemon that stalled on a full queue would
         * stall every other agent with it -- so "block the sender" means
         * telling the sender to come back, and it has to be
         * distinguishable from "this was refused" or a caller cannot know
         * whether retrying is pointless.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_BUSY,
                    "%s's mailbox is full (%u items); try again shortly",
                    self->agent_id, self->max_depth);
        return FALSE;

    case CLAWT_OVERFLOW_REJECT:
    default:
        break;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_FULL,
                "%s's mailbox is full (%u items); the message was not queued",
                self->agent_id, self->max_depth);
    return FALSE;
}

static gboolean
enforce_capacity(ClawtMailbox *self, GError **error)
{
    if (!clawt_mailbox_check_room(self, error))
        return FALSE;

    if (self->max_depth == 0 || clawt_mailbox_depth(self) < self->max_depth)
        return TRUE;

    /* Full and still taking: drop-oldest. */
    if (!drop_oldest_low_priority(self)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_FULL,
                    "%s's mailbox is full (%u items); the message was not "
                    "queued", self->agent_id, self->max_depth);
        return FALSE;
    }

    /*
     * Logged, always.  A queue that silently discards is a queue that
     * loses work nobody notices until much later.
     */
    g_warning("mailbox %s: full at %u items; dropped the oldest "
              "low-priority message to make room",
              self->agent_id, self->max_depth);
    return TRUE;
}

/*
 * A post, plain or held (clawt-mailbox-private.h).
 *
 * Held, the item goes into temp.held before its INSERT, so there is no
 * moment a lease could take it, and the entry the writer reports on is
 * in the table before the commit that pushes the job.  "item-added" then
 * waits for the file (held_landed()); the depth changes now, because the
 * item is in the queue now -- counted against the mailbox's limit like
 * any other.
 */
static gchar *
post_item(ClawtMailbox      *self,
          ClawtMailboxItem  *item,
          gboolean           hold,
          GError           **error)
{
    sqlite3_stmt *stmt = NULL;
    const gchar *key;
    const gchar *id;
    gint64 expires_at;
    gint rc;
    PostingHeld posting = { 0 };

    key = clawt_mailbox_item_get_idempotency_key(item);
    id = clawt_mailbox_item_get_id(item);

    /*
     * An idempotency key makes posting at-most-once.  A tool call that
     * timed out on the agent's side but succeeded here will be retried, and
     * without this that retry enqueues a second copy and the work happens
     * twice.
     */
    if (key != NULL) {
        sqlite3_stmt *check = NULL;
        gchar *existing = NULL;

        if (sqlite3_prepare_v2(self->db,
                "SELECT id FROM items WHERE idempotency_key = ?",
                -1, &check, NULL) == SQLITE_OK) {
            sqlite3_bind_text(check, 1, key, -1, SQLITE_TRANSIENT);

            if (sqlite3_step(check) == SQLITE_ROW)
                existing = g_strdup(column_text(check, 0));

            sqlite3_finalize(check);
        }

        if (existing != NULL)
            return existing;
    }

    if (!enforce_capacity(self, error))
        return NULL;

    expires_at = clawt_mailbox_item_get_expires_at(item);
    if (expires_at == 0 && self->default_ttl_seconds > 0)
        expires_at = now_seconds() + self->default_ttl_seconds;

    if (sqlite3_prepare_v2(self->db,
            "INSERT INTO items (id, sender, recipient, body, room, task_id,"
            " reply_to, subject, idempotency_key, priority, state, depth,"
            " attempts, created_at, not_before, expires_at, invites_reply,"
			" request_room, request_origin, request_task, model, composed,"
			" one_way, consult, room_round, chain, message_id,"
			" operator_typed, replays, stuck_since, review_of, brief)"
            " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,"
            "?,?,?)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "queueing a message");
        return NULL;
    }

    sqlite3_bind_text(stmt, 1, clawt_mailbox_item_get_id(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, clawt_mailbox_item_get_from(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, clawt_mailbox_item_get_to(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, clawt_mailbox_item_get_body(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, clawt_mailbox_item_get_room(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, clawt_mailbox_item_get_task_id(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, clawt_mailbox_item_get_reply_to(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, clawt_mailbox_item_get_subject(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 10, (gint)clawt_mailbox_item_get_priority(item));
    sqlite3_bind_int(stmt, 11, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_int(stmt, 12, clawt_mailbox_item_get_depth(item));
    sqlite3_bind_int(stmt, 13, 0);
    sqlite3_bind_int64(stmt, 14, clawt_mailbox_item_get_created_at(item));
    sqlite3_bind_int64(stmt, 15, clawt_mailbox_item_get_not_before(item));
    sqlite3_bind_int64(stmt, 16, expires_at);
    sqlite3_bind_int(stmt, 17,
                     clawt_mailbox_item_get_invites_reply(item) ? 1 : 0);
	sqlite3_bind_text(stmt, 18, clawt_mailbox_item_get_request_room(item),
		-1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 19, clawt_mailbox_item_get_request_origin(item),
		-1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 20, clawt_mailbox_item_get_request_task(item),
		-1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 21, clawt_mailbox_item_get_model(item), -1,
                      SQLITE_TRANSIENT);
	sqlite3_bind_int(stmt, 22, clawt_mailbox_item_get_composed(item) ? 1 : 0);
	sqlite3_bind_int(stmt, 23, clawt_mailbox_item_get_one_way(item) ? 1 : 0);
	sqlite3_bind_int(stmt, 24, clawt_mailbox_item_get_consult(item) ? 1 : 0);
	sqlite3_bind_int(stmt, 25, (gint)clawt_mailbox_item_get_round(item));
	sqlite3_bind_text(stmt, 26, clawt_mailbox_item_get_chain(item), -1,
		SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 27, clawt_mailbox_item_get_message_id(item), -1,
		SQLITE_TRANSIENT);
	sqlite3_bind_int(stmt, 28,
		clawt_mailbox_item_get_operator_typed(item) ? 1 : 0);
	/*
	 * Kept as the item says (VENTURE #230): a turn the daemon resumes
	 * after a restart posts its note already counted as a replay, so a
	 * second cut is not resumed again.  Every other item is new, at 0.
	 */
	sqlite3_bind_int(stmt, 29, (gint)clawt_mailbox_item_get_replays(item));
	sqlite3_bind_int64(stmt, 30, clawt_mailbox_item_get_stuck_since(item));
	sqlite3_bind_int(stmt, 31, (gint)clawt_mailbox_item_get_review_of(item));
	sqlite3_bind_int(stmt, 32, (gint)clawt_mailbox_item_get_brief(item));

	/*
	 * Held: in temp.held and in the table first.  An id already held is
	 * a second post of the same item, which the INSERT refuses anyway,
	 * and must not disturb the first one's entry.
	 */
	if (hold) {
		gboolean fresh;

		g_mutex_lock(&self->held->lock);
		fresh = !g_hash_table_contains(self->held->posts, id);
		if (fresh)
			g_hash_table_insert(self->held->posts, g_strdup(id),
			                    g_new0(HeldPost, 1));
		g_mutex_unlock(&self->held->lock);

		if (fresh && !held_row(self, id, TRUE)) {
			held_forget(self, id);
			fresh = FALSE;
		}
		hold = fresh;
	}

	if (hold) {
		posting.self = self;
		posting.id = id;
		g_private_set(&posting_held, &posting);
	}

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

	if (hold)
		g_private_set(&posting_held, NULL);

    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, self->db, "queueing a message");
		if (hold) {
			held_release_row(self, id);
			held_forget(self, id);
		}
        return NULL;
    }

	/*
	 * Held, but no job carries it: the INSERT ran inside a transaction
	 * somebody else opened, and its commit comes later.  Nothing would
	 * report on it, so it is released now rather than held for ever;
	 * the caller is told it is on disk only when that commit is.
	 */
	if (hold && !posting.taken) {
		g_warning("mailbox %s: message %s was posted inside a transaction "
		          "and is not held for its file", self->agent_id, id);
		held_release_row(self, id);
		held_forget(self, id);
		hold = FALSE;
	}

	if (!hold)
		g_signal_emit(self, signals[SIGNAL_ITEM_ADDED], 0, id);
    emit_depth_changed(self);

    return g_strdup(id);
}

gboolean
clawt_mailbox_has_key(ClawtMailbox *self, const gchar *key)
{
	sqlite3_stmt *stmt = NULL;
	gboolean found;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);

	if (sqlite3_prepare_v2(self->db,
	        "SELECT 1 FROM items WHERE idempotency_key = ?", -1, &stmt,
	        NULL) != SQLITE_OK)
		return FALSE;

	sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
	found = sqlite3_step(stmt) == SQLITE_ROW;
	sqlite3_finalize(stmt);

	return found;
}

gchar *
clawt_mailbox_post(ClawtMailbox *self, ClawtMailboxItem *item, GError **error)
{
    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);
    g_return_val_if_fail(item != NULL, NULL);

    return post_item(self, item, FALSE, error);
}

gchar *
clawt_mailbox_post_held(ClawtMailbox      *self,
                        ClawtMailboxItem  *item,
                        GError           **error)
{
	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);
	g_return_val_if_fail(item != NULL, NULL);

	/* no file, nothing to wait for */
	return post_item(self, item, self->file != NULL, error);
}

/* Drops @id's entry, answering nobody: only before anyone can wait on it. */
static void
held_forget(
	ClawtMailbox *self,
	const gchar  *id
){
	gpointer key = NULL;
	gpointer value = NULL;

	g_mutex_lock(&self->held->lock);
	if (g_hash_table_steal_extended(self->held->posts, id, &key, &value)) {
		g_free(key);
		held_post_free(value);
	}
	g_mutex_unlock(&self->held->lock);
}

gboolean
clawt_mailbox_is_held(ClawtMailbox *self,
                      const gchar  *id)
{
	gboolean held;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);

	if (id == NULL)
		return FALSE;

	g_mutex_lock(&self->held->lock);
	held = g_hash_table_contains(self->held->posts, id);
	g_mutex_unlock(&self->held->lock);

	return held;
}

/*
 * A GTask whose callback lands on the mailbox's context.
 *
 * g_task_new() takes the thread-default context, and under an embedded
 * daemon that is the global default nobody iterates: msg.send's and a
 * delegation's deferred replies were never sent, and each task kept the
 * reference it held for ever (VENTURE #782).  The mailbox knows where
 * its answers belong, so the context is named here, where the task is
 * made, rather than at each caller.
 */
static GTask *
task_on_context(ClawtMailbox        *self,
                gpointer             source,
                GAsyncReadyCallback  callback,
                gpointer             user_data)
{
	GTask *task;

	if (self->context != NULL)
		g_main_context_push_thread_default(self->context);

	task = g_task_new(source, NULL, callback, user_data);

	if (self->context != NULL)
		g_main_context_pop_thread_default(self->context);

	return task;
}

void
clawt_mailbox_landed_async(ClawtMailbox        *self,
                           const gchar         *id,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
	g_autoptr(GTask) task = NULL;
	HeldPost *post;

	g_return_if_fail(CLAWT_IS_MAILBOX(self));

	/*
	 * No source object: a sender waiting on a post must not keep the
	 * mailbox alive, and finalize answers whoever is still waiting.
	 */
	task = task_on_context(self, NULL, callback, user_data);
	g_task_set_source_tag(task, clawt_mailbox_landed_async);

	g_mutex_lock(&self->held->lock);
	post = (id != NULL) ? g_hash_table_lookup(self->held->posts, id) : NULL;
	if (post != NULL) {
		/*
		 * Answered by held_landed(), even when the writer has already
		 * reported: the item is released or withdrawn there first, so a
		 * sender never hears "queued" for an item a lease cannot take.
		 */
		post->waiters = g_slist_prepend(post->waiters,
		                                g_steal_pointer(&task));
		g_mutex_unlock(&self->held->lock);
		return;
	}
	g_mutex_unlock(&self->held->lock);

	/* not held: plain, landed, or unknown; nothing of it on its way */
	g_task_return_boolean(task, TRUE);
}

gboolean
clawt_mailbox_landed_finish(GAsyncResult  *result,
                            GError       **error)
{
	g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

void
clawt_mailbox_test_fail_writes(ClawtMailbox *self,
                               guint         count)
{
	g_return_if_fail(CLAWT_IS_MAILBOX(self));

	if (self->file != NULL)
		g_atomic_int_set(&self->file->fail_writes, (gint)count);
}

/* ── Leasing ─────────────────────────────────────────────────────── */

/*
 * Marks @item leased and hands it out, or frees it and returns NULL.
 *
 * Shared by the two ways of choosing an item, so "leased" means one
 * thing however the item was picked.
 */
static ClawtMailboxItem *
mark_leased(ClawtMailbox *self, ClawtMailboxItem *item, guint lease_seconds)
{
    sqlite3_stmt *stmt = NULL;
    gint64 deadline;

    if (lease_seconds == 0)
        lease_seconds = self->lease_seconds > 0 ? self->lease_seconds : 300;

    deadline = now_seconds() + lease_seconds;

    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET state = ?, lease_expires_at = ?,"
            " attempts = attempts + 1 WHERE id = ? AND state = ?",
            -1, &stmt, NULL) != SQLITE_OK) {
        clawt_mailbox_item_free(item);
        return NULL;
    }

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_LEASED);
    sqlite3_bind_int64(stmt, 2, deadline);
    sqlite3_bind_text(stmt, 3, clawt_mailbox_item_get_id(item), -1,
                      SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, CLAWT_MAILBOX_PENDING);

    /*
     * Nothing is handed out unless the lease is durably recorded.  The
     * alternative -- returning the item anyway -- means the next caller
     * leases the same message, and two agents work on it believing they
     * are the only one.
     */
    if (!step_write(self, stmt, "leasing a message", NULL)) {
        g_warning("mailbox %s: a lease could not be recorded; the message "
                  "stays queued", self->agent_id);
        clawt_mailbox_item_free(item);
        return NULL;
    }

    clawt_mailbox_item_set_state(item, CLAWT_MAILBOX_LEASED);
    clawt_mailbox_item_set_attempts(item,
        clawt_mailbox_item_get_attempts(item) + 1);

    g_signal_emit(self, signals[SIGNAL_ITEM_LEASED], 0,
                  clawt_mailbox_item_get_id(item));

    return item;
}

/*
 * The next deliverable item, or the deliverable item called @id.
 *
 * Highest priority band first, oldest first within it, and nothing
 * whose not_before is still in the future.  not_before is how both
 * "deliver this later" and the retry backoff are expressed, so there is
 * one mechanism rather than two -- and a lease by id asks the same
 * question, so an item in backoff cannot be taken early by naming it.
 * Nor a held post (temp.held), whose file does not have it yet: its
 * sender has not been told it is queued, and it may yet be withdrawn.
 */
static ClawtMailboxItem *
select_deliverable(ClawtMailbox *self, const gchar *id)
{
    sqlite3_stmt *stmt = NULL;
    ClawtMailboxItem *item = NULL;
    gint64 now = now_seconds();

    if (sqlite3_prepare_v2(self->db,
            id == NULL
            ? "SELECT " SELECT_COLUMNS " FROM items"
              " WHERE state = ? AND (not_before = 0 OR not_before <= ?)"
              "   AND (expires_at = 0 OR expires_at > ?)"
              "   AND id NOT IN (SELECT id FROM temp.held)"
              " ORDER BY priority DESC, created_at ASC LIMIT 1"
            : "SELECT " SELECT_COLUMNS " FROM items"
              " WHERE state = ? AND (not_before = 0 OR not_before <= ?)"
              "   AND (expires_at = 0 OR expires_at > ?)"
              "   AND id NOT IN (SELECT id FROM temp.held) AND id = ?",
            -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_int64(stmt, 2, now);
    sqlite3_bind_int64(stmt, 3, now);

    if (id != NULL)
        sqlite3_bind_text(stmt, 4, id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        item = item_from_row(stmt);

    sqlite3_finalize(stmt);

    return item;
}

ClawtMailboxItem *
clawt_mailbox_lease(ClawtMailbox *self, guint lease_seconds)
{
    ClawtMailboxItem *item;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);

    item = select_deliverable(self, NULL);

    if (item == NULL)
        return NULL;

    return mark_leased(self, item, lease_seconds);
}

ClawtMailboxItem *
clawt_mailbox_lease_id(ClawtMailbox *self, const gchar *id,
                       guint lease_seconds)
{
    ClawtMailboxItem *item;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);
    g_return_val_if_fail(id != NULL, NULL);

    item = select_deliverable(self, id);

    if (item == NULL)
        return NULL;

    return mark_leased(self, item, lease_seconds);
}

static gboolean
item_is_in_state(ClawtMailbox      *self,
                 const gchar       *id,
                 ClawtMailboxState  state)
{
    sqlite3_stmt *stmt = NULL;
    gboolean matched = FALSE;

    if (sqlite3_prepare_v2(self->db, "SELECT state FROM items WHERE id = ?",
                           -1, &stmt, NULL) != SQLITE_OK)
        return FALSE;

    sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        matched = (sqlite3_column_int(stmt, 0) == (gint)state);

    sqlite3_finalize(stmt);
    return matched;
}

gboolean
clawt_mailbox_ack(ClawtMailbox *self, const gchar *id, GError **error)
{
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    /*
     * Only a leased item may be acknowledged.  An ack arriving after the
     * lease expired refers to work that has already been handed to somebody
     * else, and honouring it would mark that second delivery done before it
     * had happened.
     */
    if (!item_is_in_state(self, id, CLAWT_MAILBOX_LEASED)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s is not leased; it cannot be acknowledged", id);
        return FALSE;
    }

    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET state = ?, lease_expires_at = 0 WHERE id = ?",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "acknowledging a message");
        return FALSE;
    }

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_ACKED);
    sqlite3_bind_text(stmt, 2, id, -1, SQLITE_TRANSIENT);

    if (!step_write(self, stmt, "acknowledging a message", error))
        return FALSE;

    g_signal_emit(self, signals[SIGNAL_ITEM_ACKED], 0, id);
    emit_depth_changed(self);

    return TRUE;
}

gboolean
clawt_mailbox_discard(ClawtMailbox *self, const gchar *id, GError **error)
{
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    /*
     * A leased one is on its way to the agent this moment, and an
     * acknowledged one has been there: neither can be taken back, and
     * saying so is the difference between "gone" and "too late".
     */
    if (!item_is_in_state(self, id, CLAWT_MAILBOX_PENDING) &&
        !item_is_in_state(self, id, CLAWT_MAILBOX_DEAD)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s is not waiting and is not a dead letter; "
                    "there is nothing to discard", id);
        return FALSE;
    }

    /* The state again in the write: a drain may have leased it since. */
    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET state = ?1, lease_expires_at = 0"
            " WHERE id = ?2 AND state IN (?3, ?4)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "discarding a message");
        return FALSE;
    }

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_ACKED);
    sqlite3_bind_text(stmt, 2, id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_int(stmt, 4, CLAWT_MAILBOX_DEAD);

    if (!step_write(self, stmt, "discarding a message", error))
        return FALSE;

    if (sqlite3_changes(self->db) == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s was handed over just now; it is too late to "
                    "discard it", id);
        return FALSE;
    }

    emit_depth_changed(self);

    return TRUE;
}

gboolean
clawt_mailbox_nack(ClawtMailbox  *self,
                   const gchar   *id,
                   const gchar   *reason,
                   GError       **error)
{
    g_autoptr(ClawtMailboxItem) item = NULL;
    sqlite3_stmt *stmt = NULL;
    gboolean exhausted;
    gint64 retry_at;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    if (!item_is_in_state(self, id, CLAWT_MAILBOX_LEASED)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s is not leased; it cannot be returned", id);
        return FALSE;
    }

    item = clawt_mailbox_get(self, id);
    if (item == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "message %s does not exist", id);
        return FALSE;
    }

    exhausted = (self->max_attempts > 0) &&
                ((guint)clawt_mailbox_item_get_attempts(item) >=
                 self->max_attempts);

    if (exhausted) {
        if (sqlite3_prepare_v2(self->db,
                "UPDATE items SET state = ?, last_error = ?,"
                " lease_expires_at = 0 WHERE id = ?",
                -1, &stmt, NULL) != SQLITE_OK) {
            set_sqlite_error(error, self->db, "dead-lettering a message");
            return FALSE;
        }

        sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_DEAD);
        sqlite3_bind_text(stmt, 2, reason, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, id, -1, SQLITE_TRANSIENT);

        if (!step_write(self, stmt, "dead-lettering a message", error))
            return FALSE;

        /*
         * Dead-lettered, never dropped.  A message that failed five times
         * is usually a bug worth looking at, and deleting it destroys the
         * evidence.
         */
        g_warning("mailbox %s: message %s failed %d times and was "
                  "dead-lettered: %s",
                  self->agent_id, id, clawt_mailbox_item_get_attempts(item),
                  reason != NULL ? reason : "no reason given");

        g_signal_emit(self, signals[SIGNAL_ITEM_DEAD_LETTERED], 0, id);
        emit_depth_changed(self);

        return TRUE;
    }

    /*
     * Exponential backoff with jitter.  Without the jitter, a dependency
     * that failed for every queued message brings them all back at the same
     * instant, and the retry storm looks exactly like the original problem.
     */
    if (self->backoff_seconds == 0) {
        /*
         * Zero means retry immediately, the same way zero means "no limit"
         * for max_depth and the TTL.  Substituting a default here instead
         * would make a config asking for immediate retries quietly wait
         * half a minute, which is a hard thing to notice and a harder one
         * to explain.
         */
        retry_at = 0;
    } else {
        guint attempts = (guint)clawt_mailbox_item_get_attempts(item);
        guint delay = self->backoff_seconds << MIN(attempts, 6);
        guint jitter = g_random_int_range(0, (gint)MAX(delay / 4, 1));

        retry_at = now_seconds() + delay + jitter;
    }

    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET state = ?, not_before = ?, last_error = ?,"
            " lease_expires_at = 0 WHERE id = ?",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "returning a message to the queue");
        return FALSE;
    }

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_int64(stmt, 2, retry_at);
    sqlite3_bind_text(stmt, 3, reason, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, id, -1, SQLITE_TRANSIENT);

    if (!step_write(self, stmt, "returning a message to the queue", error))
        return FALSE;

    schedule_due(self, retry_at);

    return TRUE;
}

gboolean
clawt_mailbox_unlease(ClawtMailbox *self, const gchar *id, GError **error)
{
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    if (!item_is_in_state(self, id, CLAWT_MAILBOX_LEASED)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s is not leased; it cannot be put back", id);
        return FALSE;
    }

    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET state = ?, "
            " attempts = CASE WHEN attempts > 0 THEN attempts - 1 ELSE 0 END,"
            " not_before = 0, last_error = NULL, lease_expires_at = 0"
            " WHERE id = ? AND state = ?",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "putting a message back");
        return FALSE;
    }

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_text(stmt, 2, id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, CLAWT_MAILBOX_LEASED);

    if (!step_write(self, stmt, "putting a message back", error))
        return FALSE;

    if (sqlite3_changes(self->db) == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s is not leased; it cannot be put back", id);
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_mailbox_keep_to_forward(ClawtMailbox  *self,
                              const gchar   *id,
                              GError       **error)
{
	sqlite3_stmt *stmt = NULL;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
	g_return_val_if_fail(id != NULL, FALSE);

	if (sqlite3_prepare_v2(self->db,
			"UPDATE items SET to_forward = 1 WHERE id = ? AND state IN (?, ?)",
			-1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "keeping a message to pass on");
		return FALSE;
	}

	sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int(stmt, 2, CLAWT_MAILBOX_PENDING);
	sqlite3_bind_int(stmt, 3, CLAWT_MAILBOX_LEASED);

	if (!step_write(self, stmt, "keeping a message to pass on", error))
		return FALSE;

	if (sqlite3_changes(self->db) == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
		            "message %s is not waiting, so it cannot be kept to pass "
		            "on", id);
		return FALSE;
	}

	return TRUE;
}

gboolean
clawt_mailbox_set_item_brief(ClawtMailbox  *self,
                             const gchar   *id,
                             guint          brief,
                             GError       **error)
{
	sqlite3_stmt *stmt = NULL;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
	g_return_val_if_fail(id != NULL, FALSE);

	if (sqlite3_prepare_v2(self->db,
			"UPDATE items SET brief = ? WHERE id = ?",
			-1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "changing a message's brief");
		return FALSE;
	}

	sqlite3_bind_int(stmt, 1, (gint)brief);
	sqlite3_bind_text(stmt, 2, id, -1, SQLITE_TRANSIENT);

	if (!step_write(self, stmt, "changing a message's brief", error))
		return FALSE;

	if (sqlite3_changes(self->db) == 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
		            "there is no message %s", id);
		return FALSE;
	}

	return TRUE;
}

gboolean
clawt_mailbox_move_item(ClawtMailbox  *self,
                        const gchar   *id,
                        const gchar   *room,
                        const gchar   *task_id,
                        GError       **error)
{
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);
    g_return_val_if_fail(room != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET room = ?, task_id = ?"
            " WHERE id = ? AND state = ?",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "moving a message");
        return FALSE;
    }

    sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, task_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, CLAWT_MAILBOX_PENDING);

    if (!step_write(self, stmt, "moving a message", error))
        return FALSE;

    if (sqlite3_changes(self->db) == 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s is not waiting, so it cannot be moved", id);
        return FALSE;
    }

    return TRUE;
}

gboolean
clawt_mailbox_drop(ClawtMailbox  *self,
                   const gchar   *id,
                   const gchar   *reason,
                   GError       **error)
{
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET state = ?, last_error = ?,"
            " lease_expires_at = 0 WHERE id = ? AND state IN (?, ?)",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "dropping a message");
        return FALSE;
    }

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_DEAD);
    sqlite3_bind_text(stmt, 2, reason, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_int(stmt, 5, CLAWT_MAILBOX_LEASED);

    if (!step_write(self, stmt, "dropping a message", error))
        return FALSE;

    if (sqlite3_changes(self->db) == 0) {
        if (item_is_in_state(self, id, CLAWT_MAILBOX_DEAD))
            return TRUE;

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s is not waiting, so it cannot be dropped", id);
        return FALSE;
    }

    g_info("mailbox %s: message %s was not delivered: %s",
           self->agent_id, id,
           reason != NULL ? reason : "no reason given");
    g_signal_emit(self, signals[SIGNAL_ITEM_DEAD_LETTERED], 0, id);
    emit_depth_changed(self);
    return TRUE;
}

gboolean
clawt_mailbox_requeue(ClawtMailbox *self, const gchar *id, GError **error)
{
    sqlite3_stmt *stmt = NULL;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    if (!item_is_in_state(self, id, CLAWT_MAILBOX_DEAD)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_STATE,
                    "message %s is not a dead letter", id);
        return FALSE;
    }

    /*
     * Attempts reset to zero.  Requeueing is a deliberate act after
     * somebody fixed whatever was broken, so it should get a full set of
     * tries rather than dying again on the next failure.
     *
     * And a full lifetime.  One that died of its age kept the expiry
     * that killed it, so the next lease expired it again and the requeue
     * had reported success for nothing.
     */
    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET state = ?1, attempts = 0, not_before = 0,"
            " last_error = NULL,"
            " expires_at = CASE WHEN expires_at > 0 THEN ?3 ELSE 0 END"
            " WHERE id = ?2",
            -1, &stmt, NULL) != SQLITE_OK) {
        set_sqlite_error(error, self->db, "requeueing a message");
        return FALSE;
    }

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_text(stmt, 2, id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, self->default_ttl_seconds > 0
        ? now_seconds() + self->default_ttl_seconds : 0);

    if (!step_write(self, stmt, "requeueing a message", error))
        return FALSE;

    schedule_due(self, 0);
    emit_depth_changed(self);

    return TRUE;
}

/* ── Reading ─────────────────────────────────────────────────────── */

GPtrArray *
clawt_mailbox_list(ClawtMailbox *self, ClawtMailboxFilter *filter)
{
    ClawtMailboxFilter defaults = { CLAWT_MAILBOX_PENDING, 0, TRUE };
    g_autofree gchar *sql = NULL;
    sqlite3_stmt *stmt = NULL;
    GPtrArray *items;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);

    if (filter == NULL)
        filter = &defaults;

    items = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_mailbox_item_free);

    /*
     * The deferral clause is built independently of the state clause.
     * It used to be appended only when a state filter was present, so
     * listing every state silently included items that are not due yet --
     * the one combination no caller happened to use.
     */
    sql = g_strdup_printf(
        "SELECT " SELECT_COLUMNS " FROM items%s%s%s"
        " ORDER BY priority DESC, created_at ASC%s",
        (filter->state >= 0 || !filter->include_future) ? " WHERE " : "",
        filter->state >= 0 ? "state = ?" : "",
        !filter->include_future
            ? (filter->state >= 0 ? " AND (not_before = 0 OR not_before <="
                                    " strftime('%s','now'))"
                                  : "(not_before = 0 OR not_before <="
                                    " strftime('%s','now'))")
            : "",
        filter->limit > 0 ? " LIMIT ?" : "");

    if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return items;

    {
        gint index = 1;

        if (filter->state >= 0)
            sqlite3_bind_int(stmt, index++, filter->state);
        if (filter->limit > 0)
            sqlite3_bind_int(stmt, index++, (gint)filter->limit);
    }

    while (sqlite3_step(stmt) == SQLITE_ROW)
        g_ptr_array_add(items, item_from_row(stmt));

    sqlite3_finalize(stmt);

    return items;
}

ClawtMailboxItem *
clawt_mailbox_get(ClawtMailbox *self, const gchar *id)
{
    sqlite3_stmt *stmt = NULL;
    ClawtMailboxItem *item = NULL;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);
    g_return_val_if_fail(id != NULL, NULL);

    if (sqlite3_prepare_v2(self->db,
            "SELECT " SELECT_COLUMNS " FROM items WHERE id = ?",
            -1, &stmt, NULL) != SQLITE_OK)
        return NULL;

    sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) == SQLITE_ROW)
        item = item_from_row(stmt);

    sqlite3_finalize(stmt);
    return item;
}

GPtrArray *
clawt_mailbox_dead_letters(ClawtMailbox *self)
{
    ClawtMailboxFilter filter = { CLAWT_MAILBOX_DEAD, 0, TRUE };

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);

    return clawt_mailbox_list(self, &filter);
}

/* ── Sweeps ──────────────────────────────────────────────────────── */

/*
 * clawt_mailbox_purge_expired_into() asks for RETURNING.  Refused here, an
 * older SQLite is told of; there, nothing would ever expire.
 */
#if SQLITE_VERSION_NUMBER < 3035000
#error "the mailbox needs SQLite 3.35 or newer (DELETE ... RETURNING)"
#endif

/* Orders items by when they were queued, the oldest first. */
static gint
compare_created_at(gconstpointer a, gconstpointer b)
{
	gint64 first = clawt_mailbox_item_get_created_at(
		*(ClawtMailboxItem *const *)a);
	gint64 second = clawt_mailbox_item_get_created_at(
		*(ClawtMailboxItem *const *)b);

	return (first > second) - (first < second);
}

guint
clawt_mailbox_purge_expired(ClawtMailbox *self)
{
	return clawt_mailbox_purge_expired_into(self, NULL);
}

guint
clawt_mailbox_purge_expired_into(ClawtMailbox *self, GPtrArray *removed_items)
{
	g_autoptr(GPtrArray) gone = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_mailbox_item_free);
    sqlite3_stmt *stmt = NULL;
    guint removed = 0;
	gint status;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), 0);

	/*
	 * RETURNING hands out what is deleted, in no order.  The statement is
	 * over, and written to the file, at SQLITE_DONE: of one that stops
	 * before that nothing was removed.
	 */
    if (sqlite3_prepare_v2(self->db,
            "DELETE FROM items WHERE expires_at > 0 AND expires_at <= ?"
            " AND state IN (?, ?) RETURNING " SELECT_COLUMNS,
            -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_int64(stmt, 1, now_seconds());
    sqlite3_bind_int(stmt, 2, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_int(stmt, 3, CLAWT_MAILBOX_FAILED);

	while ((status = sqlite3_step(stmt)) == SQLITE_ROW)
		g_ptr_array_add(gone, item_from_row(stmt));

	if (status == SQLITE_DONE)
		removed = gone->len;

    sqlite3_finalize(stmt);

	if (removed > 0 && removed_items != NULL) {
		g_ptr_array_sort(gone, compare_created_at);
		g_ptr_array_extend_and_steal(removed_items, g_steal_pointer(&gone));
	}

    if (removed > 0) {
        g_info("mailbox %s: %u message(s) expired unread", self->agent_id,
               removed);
        emit_depth_changed(self);
    }

    /*
     * Acknowledged messages are reaped too, once they are older than the
     * retention window.
     *
     * A queue only ever added rows before this: an acknowledged item was
     * left in place for ever, so a busy agent's mailbox.db grew by one
     * permanent row per message handled and never shrank.  The record of
     * what was said lives in the room transcript and the event log, which
     * is where anybody looks for it -- keeping a second copy in the queue
     * bought nothing.
     *
     * Dead letters are deliberately not swept: they are there to be
     * looked at.
     */
    {
        sqlite3_stmt *acked = NULL;
        gint64 cutoff = now_seconds() - (gint64)ACKED_RETENTION_SECONDS;

        if (sqlite3_prepare_v2(self->db,
                "DELETE FROM items WHERE state = ? AND created_at <= ?"
                /*
                 * Never an item an open turn record names: recovery
                 * hands it back by flipping this row, and a row reaped
                 * underneath it would turn a cut turn the agent could
                 * have rerun into an "interrupted" notice.
                 */
                " AND id NOT IN (SELECT item FROM turn_items)",
                -1, &acked, NULL) == SQLITE_OK) {
            sqlite3_bind_int(acked, 1, CLAWT_MAILBOX_ACKED);
            sqlite3_bind_int64(acked, 2, cutoff);

            if (sqlite3_step(acked) == SQLITE_DONE)
                removed += (guint)sqlite3_changes(self->db);

            sqlite3_finalize(acked);
        }
    }

    return removed;
}

guint
clawt_mailbox_reclaim_expired_leases(ClawtMailbox *self)
{
    sqlite3_stmt *stmt = NULL;
    guint reclaimed = 0;

    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), 0);

    /*
     * This is what recovers work from an agent that died holding it: the
     * item goes back to pending with its attempt already counted, so a
     * repeatedly-crashing agent eventually dead-letters the message that
     * kills it rather than looping on it for ever.
     */
    if (sqlite3_prepare_v2(self->db,
            "UPDATE items SET state = ?, lease_expires_at = 0"
            " WHERE state = ? AND lease_expires_at > 0"
            "   AND lease_expires_at <= ?",
            -1, &stmt, NULL) != SQLITE_OK)
        return 0;

    sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
    sqlite3_bind_int(stmt, 2, CLAWT_MAILBOX_LEASED);
    sqlite3_bind_int64(stmt, 3, now_seconds());

    if (sqlite3_step(stmt) == SQLITE_DONE)
        reclaimed = (guint)sqlite3_changes(self->db);

    sqlite3_finalize(stmt);

    if (reclaimed > 0) {
        g_info("mailbox %s: reclaimed %u message(s) whose lease expired",
               self->agent_id, reclaimed);
        schedule_due(self, 0);
    }

    return reclaimed;
}

/* ── Turn records ────────────────────────────────────────────────── */

/*
 * A delivery is acknowledged at the socket, so after the ack the queue
 * no longer knows about it -- and libreclaw's queue is in memory, so a
 * process that dies mid-turn takes the turn with it.  These rows are
 * what survives: one per delivery the agent was handed and has not
 * finished, naming the items it carried and whether the turn has acted
 * outward yet.  The next start reads them back and decides, per turn,
 * between one rerun and an "interrupted" notice.
 */

void
clawt_turn_record_free(
	ClawtTurnRecord *record
){
	if (record == NULL)
		return;

	g_free(record->room);
	g_strfreev(record->items);
	g_free(record->outward);
	g_free(record->reason);
	g_free(record->from);
	g_free(record->body);
	g_free(record->cli_session);
	g_strfreev(record->left);
	g_free(record);
}

/* Runs one statement with no result, for BEGIN / COMMIT / ROLLBACK. */
static gboolean
exec_simple(
	ClawtMailbox  *self,
	const gchar   *sql,
	GError       **error
){
	if (sqlite3_exec(self->db, sql, NULL, NULL, NULL) == SQLITE_OK)
		return TRUE;

	set_sqlite_error(error, self->db, sql);
	return FALSE;
}

/* UPDATE @table SET @column = @to WHERE @column = @from. */
static gboolean
replace_value(
	ClawtMailbox  *self,
	const gchar   *table,
	const gchar   *column,
	const gchar   *from,
	const gchar   *to,
	GError       **error
){
	g_autofree gchar *sql = g_strdup_printf(
		"UPDATE %s SET %s = ?1 WHERE %s = ?2", table, column, column);
	sqlite3_stmt *stmt = NULL;

	if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "renaming an agent in the queue");
		return FALSE;
	}

	sqlite3_bind_text(stmt, 1, to, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, from, -1, SQLITE_TRANSIENT);

	return step_write(self, stmt, "renaming an agent in the queue", error);
}

/* A chain with @from as one of its members, named @to; or %NULL. */
static gchar *
rename_in_chain(
	const gchar *chain,
	const gchar *from,
	const gchar *to
){
	g_auto(GStrv) members = NULL;
	guint i;

	if (!clawt_round_chain_has(chain, from))
		return NULL;

	members = g_strsplit(chain, ",", -1);
	for (i = 0; members[i] != NULL; i++) {
		if (g_strcmp0(members[i], from) != 0)
			continue;
		g_free(members[i]);
		members[i] = g_strdup(to);
	}

	return g_strjoinv(",", members);
}

gboolean
clawt_mailbox_rename_agent(
	ClawtMailbox  *self,
	const gchar   *from,
	const gchar   *to,
	GError       **error
){
	static const struct {
		const gchar *table;
		const gchar *column;
		gboolean     chain;
	} places[] = {
		{ "items", "sender", FALSE },
		{ "items", "recipient", FALSE },
		{ "items", "room", FALSE },
		{ "items", "request_room", FALSE },
		{ "items", "request_origin", FALSE },
		{ "items", "chain", TRUE },
		{ "turns", "room", FALSE },
	};
	guint i;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
	g_return_val_if_fail(from != NULL && to != NULL, FALSE);

	if (!exec_simple(self, "BEGIN IMMEDIATE", error))
		return FALSE;

	/*
	 * Read, then written with the new value spelled out: a function of
	 * ours in the UPDATE would run on the copy and not on the file, which
	 * is given the statement as text.
	 */
	for (i = 0; i < G_N_ELEMENTS(places); i++) {
		g_autofree gchar *sql = g_strdup_printf(
			"SELECT DISTINCT %s FROM %s WHERE %s IS NOT NULL",
			places[i].column, places[i].table, places[i].column);
		g_autoptr(GPtrArray) values = g_ptr_array_new_with_free_func(g_free);
		sqlite3_stmt *stmt = NULL;
		guint j;

		if (sqlite3_prepare_v2(self->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
			set_sqlite_error(error, self->db,
			                 "reading the agents in the queue");
			goto failed;
		}
		while (sqlite3_step(stmt) == SQLITE_ROW)
			g_ptr_array_add(values, g_strdup(column_text(stmt, 0)));
		sqlite3_finalize(stmt);

		for (j = 0; j < values->len; j++) {
			const gchar *value = g_ptr_array_index(values, j);
			g_autofree gchar *renamed = NULL;

			if (places[i].chain)
				renamed = rename_in_chain(value, from, to);
			else if (g_strcmp0(value, from) == 0)
				renamed = g_strdup(to);
			else
				renamed = clawt_room_id_rename_agent(value, from, to);

			if (renamed != NULL &&
			    !replace_value(self, places[i].table, places[i].column,
			                   value, renamed, error))
				goto failed;
		}
	}

	if (exec_simple(self, "COMMIT", error))
		return TRUE;

failed:
	exec_simple(self, "ROLLBACK", NULL);
	return FALSE;
}

gint64
clawt_mailbox_turn_open(
	ClawtMailbox        *self,
	const gchar         *room_id,
	const gchar * const *item_ids,
	guint                replays,
	GError             **error
){
	sqlite3_stmt *stmt = NULL;
	gint64 turn;
	guint i;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), 0);
	g_return_val_if_fail(item_ids != NULL && item_ids[0] != NULL, 0);

	/*
	 * One transaction, so a record is never on disk without the items
	 * it names: recovery would read a turn with nothing to hand back as
	 * a turn whose message was purged, and report a loss that is not
	 * one.
	 */
	if (!exec_simple(self, "BEGIN IMMEDIATE", error))
		return 0;

	/*
	 * A copy still waiting for its file (clawt_mailbox_new_deferred())
	 * does not know the ids the file has given its turns, so the id the
	 * copy would pick is not the one the file would: the record is
	 * written with an id of its own, from a range no file reaches by
	 * counting, and both agree on it.  Otherwise the file picks the same
	 * id the copy does, and the statement is what it always was.
	 */
	if (self->loading) {
		sqlite3_stmt *max = NULL;
		gint64 next = G_GINT64_CONSTANT(1) << 40;

		if (sqlite3_prepare_v2(self->db, "SELECT MAX(id) FROM turns", -1,
		                       &max, NULL) == SQLITE_OK &&
		    sqlite3_step(max) == SQLITE_ROW &&
		    sqlite3_column_int64(max, 0) >= next)
			next = sqlite3_column_int64(max, 0) + 1;
		sqlite3_finalize(max);

		if (sqlite3_prepare_v2(self->db,
				"INSERT INTO turns (room, replays, opened_at, id)"
				" VALUES (?, ?, ?, ?)",
				-1, &stmt, NULL) == SQLITE_OK)
			sqlite3_bind_int64(stmt, 4, next);
	} else {
		sqlite3_prepare_v2(self->db,
			"INSERT INTO turns (room, replays, opened_at) VALUES (?, ?, ?)",
			-1, &stmt, NULL);
	}

	if (stmt == NULL) {
		set_sqlite_error(error, self->db, "recording a turn");
		exec_simple(self, "ROLLBACK", NULL);
		return 0;
	}

	sqlite3_bind_text(stmt, 1, room_id, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int(stmt, 2, (gint)replays);
	sqlite3_bind_int64(stmt, 3, g_get_real_time());

	if (!step_write(self, stmt, "recording a turn", error)) {
		exec_simple(self, "ROLLBACK", NULL);
		return 0;
	}

	turn = (gint64)sqlite3_last_insert_rowid(self->db);

	for (i = 0; item_ids[i] != NULL; i++) {
		if (sqlite3_prepare_v2(self->db,
				"INSERT INTO turn_items (turn, item, position)"
				" VALUES (?, ?, ?)",
				-1, &stmt, NULL) != SQLITE_OK) {
			set_sqlite_error(error, self->db, "recording a turn's items");
			exec_simple(self, "ROLLBACK", NULL);
			return 0;
		}

		sqlite3_bind_int64(stmt, 1, turn);
		sqlite3_bind_text(stmt, 2, item_ids[i], -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(stmt, 3, (gint)i);

		if (!step_write(self, stmt, "recording a turn's items", error)) {
			exec_simple(self, "ROLLBACK", NULL);
			return 0;
		}
	}

	if (!exec_simple(self, "COMMIT", error)) {
		exec_simple(self, "ROLLBACK", NULL);
		return 0;
	}

	return turn;
}

gboolean
clawt_mailbox_turn_mark_outward(
	ClawtMailbox  *self,
	gint64         turn,
	const gchar   *what,
	GError       **error
){
	sqlite3_stmt *stmt = NULL;
	g_autofree gchar *current = NULL;
	g_autofree gchar *updated = NULL;
	gboolean found = FALSE;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
	g_return_val_if_fail(what != NULL && *what != '\0', FALSE);

	if (sqlite3_prepare_v2(self->db,
			"SELECT outward FROM turns WHERE id = ?",
			-1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "reading a turn record");
		return FALSE;
	}

	sqlite3_bind_int64(stmt, 1, turn);

	if (sqlite3_step(stmt) == SQLITE_ROW) {
		found = TRUE;
		current = g_strdup(column_text(stmt, 0));
	}

	sqlite3_finalize(stmt);

	if (!found) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			"no open turn record %" G_GINT64_FORMAT, turn);
		return FALSE;
	}

	/*
	 * What it did, each kind once: the notice lists it, and "sent a
	 * message to the operator" forty times over says nothing the first
	 * one did not.
	 */
	if (current != NULL && *current != '\0') {
		g_auto(GStrv) done = g_strsplit(current, ", ", -1);

		if (g_strv_contains((const gchar * const *)done, what))
			return TRUE;
		updated = g_strconcat(current, ", ", what, NULL);
	} else {
		updated = g_strdup(what);
	}

	if (sqlite3_prepare_v2(self->db,
			"UPDATE turns SET outward = ? WHERE id = ?",
			-1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "marking a turn outward");
		return FALSE;
	}

	sqlite3_bind_text(stmt, 1, updated, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 2, turn);

	return step_write(self, stmt, "marking a turn outward", error);
}

/* Deletes one record and its item list. */
static gboolean
delete_turn(
	ClawtMailbox  *self,
	gint64         turn,
	GError       **error
){
	static const gchar *statements[] = {
		"DELETE FROM turn_items WHERE turn = ?",
		"DELETE FROM turns WHERE id = ?"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(statements); i++) {
		sqlite3_stmt *stmt = NULL;

		if (sqlite3_prepare_v2(self->db, statements[i], -1, &stmt,
				NULL) != SQLITE_OK) {
			set_sqlite_error(error, self->db, "closing a turn record");
			return FALSE;
		}

		sqlite3_bind_int64(stmt, 1, turn);

		if (!step_write(self, stmt, "closing a turn record", error))
			return FALSE;
	}

	return TRUE;
}

gboolean
clawt_mailbox_turn_close(
	ClawtMailbox  *self,
	gint64         turn,
	GError       **error
){
	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);

	if (!exec_simple(self, "BEGIN IMMEDIATE", error))
		return FALSE;

	if (!delete_turn(self, turn, error)) {
		exec_simple(self, "ROLLBACK", NULL);
		return FALSE;
	}

	if (!exec_simple(self, "COMMIT", error)) {
		exec_simple(self, "ROLLBACK", NULL);
		return FALSE;
	}

	return TRUE;
}

gboolean
clawt_mailbox_turn_join(
	ClawtMailbox  *self,
	gint64         into,
	gint64         from,
	GError       **error
){
	static const gchar *statements[] = {
		/* the items, after the ones already there, in their own order */
		"UPDATE turn_items SET turn = ?1, position = position +"
		" (SELECT COALESCE(MAX(position), -1) + 1 FROM turn_items"
		"  WHERE turn = ?1) WHERE turn = ?2",
		/* the higher replay count, so the join buys no extra rerun */
		"UPDATE turns SET replays = MAX(replays,"
		" COALESCE((SELECT replays FROM turns WHERE id = ?2), 0))"
		" WHERE id = ?1",
		/* and anything the steered part is marked as having done */
		"UPDATE turns SET outward = CASE"
		" WHEN (SELECT outward FROM turns WHERE id = ?2) IS NULL"
		"   OR (SELECT outward FROM turns WHERE id = ?2) = '' THEN outward"
		" WHEN outward IS NULL OR outward = ''"
		"   THEN (SELECT outward FROM turns WHERE id = ?2)"
		" ELSE outward || ', ' || (SELECT outward FROM turns WHERE id = ?2)"
		" END WHERE id = ?1",
		"DELETE FROM turns WHERE id = ?2"
	};
	guint i;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);

	if (into == from)
		return TRUE;

	if (!exec_simple(self, "BEGIN IMMEDIATE", error))
		return FALSE;

	/*
	 * The turn it would join is gone: handed back by a rescue
	 * (clawt_mailbox_turn_hand_back()) or closed.  Its items would be
	 * moved onto a record nothing will ever close or recover -- so the
	 * steered part is closed instead.  The turn that read it was rerun
	 * or finished, and either way these words are not run again.
	 */
	{
		sqlite3_stmt *stmt = NULL;
		gboolean exists = FALSE;

		if (sqlite3_prepare_v2(self->db, "SELECT 1 FROM turns WHERE id = ?",
				-1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, into);
			exists = sqlite3_step(stmt) == SQLITE_ROW;
			sqlite3_finalize(stmt);
		}

		if (!exists) {
			if (!delete_turn(self, from, error)) {
				exec_simple(self, "ROLLBACK", NULL);
				return FALSE;
			}
			if (!exec_simple(self, "COMMIT", error)) {
				exec_simple(self, "ROLLBACK", NULL);
				return FALSE;
			}
			return TRUE;
		}
	}

	for (i = 0; i < G_N_ELEMENTS(statements); i++) {
		sqlite3_stmt *stmt = NULL;

		if (sqlite3_prepare_v2(self->db, statements[i], -1, &stmt,
				NULL) != SQLITE_OK) {
			set_sqlite_error(error, self->db, "joining a turn record");
			exec_simple(self, "ROLLBACK", NULL);
			return FALSE;
		}

		sqlite3_bind_int64(stmt, 1, into);
		sqlite3_bind_int64(stmt, 2, from);

		if (!step_write(self, stmt, "joining a turn record", error)) {
			exec_simple(self, "ROLLBACK", NULL);
			return FALSE;
		}
	}

	if (!exec_simple(self, "COMMIT", error)) {
		exec_simple(self, "ROLLBACK", NULL);
		return FALSE;
	}

	return TRUE;
}

/* The items one record names, in the order they were delivered. */
static gchar **
turn_items(
	ClawtMailbox *self,
	gint64        turn
){
	sqlite3_stmt *stmt = NULL;
	GPtrArray *ids = g_ptr_array_new();

	if (sqlite3_prepare_v2(self->db,
			"SELECT item FROM turn_items WHERE turn = ? ORDER BY position",
			-1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, turn);

		while (sqlite3_step(stmt) == SQLITE_ROW)
			g_ptr_array_add(ids, g_strdup(column_text(stmt, 0)));

		sqlite3_finalize(stmt);
	}

	g_ptr_array_add(ids, NULL);
	return (gchar **)g_ptr_array_free(ids, FALSE);
}

GPtrArray *
clawt_mailbox_turn_list_open(
	ClawtMailbox *self
){
	sqlite3_stmt *stmt = NULL;
	GPtrArray *out;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);

	out = g_ptr_array_new_with_free_func(
		(GDestroyNotify)clawt_turn_record_free);

	if (sqlite3_prepare_v2(self->db,
			"SELECT id, room, replays, outward, opened_at, cli_session"
			" FROM turns ORDER BY id",
			-1, &stmt, NULL) != SQLITE_OK)
		return out;

	while (sqlite3_step(stmt) == SQLITE_ROW) {
		ClawtTurnRecord *record = g_new0(ClawtTurnRecord, 1);

		record->id = sqlite3_column_int64(stmt, 0);
		record->room = g_strdup(column_text(stmt, 1));
		record->replays = (guint)MAX(sqlite3_column_int(stmt, 2), 0);
		record->outward = g_strdup(column_text(stmt, 3));
		record->opened_at = sqlite3_column_int64(stmt, 4);
		record->cli_session = g_strdup(column_text(stmt, 5));
		g_ptr_array_add(out, record);
	}

	sqlite3_finalize(stmt);

	{
		guint i;

		for (i = 0; i < out->len; i++) {
			ClawtTurnRecord *record = g_ptr_array_index(out, i);
			g_autoptr(ClawtMailboxItem) first = NULL;

			record->items = turn_items(self, record->id);
			first = record->items[0] != NULL
				? clawt_mailbox_get(self, record->items[0]) : NULL;

			if (first != NULL) {
				record->from = g_strdup(clawt_mailbox_item_get_from(first));
				record->body = g_strdup(clawt_mailbox_item_get_body(first));
			}
		}
	}

	return out;
}

/*
 * Whether every item a cut turn carried can be handed back: still in
 * the queue, acknowledged (which is what a delivery leaves it), and not
 * past its own expiry.  Asked of the whole set before any is touched,
 * so a merged turn is handed back whole or not at all.
 */
static gboolean
items_can_return(
	ClawtMailbox  *self,
	gchar        **items,
	const gchar  **why
){
	gint64 now = now_seconds();
	guint i;

	if (items == NULL || items[0] == NULL) {
		*why = "the message it was answering is no longer in the queue";
		return FALSE;
	}

	for (i = 0; items[i] != NULL; i++) {
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_get(self, items[i]);

		if (item == NULL) {
			*why = "the message it was answering is no longer in the queue";
			return FALSE;
		}

		if (clawt_mailbox_item_get_state(item) != CLAWT_MAILBOX_ACKED) {
			*why = "the message it was answering is already back in the queue";
			return FALSE;
		}

		if (clawt_mailbox_item_get_expires_at(item) > 0 &&
			clawt_mailbox_item_get_expires_at(item) <= now) {
			*why = "the message it was answering has expired";
			return FALSE;
		}
	}

	return TRUE;
}

/*
 * The key a recovery pass groups records by (VENTURE #456): the room
 * and the CLI session, so one session id seen in two rooms is still two
 * resumes, one per room.  Joined by a newline, which neither a room id
 * nor a reported session id is expected to hold.
 */
static gchar *
session_group_key(
	ClawtTurnRecord *record
){
	return g_strdup_printf("%s\n%s",
		record->room != NULL ? record->room : "",
		record->cli_session != NULL ? record->cli_session : "");
}

/* Puts one acknowledged item back in the queue, counted as a replay. */
static gboolean
return_item(
	ClawtMailbox  *self,
	const gchar   *id,
	GError       **error
){
	sqlite3_stmt *stmt = NULL;

	if (sqlite3_prepare_v2(self->db,
			"UPDATE items SET state = ?, replays = replays + 1,"
			" not_before = 0, lease_expires_at = 0 WHERE id = ? AND state = ?",
			-1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "handing a cut turn back");
		return FALSE;
	}

	sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
	sqlite3_bind_text(stmt, 2, id, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int(stmt, 3, CLAWT_MAILBOX_ACKED);

	return step_write(self, stmt, "handing a cut turn back", error);
}

/*
 * Splits the items of @record into @back, which it hands back, and its
 * `left`, which stays, and gives the reason of the first of those.  @spent is
 * set when the session it ran in is not to be resumed.  An item that is
 * gone is not asked about: items_can_return() answers for the turn then, as
 * ever.
 */
static const gchar *
set_aside(
	ClawtMailbox      *self,
	ClawtTurnRecord   *record,
	GPtrArray         *back,
	ClawtTurnItemFunc  judge,
	gpointer           user_data,
	gboolean          *spent
){
	g_autoptr(GPtrArray) left = g_ptr_array_new();
	const gchar *why = NULL;
	guint i;

	for (i = 0; record->items[i] != NULL; i++) {
		g_autoptr(ClawtMailboxItem) item = clawt_mailbox_get(self,
			record->items[i]);
		const gchar *said = NULL;
		ClawtTurnItemFate fate = item != NULL
			? judge(self, item, &said, user_data) : CLAWT_TURN_ITEM_RETURNS;

		*spent = *spent || fate != CLAWT_TURN_ITEM_RETURNS;
		if (fate != CLAWT_TURN_ITEM_STAYS) {
			g_ptr_array_add(back, g_strdup(record->items[i]));
			continue;
		}

		if (why == NULL)
			why = said;
		g_ptr_array_add(left, g_strdup(record->items[i]));
	}

	if (left->len > 0) {
		g_ptr_array_add(left, NULL);
		record->left = (gchar **)g_ptr_array_steal(left, NULL);
	}

	return why;
}

/* Makes @record quote the first item it leaves behind, not its first. */
static void
quote_what_is_left(
	ClawtMailbox    *self,
	ClawtTurnRecord *record
){
	g_autoptr(ClawtMailboxItem) item = clawt_mailbox_get(self,
		record->left[0]);

	g_free(record->from);
	g_free(record->body);
	record->from = g_strdup(clawt_mailbox_item_get_from(item));
	record->body = g_strdup(clawt_mailbox_item_get_body(item));
}

/*
 * Settles every open record: what clawt_mailbox_turn_recover_full() and
 * clawt_mailbox_turn_recover_items() say, which differ in who is asked.
 */
static GPtrArray *
recover_turns(
	ClawtMailbox       *self,
	gboolean            replay,
	gboolean            resume,
	const gchar        *reason,
	ClawtTurnVetoFunc   veto,
	ClawtTurnItemFunc   judge,
	gpointer            user_data,
	GError            **error
){
	g_autoptr(GPtrArray) open = NULL;
	g_autoptr(GPtrArray) back = NULL;
	g_autoptr(GHashTable) carriers = NULL;
	g_autoptr(GHashTable) spent_sessions = NULL;
	guint i;
	gboolean any_returned = FALSE;

	open = clawt_mailbox_turn_list_open(self);

	if (open->len == 0)
		return g_steal_pointer(&open);

	/*
	 * One resume per (room, CLI session), VENTURE #456.  The agent names
	 * its session per room, and the record table writes it on every
	 * open record of that room, so a busy agent's room can hold several
	 * records in one session: the turn that was running and each message
	 * handed over behind it.  Resuming each would post one note apiece
	 * and the agent would carry the same turn on once per note.  The
	 * oldest record that passes every rule below carries the resume --
	 * records are read in id order, so that is the turn that was running
	 * -- and the later ones are settled with it (resumed_with).
	 *
	 * And a session whose cut turn acted outward is not resumed for any
	 * record of the group: carrying that session on is carrying that
	 * turn on, whichever record the note answers.  Those records fall
	 * back to the ordinary path, handed back once.  Nor is one that
	 * was at work which is over (VENTURE #1155), for the same reason,
	 * though something else of its turn goes back.
	 */
	carriers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	spent_sessions = g_hash_table_new_full(g_str_hash, g_str_equal,
		g_free, NULL);
	/* What each record hands back, in step with @open. */
	back = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_ptr_array_unref);

	for (i = 0; resume && i < open->len; i++) {
		ClawtTurnRecord *record = g_ptr_array_index(open, i);

		if (record->outward != NULL && *record->outward != '\0' &&
			record->cli_session != NULL && *record->cli_session != '\0')
			g_hash_table_add(spent_sessions,
				session_group_key(record));
	}

	/*
	 * One transaction for the lot.  Handing an item back and deleting
	 * the record that allowed it are one decision: a daemon killed
	 * between the two would find the record again on its next start,
	 * still saying "not yet rerun", and hand the same message over a
	 * second time.
	 */
	if (!exec_simple(self, "BEGIN IMMEDIATE", error))
		return NULL;

	/*
	 * Judged first and written after: whether a session is resumed
	 * depends on every record of it, the later ones too.
	 */
	for (i = 0; i < open->len; i++) {
		ClawtTurnRecord *record = g_ptr_array_index(open, i);
		GPtrArray *items = g_ptr_array_new_with_free_func(g_free);
		const gchar *why = NULL;

		g_ptr_array_add(back, items);

		/*
		 * The rule, in the order it is checked:
		 *
		 *   - a stop somebody asked for is not a crash, and the turn
		 *     it cut is not resumed behind their back;
		 *   - a turn that already acted outward is never rerun, since
		 *     a rerun would send, post or run it a second time;
		 *   - a turn that was itself a rerun is not rerun again, so a
		 *     message that kills the agent cannot loop;
		 *   - and the items have to still be there to hand back.
		 */
		if (!replay)
			why = reason != NULL ? reason : "it was stopped";
		else if (record->outward != NULL && *record->outward != '\0')
			why = "it had already acted outside the fleet";
		else if (record->replays > 0)
			why = "it was already handed back once after a restart";
		else if (judge != NULL) {
			gboolean spent = FALSE;
			const gchar *over = set_aside(self, record, items, judge,
				user_data, &spent);

			g_ptr_array_add(items, NULL);
			if (items->len == 1 && over != NULL)
				why = over;
			else if (items_can_return(self, (gchar **)items->pdata, &why))
				/* The rest goes back; this is why not all of it. */
				record->reason = g_strdup(over);
			else
				g_clear_pointer(&record->left, g_strfreev);

			if (record->left != NULL)
				quote_what_is_left(self, record);
			if (spent && record->cli_session != NULL &&
				*record->cli_session != '\0')
				g_hash_table_add(spent_sessions,
					session_group_key(record));
		} else {
			items_can_return(self, record->items, &why);

			/* And the caller's own reasons, which the queue cannot see. */
			if (why == NULL && veto != NULL)
				why = veto(self, record, user_data);
		}

		if (why != NULL) {
			g_free(record->reason);
			record->reason = g_strdup(why);
			g_ptr_array_set_size(items, 0);
		} else if (judge == NULL) {
			guint j;

			for (j = 0; record->items[j] != NULL; j++)
				g_ptr_array_add(items, g_strdup(record->items[j]));
			g_ptr_array_add(items, NULL);
		}
	}

	for (i = 0; i < open->len; i++) {
		ClawtTurnRecord *record = g_ptr_array_index(open, i);
		GPtrArray *items = g_ptr_array_index(back, i);
		gboolean returns = items->len > 1;
		g_autofree gchar *group = NULL;
		guint j;

		/*
		 * Resumed rather than handed back (VENTURE #230), when the
		 * agent said which CLI session the turn ran in: that session
		 * already holds the message and whatever the turn did with it,
		 * so the caller sends a short note carrying it on instead of
		 * the message again.  Every rule above still applies first --
		 * a turn that acted outward is not resumed either, since a
		 * resumed turn can repeat what it was in the middle of.
		 */
		if (resume && record->cli_session != NULL &&
			*record->cli_session != '\0')
			group = session_group_key(record);

		if (returns && group != NULL &&
			!g_hash_table_contains(spent_sessions, group)) {
			ClawtTurnRecord *carrier = g_hash_table_lookup(carriers, group);

			/*
			 * The first of its group resumes; the rest ride on it.
			 * Their items stay acknowledged, as the carrier's do: the
			 * one note quotes them, so nothing they said is lost and
			 * nothing is handed over twice.
			 */
			if (carrier != NULL) {
				record->resumed_with = carrier->id;
			} else {
				record->resumed = TRUE;
				g_hash_table_insert(carriers, g_steal_pointer(&group),
					record);
			}
		} else if (returns) {
			for (j = 0; j + 1 < items->len; j++)
				if (!return_item(self, g_ptr_array_index(items, j), error)) {
					exec_simple(self, "ROLLBACK", NULL);
					return NULL;
				}
			record->redelivered = TRUE;
			any_returned = TRUE;
		}

		if (!delete_turn(self, record->id, error)) {
			exec_simple(self, "ROLLBACK", NULL);
			return NULL;
		}
	}

	if (!exec_simple(self, "COMMIT", error)) {
		exec_simple(self, "ROLLBACK", NULL);
		return NULL;
	}

	if (any_returned)
		emit_depth_changed(self);

	return g_steal_pointer(&open);
}

GPtrArray *
clawt_mailbox_turn_recover(
	ClawtMailbox       *self,
	gboolean            replay,
	const gchar        *reason,
	ClawtTurnVetoFunc   veto,
	gpointer            veto_data,
	GError            **error
){
	return clawt_mailbox_turn_recover_full(self, replay, FALSE, reason, veto,
		veto_data, error);
}

GPtrArray *
clawt_mailbox_turn_recover_full(
	ClawtMailbox       *self,
	gboolean            replay,
	gboolean            resume,
	const gchar        *reason,
	ClawtTurnVetoFunc   veto,
	gpointer            veto_data,
	GError            **error
){
	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);

	return recover_turns(self, replay, resume, reason, veto, NULL, veto_data,
		error);
}

GPtrArray *
clawt_mailbox_turn_recover_items(
	ClawtMailbox       *self,
	gboolean            replay,
	const gchar        *reason,
	ClawtTurnItemFunc   judge,
	gpointer            user_data,
	GError            **error
){
	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);
	g_return_val_if_fail(judge != NULL, NULL);

	return recover_turns(self, replay, TRUE, reason, NULL, judge, user_data,
		error);
}

/* ── The CLI session a turn ran in (VENTURE #230) ────────────────── */

/*
 * One UPDATE through self->db.  For a mailbox with a file that is the
 * in-memory copy (VENTURE #361), opened FULLMUTEX so a call from another
 * thread is serialized with the owner's, and the commit hook hands the
 * write to the store writer like any other.  It used to open a second
 * connection to the file for this one statement, which is what kept it
 * off the main context; with the copy there is no file on this path.
 */
static gboolean
write_cli_session(
	ClawtMailbox  *self,
	const gchar   *room_id,
	const gchar   *cli_session,
	GError       **error
){
	sqlite3_stmt *stmt = NULL;

	if (sqlite3_prepare_v2(self->db,
			"UPDATE turns SET cli_session = ?1 WHERE room IS ?2"
			" AND cli_session IS NOT ?1",
			-1, &stmt, NULL) != SQLITE_OK) {
		set_sqlite_error(error, self->db, "recording a turn's session");
		return FALSE;
	}

	sqlite3_bind_text(stmt, 1, cli_session, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, room_id, -1, SQLITE_TRANSIENT);

	return step_write(self, stmt, "recording a turn's session", error);
}

gboolean
clawt_mailbox_turn_set_cli_session(
	ClawtMailbox  *self,
	const gchar   *room_id,
	const gchar   *cli_session,
	GError       **error
){
	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), FALSE);
	g_return_val_if_fail(cli_session != NULL, FALSE);

	/* an in-memory mailbox has no next daemon to resume for */
	if (self->file == NULL)
		return TRUE;

	return write_cli_session(self, room_id, cli_session, error);
}

/* On the writer, after the session's write: the caller hears back. */
static void
cli_session_written_run(
	gpointer data
){
	/* GTask returns to the mailbox's context (task_on_context()) */
	g_task_return_boolean(G_TASK(data), TRUE);
}

void
clawt_mailbox_turn_set_cli_session_async(
	ClawtMailbox        *self,
	const gchar         *room_id,
	const gchar         *cli_session,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error = NULL;

	g_return_if_fail(CLAWT_IS_MAILBOX(self));
	g_return_if_fail(cli_session != NULL);

	task = task_on_context(self, self, callback, user_data);
	g_task_set_source_tag(task, clawt_mailbox_turn_set_cli_session_async);

	if (self->file == NULL) {
		g_task_return_boolean(task, TRUE);
		return;
	}

	if (!write_cli_session(self, room_id, cli_session, &error)) {
		g_task_return_error(task, error);
		return;
	}

	/*
	 * Answered once the writer has run everything up to and including
	 * this write: the same order guarantee a caller had when the write
	 * itself ran on a worker.
	 */
	clawt_store_writer_push(cli_session_written_run,
	                        g_steal_pointer(&task), g_object_unref);
}

gboolean
clawt_mailbox_turn_set_cli_session_finish(
	ClawtMailbox  *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

guint
clawt_mailbox_turn_hand_back(
	ClawtMailbox  *self,
	const gchar   *room_id,
	const gchar   *model,
	GError       **error
){
	return clawt_mailbox_turn_hand_back_full(self, room_id, 0, model, error);
}

static guint hand_back(ClawtMailbox *self, const gchar *room_id, gint64 turn,
	gboolean keep_model, const gchar *model, GError **error);

guint
clawt_mailbox_turn_hand_back_full(
	ClawtMailbox  *self,
	const gchar   *room_id,
	gint64         turn,
	const gchar   *model,
	GError       **error
){
	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), 0);

	return hand_back(self, room_id, turn, FALSE, model, error);
}

guint
clawt_mailbox_turn_return_untaken(
	ClawtMailbox  *self,
	gint64         turn,
	GError       **error
){
	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), 0);
	g_return_val_if_fail(turn > 0, 0);

	/*
	 * The model the items were queued with stays: a delivery that was
	 * never taken is handed over again exactly as it was, a routine's or
	 * a delegation's per-turn model included (VENTURE #429).
	 */
	return hand_back(self, NULL, turn, TRUE, NULL, error);
}

/*
 * The one transaction both hand-backs are: the items back to pending,
 * the record gone.  @keep_model leaves each item's model as it was;
 * otherwise @model replaces it.
 */
static guint
hand_back(
	ClawtMailbox  *self,
	const gchar   *room_id,
	gint64         turn,
	gboolean       keep_model,
	const gchar   *model,
	GError       **error
){
	g_autoptr(GPtrArray) open = NULL;
	ClawtTurnRecord *record = NULL;
	const gchar *why = NULL;
	sqlite3_stmt *stmt = NULL;
	guint returned = 0;
	guint i;

	open = clawt_mailbox_turn_list_open(self);

	/*
	 * The running turn's own record when the caller names it -- the
	 * agent knows which it is.  Otherwise the newest open record in the
	 * room, which is the running turn's unless a delivery is waiting to
	 * hear whether it was steered: that one has an open record of its
	 * own, newer than the turn it is asking to join, and handing it back
	 * would rerun the wrong message.
	 */
	for (i = 0; i < open->len; i++) {
		ClawtTurnRecord *candidate = g_ptr_array_index(open, i);

		if (turn > 0) {
			if (candidate->id == turn)
				record = candidate;
			continue;
		}

		if (g_strcmp0(candidate->room, room_id) == 0 &&
			(record == NULL || candidate->opened_at >= record->opened_at))
			record = candidate;
	}

	if (record == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			"there is no running turn in that room to run again");
		return 0;
	}

	if (record->outward != NULL && *record->outward != '\0')
		why = "it has already acted outside the fleet, so running it again "
			"could do that twice";
	else
		items_can_return(self, record->items, &why);

	if (why != NULL) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
			"the turn cannot be run again: %s", why);
		return 0;
	}

	if (!exec_simple(self, "BEGIN IMMEDIATE", error))
		return 0;

	for (i = 0; record->items[i] != NULL; i++) {
		if (sqlite3_prepare_v2(self->db, keep_model
				? "UPDATE items SET state = ?1, not_before = 0,"
				  " lease_expires_at = 0 WHERE id = ?3 AND state = ?4"
				: "UPDATE items SET state = ?1, model = ?2, not_before = 0,"
				  " lease_expires_at = 0 WHERE id = ?3 AND state = ?4",
				-1, &stmt, NULL) != SQLITE_OK) {
			set_sqlite_error(error, self->db, "handing a turn back");
			exec_simple(self, "ROLLBACK", NULL);
			return 0;
		}

		sqlite3_bind_int(stmt, 1, CLAWT_MAILBOX_PENDING);
		if (!keep_model)
			sqlite3_bind_text(stmt, 2, model, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 3, record->items[i], -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(stmt, 4, CLAWT_MAILBOX_ACKED);

		if (!step_write(self, stmt, "handing a turn back", error)) {
			exec_simple(self, "ROLLBACK", NULL);
			return 0;
		}

		returned++;
	}

	if (!delete_turn(self, record->id, error)) {
		exec_simple(self, "ROLLBACK", NULL);
		return 0;
	}

	if (!exec_simple(self, "COMMIT", error)) {
		exec_simple(self, "ROLLBACK", NULL);
		return 0;
	}

	emit_depth_changed(self);

	return returned;
}

guint
clawt_mailbox_turn_count_open(
	ClawtMailbox *self
){
	sqlite3_stmt *stmt = NULL;
	guint count = 0;

	g_return_val_if_fail(CLAWT_IS_MAILBOX(self), 0);

	if (sqlite3_prepare_v2(self->db, "SELECT COUNT(*) FROM turns", -1,
			&stmt, NULL) != SQLITE_OK)
		return 0;

	if (sqlite3_step(stmt) == SQLITE_ROW)
		count = (guint)sqlite3_column_int(stmt, 0);

	sqlite3_finalize(stmt);
	return count;
}

const gchar *
clawt_mailbox_get_agent_id(ClawtMailbox *self)
{
    g_return_val_if_fail(CLAWT_IS_MAILBOX(self), NULL);
    return self->agent_id;
}

/* ── Object lifecycle ────────────────────────────────────────────── */

static void
clawt_mailbox_finalize(GObject *object)
{
    ClawtMailbox *self = CLAWT_MAILBOX(object);

    if (self->due_source != NULL) {
        g_source_destroy(self->due_source);
        g_clear_pointer(&self->due_source, g_source_unref);
    }

    /*
     * The file's last job, behind every write the copy made (VENTURE
     * #361), and no wait for it (VENTURE #416).  The writer runs its
     * jobs in the order they were pushed, so every write still reaches
     * the file and nothing is written after the close -- what the wait
     * used to buy.  The wait itself was a stall of the daemon's context
     * for as long as the writer took to get there, on every agent
     * removed.  A mailbox opened on the same file before the close has
     * run is the one thing that can tell the difference: one opened on
     * the writer is ordered behind it, and clawt_mailbox_new() waits
     * for it (closing_pending()).
     */
    if (self->file != NULL) {
        MailboxClose *close = g_new0(MailboxClose, 1);

        close->file = g_steal_pointer(&self->file);
        if (self->db_path != NULL && !path_is_memory(self->db_path)) {
            close->path = g_strdup(self->db_path);
            closing_note(close->path);
        }
        clawt_store_writer_push(mailbox_close_run, close, mailbox_close_free);
    }
    g_clear_pointer(&self->batch, g_ptr_array_unref);

    /*
     * Held posts.  One the writer has not reached is answered by its own
     * landing, which holds the table and answers from the main context
     * whether or not the mailbox is still there (held_landed()), or as
     * refused if it never gets there (held_landing_free()).  One the
     * writer has answered but whose news has not reached the main
     * context yet is answered now, from an idle rather than from inside
     * a finalize; its landing then finds nothing left to do.
     */
    if (self->held != NULL) {
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        g_mutex_lock(&self->held->lock);
        g_hash_table_iter_init(&iter, self->held->posts);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            HeldPost *post = value;

            if (post->state == HELD_WAITING)
                continue;
            if (post->waiters != NULL)
                held_answer_later(self->context, post);
            g_hash_table_iter_steal(&iter);
            g_free(key);
            held_post_free(post);
        }
        g_mutex_unlock(&self->held->lock);
    }
    g_clear_pointer(&self->held, held_table_unref);
    g_clear_pointer(&self->context, g_main_context_unref);

    if (self->db != NULL) {
        /*
         * close_v2, not close.  Plain sqlite3_close() refuses with
         * SQLITE_BUSY when anything is still outstanding and leaves the
         * whole connection -- page cache included -- allocated.  close_v2
         * marks it a zombie and frees it once the last statement goes,
         * which is what we want at teardown.
         */
        gint status = sqlite3_close_v2(self->db);

        if (status != SQLITE_OK)
            g_warning("mailbox %s: its database did not close cleanly: %s",
                      self->agent_id, sqlite3_errstr(status));

        self->db = NULL;
    }

    g_clear_pointer(&self->agent_id, g_free);
    g_clear_pointer(&self->db_path, g_free);

    G_OBJECT_CLASS(clawt_mailbox_parent_class)->finalize(object);
}

static void
clawt_mailbox_class_init(ClawtMailboxClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = clawt_mailbox_finalize;

    signals[SIGNAL_ITEM_ADDED] =
        g_signal_new("item-added", CLAWT_TYPE_MAILBOX, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    signals[SIGNAL_ITEM_LEASED] =
        g_signal_new("item-leased", CLAWT_TYPE_MAILBOX, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    signals[SIGNAL_ITEM_ACKED] =
        g_signal_new("item-acked", CLAWT_TYPE_MAILBOX, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

    signals[SIGNAL_ITEM_DEAD_LETTERED] =
        g_signal_new("item-dead-lettered", CLAWT_TYPE_MAILBOX,
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1, G_TYPE_STRING);

    signals[SIGNAL_DEPTH_CHANGED] =
        g_signal_new("depth-changed", CLAWT_TYPE_MAILBOX, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_UINT);

    /**
     * ClawtMailbox::opened:
     * @self: the mailbox
     * @ok: whether its file opened
     * @error: (nullable): why not, when it did not
     *
     * A mailbox made with clawt_mailbox_new_deferred() has opened its
     * file on the store writer and loaded what it held, or could not.
     * Never emitted by one made with clawt_mailbox_new().
     *
     * Since: 0.87.0
     */
    signals[SIGNAL_OPENED] =
        g_signal_new("opened", CLAWT_TYPE_MAILBOX, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_BOOLEAN,
                     G_TYPE_STRING);

    /**
     * ClawtMailbox::items-due:
     * @self: the mailbox
     *
     * An item made pending again -- nacked into a backoff, a lease that
     * ran out, a dead letter requeued -- is deliverable now.  Emitted
     * from a timer on the mailbox's context, never from inside the call
     * that made the item pending, so a handler may drain.  The router
     * drains the agent on it.
     *
     * Since: 0.96.0
     */
    signals[SIGNAL_ITEMS_DUE] =
        g_signal_new("items-due", CLAWT_TYPE_MAILBOX, G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
clawt_mailbox_init(ClawtMailbox *self)
{
    self->max_depth = 1000;
    self->overflow = CLAWT_OVERFLOW_REJECT;
    self->max_attempts = 5;
    self->lease_seconds = 300;
    self->backoff_seconds = 30;
    self->default_ttl_seconds = 604800;

    self->held = held_table_new();
    self->context = g_main_context_ref_thread_default();
}
