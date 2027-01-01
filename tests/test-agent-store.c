/*
 * test-agent-store.c - What the daemon alone keeps for an agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The mailbox, the memory store and the usage labels are out of the
 * directory an agent can write, a fleet's own are moved there once, and
 * what an agent leaves in the old place is not read (VENTURE #1021,
 * #1022).
 */

#include <clawtilla.h>

#include <fcntl.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "clawt-test-util.h"

void clawt_agent_store_die_at(gint stage);

typedef struct {
	gchar *root;       /* the daemon's state directory */
	gchar *state;      /* <root>/agents/scribe */
	gchar *store;      /* <root>/stores/scribe */
	gchar *mailbox;    /* in the store */
	gchar *memory;
} Fixture;

static void
setup(Fixture *f, gconstpointer data)
{
	(void)data;

	alarm(60);
	f->root = g_dir_make_tmp("clawt-store-XXXXXX", NULL);
	f->state = g_build_filename(f->root, "agents", "scribe", NULL);
	f->store = clawt_agent_store_dir(f->root, "scribe");
	f->mailbox = g_build_filename(f->store, "mailbox.db", NULL);
	f->memory = g_build_filename(f->store, "memory.db", NULL);
	g_assert_cmpint(g_mkdir_with_parents(f->state, 0700), ==, 0);
}

static void
teardown(Fixture *f, gconstpointer data)
{
	(void)data;

	alarm(0);
	clawt_agent_store_die_at(0);
	clawt_test_remove_tree(f->root);
	g_free(f->root);
	g_free(f->state);
	g_free(f->store);
	g_free(f->mailbox);
	g_free(f->memory);
}

static void
count_warnings(const gchar *domain, GLogLevelFlags level,
               const gchar *message, gpointer data)
{
	(void)domain;
	(void)message;

	if ((level & G_LOG_LEVEL_WARNING) != 0)
		(*(guint *)data)++;
}

/* A mailbox of the old layout, holding @n messages, not shut down. */
static void
old_mailbox(const gchar *state, guint n)
{
	g_autofree gchar *made = g_build_filename(state, "made", NULL);
	g_autofree gchar *path = g_build_filename(state, "mailbox.db", NULL);
	static const gchar *const beside[] = { "", "-wal", "-shm" };
	sqlite3 *held = NULL;
	guint i;

	{
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtMailbox) box = clawt_mailbox_new("scribe", made,
		                                                &error);

		g_assert_no_error(error);

		/* Another connection, so the last close folds nothing away. */
		g_assert_cmpint(sqlite3_open(made, &held), ==, SQLITE_OK);
		sqlite3_exec(held, "SELECT * FROM items", NULL, NULL, NULL);

		for (i = 0; i < n; i++) {
			g_autofree gchar *text = g_strdup_printf("message %u", i);
			g_autoptr(ClawtMailboxItem) item = clawt_mailbox_item_new(
				"user", "scribe", text);
			g_autofree gchar *id = clawt_mailbox_post(box, item, &error);

			g_assert_nonnull(id);
			g_assert_no_error(error);
		}
	}
	clawt_store_writer_flush_removals();

	/* As a killed daemon leaves it: the last messages are in the -wal. */
	for (i = 0; i < G_N_ELEMENTS(beside); i++) {
		g_autofree gchar *from = g_strconcat(made, beside[i], NULL);
		g_autofree gchar *to = g_strconcat(path, beside[i], NULL);
		g_autofree gchar *bytes = NULL;
		gsize length = 0;

		g_assert_true(g_file_get_contents(from, &bytes, &length, NULL));
		if (i == 1)
			g_assert_cmpuint(length, >, 0);
		g_assert_true(g_file_set_contents(to, bytes, (gssize)length, NULL));
	}
	sqlite3_close(held);
	for (i = 0; i < G_N_ELEMENTS(beside); i++) {
		g_autofree gchar *from = g_strconcat(made, beside[i], NULL);

		g_unlink(from);
	}
}

static void
old_memory(const gchar *state, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(state, "memory.db", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtMemoryStore) store = clawt_memory_store_new(path, &error);
	g_autoptr(ClawtMemory) memory = clawt_memory_new(text);
	g_autofree gchar *id = NULL;

	g_assert_no_error(error);
	id = clawt_memory_store_add(store, memory, &error);
	g_assert_no_error(error);
	g_assert_nonnull(id);
}

static void
old_file(const gchar *state, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = g_build_filename(state, name, NULL);
	g_autofree gchar *dir = g_path_get_dirname(path);

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static void
assert_text(const gchar *dir, const gchar *name, const gchar *expected)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		g_error("%s is not there", path);
	g_assert_cmpstr(text, ==, expected);
}

static void
assert_gone(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	struct stat st;

	if (lstat(path, &st) == 0)
		g_error("%s is still there", path);
}

static gint64
rows_in(const gchar *path, const gchar *table)
{
	g_autofree gchar *sql = g_strdup_printf("SELECT count(*) FROM %s", table);
	sqlite3_stmt *stmt = NULL;
	sqlite3 *db = NULL;
	gint64 n = -1;

	g_assert_cmpint(sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL),
	                ==, SQLITE_OK);
	if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW)
		n = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);
	sqlite3_close(db);
	return n;
}

/* A whole agent as 0.98.0 left it. */
static void
old_agent(const gchar *state)
{
	old_mailbox(state, 3);
	old_memory(state, "the operator likes tea");
	old_file(state, "media-spend.ndjson", "{\"micro_usd\":5}\n");
	old_file(state, "venture-user", "scribe\n");
	old_file(state, "sessions/clawtilla-ledger.db", "now");
	old_file(state, "sessions/libreclaw.db", "libreclaw's");
	old_file(state, "sessions.reset-17/clawtilla-ledger.db", "then");
	old_file(state, "sessions.reset-17/clawtilla-ledger.db-wal", "w");
	old_file(state, "config.yaml", "mine\n");
}

static void
assert_moved(Fixture *f)
{
	static const gchar *const gone[] = {
		"mailbox.db", "mailbox.db-wal", "mailbox.db-shm", "memory.db",
		"media-spend.ndjson", "venture-user", "sessions/clawtilla-ledger.db",
		"sessions.reset-17/clawtilla-ledger.db",
		"sessions.reset-17/clawtilla-ledger.db-wal"
	};
	struct stat st;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(gone); i++)
		assert_gone(f->state, gone[i]);

	assert_text(f->state, "config.yaml", "mine\n");
	assert_text(f->state, "sessions/libreclaw.db", "libreclaw's");
	assert_text(f->store, "media-spend.ndjson", "{\"micro_usd\":5}\n");
	assert_text(f->store, "venture-user", "scribe\n");
	assert_text(f->store, "ledger/sessions.db", "now");
	assert_text(f->store, "ledger/sessions.reset-17.db", "then");
	assert_text(f->store, "ledger/sessions.reset-17.db-wal", "w");

	/* What was only in the -wal came with it. */
	g_assert_cmpint(rows_in(f->mailbox, "items"), ==, 3);
	g_assert_cmpint(rows_in(f->memory, "memories"), ==, 1);

	g_assert_cmpint(stat(f->store, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0700);
	g_assert_cmpint(stat(f->mailbox, &st), ==, 0);
	g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
}

/* ── Where ───────────────────────────────────────────────────────── */

static void
test_paths(Fixture *f, gconstpointer data)
{
	static const struct {
		const gchar *db;
		const gchar *ledger;
	} ledgers[] = {
		{ "/s/agents/a/sessions/libreclaw.db", "/s/stores/a/ledger/sessions.db" },
		{ "/s/agents/a/sessions.reset-9/libreclaw.db",
		  "/s/stores/a/ledger/sessions.reset-9.db" },
		{ "/tmp/x/sessions/libreclaw.db", "/tmp/x/sessions/clawtilla-ledger.db" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(ledgers); i++) {
		g_autofree gchar *path = clawt_usage_ledger_path_beside(ledgers[i].db);

		g_assert_cmpstr(path, ==, ledgers[i].ledger);
	}

	{
		g_autofree gchar *mapped = clawt_agent_store_dir_beside(f->state);
		g_autofree gchar *other = clawt_agent_store_dir_beside("/tmp/x");

		g_assert_cmpstr(mapped, ==, f->store);
		g_assert_cmpstr(other, ==, "/tmp/x");
	}
	(void)data;
}

/* ── Moving a fleet's own ────────────────────────────────────────── */

static void
test_an_old_agent_is_moved(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtMailbox) box = NULL;

	(void)data;

	old_agent(f->state);
	box = clawt_mailbox_new("scribe", f->mailbox, &error);
	g_assert_no_error(error);
	g_assert_cmpint(clawt_mailbox_depth(box), ==, 3);
	g_clear_object(&box);
	clawt_store_writer_flush_removals();
	assert_moved(f);

	/* Again, and again with nothing to do. */
	g_assert_true(clawt_agent_store_ready(f->mailbox, &error));
	g_assert_true(clawt_agent_store_ready(f->memory, &error));
	g_assert_no_error(error);
	assert_moved(f);
}

/* A daemon that dies on the way, at each step, and is started again. */
static void
test_a_death_on_the_way(Fixture *f, gconstpointer data)
{
	gint stage;

	(void)data;

	for (stage = 1; stage <= 4; stage++) {
		g_autoptr(GError) error = NULL;

		old_agent(f->state);

		clawt_agent_store_die_at(stage);
		g_assert_false(clawt_agent_store_ready(f->mailbox, &error));
		g_clear_error(&error);
		clawt_agent_store_die_at(0);

		/* Until the copies have their name the old files are whole. */
		if (stage < 3) {
			g_autofree gchar *old = g_build_filename(f->state, "mailbox.db",
			                                         NULL);

			g_assert_false(g_file_test(f->store, G_FILE_TEST_EXISTS));
			g_assert_true(g_file_test(old, G_FILE_TEST_EXISTS));
		}

		g_assert_true(clawt_agent_store_ready(f->mailbox, &error));
		g_assert_no_error(error);
		assert_moved(f);

		clawt_test_remove_tree_now(f->store);
		clawt_test_remove_tree_now(f->state);
		g_assert_cmpint(g_mkdir_with_parents(f->state, 0700), ==, 0);
	}
}

/* An agent that has never been, and one moved with nothing to move. */
static void
test_a_new_agent(Fixture *f, gconstpointer data)
{
	g_autoptr(GError) error = NULL;

	(void)data;

	g_assert_cmpint(g_rmdir(f->state), ==, 0);
	g_assert_true(clawt_agent_store_ready(f->memory, &error));
	g_assert_no_error(error);
	g_assert_true(g_file_test(f->store, G_FILE_TEST_IS_DIR));
	g_assert_false(g_file_test(f->state, G_FILE_TEST_EXISTS));
}

/* ── What an agent leaves there ──────────────────────────────────── */

typedef enum { PLANT_LINK, PLANT_HARD, PLANT_FIFO, PLANT_DIR_LINK } Plant;

static void
plant(Plant kind, const gchar *target, const gchar *path)
{
	switch (kind) {
	case PLANT_LINK:
	case PLANT_DIR_LINK:
		g_assert_cmpint(symlink(target, path), ==, 0);
		break;
	case PLANT_HARD:
		g_assert_cmpint(link(target, path), ==, 0);
		break;
	case PLANT_FIFO:
		g_assert_cmpint(mkfifo(path, 0600), ==, 0);
		break;
	}
}

/*
 * One agent's files made to name another's, before it is moved: refused
 * whole, with the file named, and the other's are as they were.
 */
static void
test_a_planted_file_is_not_moved(Fixture *f, gconstpointer data)
{
	static const struct {
		Plant        kind;
		const gchar *name;
		const gchar *target;
	} cases[] = {
		{ PLANT_LINK, "mailbox.db", "mailbox.db" },
		{ PLANT_LINK, "memory.db", "memory.db" },
		{ PLANT_LINK, "mailbox.db-wal", "mailbox.db" },
		{ PLANT_LINK, "venture-user", "memory.db" },
		{ PLANT_HARD, "memory.db", "memory.db" },
		{ PLANT_HARD, "media-spend.ndjson", "memory.db" },
		{ PLANT_FIFO, "mailbox.db", NULL },
		{ PLANT_FIFO, "memory.db-journal", NULL },
		{ PLANT_DIR_LINK, "sessions.reset-3", "sessions" },
	};
	g_autofree gchar *victim = g_build_filename(f->root, "agents", "peer",
	                                            NULL);
	guint i;

	(void)data;

	g_assert_cmpint(g_mkdir(victim, 0700), ==, 0);
	old_mailbox(victim, 2);
	old_memory(victim, "a secret of the peer's");
	old_file(victim, "sessions/clawtilla-ledger.db", "labels");

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *path = g_build_filename(f->state, cases[i].name,
		                                          NULL);
		g_autofree gchar *target = cases[i].target != NULL
			? g_build_filename(victim, cases[i].target, NULL) : NULL;
		g_autofree gchar *there = g_build_filename(victim, "memory.db", NULL);
		g_autoptr(GError) error = NULL;
		g_autoptr(ClawtMailbox) box = NULL;

		plant(cases[i].kind, target, path);

		box = clawt_mailbox_new("scribe", f->mailbox, &error);
		if (box != NULL)
			g_error("%s was taken", cases[i].name);
		g_assert_nonnull(strstr(error->message, cases[i].name));
		g_assert_nonnull(strstr(error->message, "restart clawtillad"));
		g_assert_false(g_file_test(f->store, G_FILE_TEST_EXISTS));
		g_assert_cmpint(rows_in(there, "memories"), ==, 1);

		g_assert_cmpint(g_unlink(path), ==, 0);
	}

	/* The remedy the refusal names. */
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(clawt_agent_store_ready(f->mailbox, &error));
		g_assert_no_error(error);
	}
}

/* After it has moved, a name in the old place is only a name. */
static void
test_a_file_planted_later_is_not_read(Fixture *f, gconstpointer data)
{
	g_autofree gchar *victim = g_build_filename(f->root, "stores", "peer",
	                                            "memory.db", NULL);
	g_autofree gchar *planted = g_build_filename(f->state, "memory.db", NULL);
	g_autofree gchar *shm = g_build_filename(f->state, "mailbox.db-shm", NULL);
	g_autoptr(GError) error = NULL;
	GLogLevelFlags fatal;
	guint warnings = 0;
	guint handler;

	(void)data;

	old_agent(f->state);
	g_assert_true(clawt_agent_store_ready(f->memory, &error));
	g_assert_no_error(error);

	{
		g_autofree gchar *dir = g_path_get_dirname(victim);

		g_assert_cmpint(g_mkdir(dir, 0700), ==, 0);
		old_memory(dir, "a secret of the peer's");
	}
	g_assert_cmpint(symlink(victim, planted), ==, 0);
	g_assert_true(g_file_set_contents(shm, "", 0, NULL));

	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MASK, count_warnings,
	                            &warnings);
	{
		g_autoptr(ClawtMemoryStore) store = clawt_memory_store_new(
			f->memory, &error);
		g_autoptr(GPtrArray) found = NULL;

		g_assert_no_error(error);
		found = clawt_memory_store_search(store, "secret", NULL, 10, NULL);
		g_assert_cmpuint(found->len, ==, 0);
		g_clear_pointer(&found, g_ptr_array_unref);
		found = clawt_memory_store_search(store, "tea", NULL, 10, NULL);
		g_assert_cmpuint(found->len, ==, 1);
	}
	/* Loud, and once. */
	g_assert_true(clawt_agent_store_ready(f->memory, &error));
	g_assert_cmpuint(warnings, ==, 1);
	g_log_remove_handler("Clawtilla", handler);
	g_log_set_always_fatal(fatal);

	g_assert_true(g_file_test(planted, G_FILE_TEST_IS_SYMLINK));
	g_assert_cmpint(rows_in(victim, "memories"), ==, 1);
}

/*
 * A marker that cannot be read says nothing about the files beside it:
 * they were taken for the start of a move and replaced by whatever was in
 * the old place, which is the agent's to write.
 */
static void
test_a_marker_that_cannot_be_read(Fixture *f, gconstpointer data)
{
	g_autofree gchar *marker = g_build_filename(f->store, ".store", NULL);
	g_autofree gchar *planted = g_build_filename(f->state, "memory.db", NULL);
	guint round;

	(void)data;

	old_memory(f->state, "the operator likes tea");
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(clawt_agent_store_ready(f->memory, &error));
		g_assert_no_error(error);
	}
	old_memory(f->state, "planted");
	g_assert_true(g_file_test(planted, G_FILE_TEST_EXISTS));

	for (round = 0; round < 2; round++) {
		g_autoptr(GError) error = NULL;

		if (round == 0)
			g_assert_cmpint(g_chmod(marker, 0), ==, 0);
		else
			g_assert_true(g_file_set_contents(marker, "??", -1, NULL));

		g_assert_false(clawt_agent_store_ready(f->memory, &error));
		g_assert_nonnull(error);
		g_assert_nonnull(strstr(error->message, "nothing was changed"));
		g_assert_true(g_file_test(planted, G_FILE_TEST_EXISTS));
		g_assert_cmpint(g_chmod(marker, 0600), ==, 0);
	}

	{
		g_autoptr(ClawtMemoryStore) store = NULL;
		g_autoptr(GPtrArray) found = NULL;

		assert_gone(f->store, "memory.db.incoming");
		g_assert_cmpint(rows_in(f->memory, "memories"), ==, 1);
		assert_text(f->store, ".store", "??");
	}
}

/*
 * Gone back to an older clawtilla and come forward again: the files are
 * in the old place, and the marker says there is nothing to take.  The
 * agent is not started with an empty mailbox beside its real one, and
 * what the message says to do brings it back.
 */
static void
test_files_left_by_an_older_clawtilla(Fixture *f, gconstpointer data)
{
	g_autofree gchar *old = g_build_filename(f->state, "mailbox.db", NULL);
	g_autofree gchar *aside = g_strconcat(f->store, ".aside", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(ClawtMailbox) box = NULL;
	GLogLevelFlags fatal;
	guint warnings = 0;
	guint handler;

	(void)data;

	g_assert_true(clawt_agent_store_ready(f->mailbox, &error));
	g_assert_no_error(error);
	old_mailbox(f->state, 3);

	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MASK, count_warnings,
	                            &warnings);
	box = clawt_mailbox_new("scribe", f->mailbox, &error);
	g_log_remove_handler("Clawtilla", handler);
	g_log_set_always_fatal(fatal);

	g_assert_null(box);
	g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
	g_assert_nonnull(strstr(error->message, old));
	g_assert_false(g_file_test(f->mailbox, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(old, G_FILE_TEST_EXISTS));
	g_clear_error(&error);

	/* The remedy. */
	g_assert_cmpint(g_rename(f->store, aside), ==, 0);
	box = clawt_mailbox_new("scribe", f->mailbox, &error);
	g_assert_no_error(error);
	g_assert_cmpint(clawt_mailbox_depth(box), ==, 3);
}

/* ── The ledgers ─────────────────────────────────────────────────── */

static void
test_a_ledger_goes_with_its_sessions(Fixture *f, gconstpointer data)
{
	g_autofree gchar *from = g_build_filename(f->state, "sessions", NULL);
	g_autofree gchar *to = g_build_filename(f->state, "sessions.reset-5",
	                                        NULL);
	g_autofree gchar *db = g_build_filename(from, "libreclaw.db", NULL);
	g_autofree gchar *path = clawt_usage_ledger_path_beside(db);
	g_autoptr(ClawtUsageOrigin) origin = clawt_usage_origin_new(
		CLAWT_USAGE_ORIGIN_OPERATOR, "x");
	g_autoptr(GError) error = NULL;

	(void)data;

	/* Nothing of the agent's there: a label does not bring it back. */
	g_assert_cmpint(g_rmdir(f->state), ==, 0);
	g_assert_false(clawt_usage_ledger_record(path, 1, 2, "r", origin,
	                                         &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_assert_false(g_file_test(f->store, G_FILE_TEST_EXISTS));

	g_assert_cmpint(g_mkdir_with_parents(from, 0700), ==, 0);
	g_assert_true(clawt_usage_ledger_record(path, 1, 2, "r", origin,
	                                        &error));
	g_assert_no_error(error);
	g_assert_cmpint(rows_in(path, "turn_origin"), ==, 1);

	g_assert_cmpint(g_rename(from, to), ==, 0);
	g_assert_true(clawt_agent_store_ledger_follow(from, to, &error));
	g_assert_no_error(error);
	assert_gone(f->store, "ledger/sessions.db");
	{
		g_autofree gchar *moved = g_build_filename(
			f->store, "ledger", "sessions.reset-5.db", NULL);

		g_assert_cmpint(rows_in(moved, "turn_origin"), ==, 1);
	}

	/* And with none to move. */
	g_assert_true(clawt_agent_store_ledger_follow(from, to, &error));
	g_assert_no_error(error);
}

/* ── A daemon ────────────────────────────────────────────────────── */

/*
 * A fleet of two started over the old layout, one of them with another's
 * memory planted: that one is a shadow that says why, and the rest run.
 */
static void
test_a_fleet_is_moved(Fixture *f, gconstpointer data)
{
	g_autofree gchar *peer = g_build_filename(f->root, "agents", "peer", NULL);
	g_autofree gchar *planted = g_build_filename(peer, "memory.db", NULL);
	g_autofree gchar *target = g_build_filename(f->state, "memory.db", NULL);
	g_autofree gchar *yaml = g_strdup_printf(
		"daemon:\n  state_dir: \"%s\"\n"
		"defaults:\n  workspace_root: \"%s/ws\"\n"
		"agents:\n  - id: scribe\n  - id: peer\n", f->root, f->root);
	g_autoptr(ClawtConfig) config = NULL;
	g_autoptr(ClawtAgentManager) manager = NULL;
	g_autoptr(GError) error = NULL;
	GLogLevelFlags fatal;
	guint warnings = 0;
	guint handler;
	ClawtAgent *agent;

	(void)data;

	old_agent(f->state);
	g_assert_cmpint(g_mkdir(peer, 0700), ==, 0);
	g_assert_cmpint(symlink(target, planted), ==, 0);

	config = clawt_config_load_from_string(yaml, &error);
	g_assert_no_error(error);
	manager = clawt_agent_manager_new(config);

	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	handler = g_log_set_handler("Clawtilla", G_LOG_LEVEL_MASK, count_warnings,
	                            &warnings);
	g_assert_true(clawt_agent_manager_load(manager, &error));
	g_log_remove_handler("Clawtilla", handler);
	g_log_set_always_fatal(fatal);
	g_assert_cmpuint(warnings, >, 0);

	agent = clawt_agent_manager_get(manager, "scribe");
	g_assert_cmpint(clawt_agent_get_state(agent), !=,
	                CLAWT_AGENT_STATE_SHADOW);
	g_assert_cmpint(clawt_mailbox_depth(clawt_agent_get_mailbox(agent)),
	                ==, 3);

	agent = clawt_agent_manager_get(manager, "peer");
	g_assert_cmpint(clawt_agent_get_state(agent), ==,
	                CLAWT_AGENT_STATE_SHADOW);
	g_assert_nonnull(strstr(clawt_agent_get_status_detail(agent),
	                        "memory.db"));

	g_clear_object(&manager);
	clawt_store_writer_flush_removals();
	assert_moved(f);
}

gint
main(gint argc, gchar **argv)
{
	clawt_test_obey_file_modes(argv);
	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, setup, func, teardown)

	ADD("/agent-store/paths", test_paths);
	ADD("/agent-store/an-old-agent-is-moved", test_an_old_agent_is_moved);
	ADD("/agent-store/a-death-on-the-way", test_a_death_on_the_way);
	ADD("/agent-store/a-new-agent", test_a_new_agent);
	ADD("/agent-store/a-planted-file-is-not-moved",
	    test_a_planted_file_is_not_moved);
	ADD("/agent-store/a-file-planted-later-is-not-read",
	    test_a_file_planted_later_is_not_read);
	ADD("/agent-store/a-marker-that-cannot-be-read",
	    test_a_marker_that_cannot_be_read);
	ADD("/agent-store/files-left-by-an-older-clawtilla",
	    test_files_left_by_an_older_clawtilla);
	ADD("/agent-store/a-ledger-goes-with-its-sessions",
	    test_a_ledger_goes_with_its_sessions);
	ADD("/agent-store/a-fleet-is-moved", test_a_fleet_is_moved);

	return g_test_run();
}
