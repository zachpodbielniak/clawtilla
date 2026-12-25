/*
 * clawt-agent-store.c - What the daemon alone keeps for an agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agent/clawt-agent-store.h"
#include "clawt-beneath.h"

#define STORES        "stores"
#define AGENTS        "agents"
#define LEDGERS       "ledger"
#define OLD_LEDGER    "clawtilla-ledger.db"
#define SESSIONS      "sessions"

/*
 * What says that a store is whole, and that the state directory is not
 * to be read for its files again.  MOVED while the old ones are still to
 * be removed, CLEAN once they are.
 */
#define MARKER        ".store"
#define MARKER_MOVED  "moved\n"
#define MARKER_CLEAN  "clean\n"

/* The files in the store itself; the ledgers are found by directory. */
static const gchar *const KEPT[] = {
	"mailbox.db", "memory.db", "media-spend.ndjson", "venture-user"
};

/*
 * What SQLite may have left beside a database that was not closed.  The
 * -wal holds whole commits and goes with it; the -shm is an index of the
 * -wal that the next open makes again, and is never taken.
 */
static const gchar *const BESIDE[] = { "", "-wal", "-journal" };

/*
 * More than all of an agent's files together ever were.  The agent could
 * write there, so a length is its word too.
 */
#define TAKE_MAX      (G_GINT64_CONSTANT(16) * 1024 * 1024 * 1024)
#define BLOCK         (1024 * 1024)

/* One store is made at a time: a mailbox and a memory open together. */
static GMutex store_lock;
static GHashTable *warned;      /* set of stores, under the lock */

/* ── Where ───────────────────────────────────────────────────────── */

gchar *
clawt_agent_store_root(
	const gchar *state_root
){
	g_return_val_if_fail(state_root != NULL, NULL);

	return g_build_filename(state_root, STORES, NULL);
}

gchar *
clawt_agent_store_dir(
	const gchar *state_root,
	const gchar *agent_id
){
	g_return_val_if_fail(state_root != NULL, NULL);
	g_return_val_if_fail(agent_id != NULL, NULL);

	return g_build_filename(state_root, STORES, agent_id, NULL);
}

/* `<X>/<to>/<id>` for `<X>/<from>/<id>`, or %NULL. */
static gchar *
across(
	const gchar *dir,
	const gchar *from,
	const gchar *to
){
	g_autofree gchar *id = g_path_get_basename(dir);
	g_autofree gchar *parent = g_path_get_dirname(dir);
	g_autofree gchar *name = g_path_get_basename(parent);
	g_autofree gchar *top = g_path_get_dirname(parent);

	if (g_strcmp0(name, from) != 0)
		return NULL;

	return g_build_filename(top, to, id, NULL);
}

gchar *
clawt_agent_store_dir_beside(
	const gchar *agent_state_dir
){
	gchar *store;

	g_return_val_if_fail(agent_state_dir != NULL, NULL);

	store = across(agent_state_dir, AGENTS, STORES);
	return store != NULL ? store : g_strdup(agent_state_dir);
}

gchar *
clawt_agent_store_ledger_path(
	const gchar *db_path
){
	g_autofree gchar *sessions = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *store = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *file = NULL;

	g_return_val_if_fail(db_path != NULL, NULL);

	sessions = g_path_get_dirname(db_path);
	state = g_path_get_dirname(sessions);
	store = across(state, AGENTS, STORES);
	if (store == NULL)
		return g_build_filename(sessions, OLD_LEDGER, NULL);

	name = g_path_get_basename(sessions);
	file = g_strconcat(name, ".db", NULL);
	return g_build_filename(store, LEDGERS, file, NULL);
}

/* The store @path is in, or %NULL. */
static gchar *
store_of(
	const gchar *path
){
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autofree gchar *name = g_path_get_basename(dir);
	g_autofree gchar *state = NULL;

	if (g_strcmp0(name, LEDGERS) == 0) {
		gchar *up = g_path_get_dirname(dir);

		g_free(dir);
		dir = up;
	}

	state = across(dir, STORES, AGENTS);
	return state != NULL ? g_steal_pointer(&dir) : NULL;
}

/* ── Copying ─────────────────────────────────────────────────────── */

static gboolean
fail_errno(
	GError     **error,
	const gchar *doing,
	const gchar *path
){
	gint saved = errno;

	g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
	            "%s %s: %s", doing, path, g_strerror(saved));
	return FALSE;
}

static gboolean
sync_dir(
	const gchar *path,
	GError     **error
){
	gint fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	gboolean ok;

	if (fd < 0)
		return fail_errno(error, "cannot open", path);
	ok = fsync(fd) == 0 || fail_errno(error, "cannot sync", path);
	close(fd);
	return ok;
}

typedef struct {
	const gchar *state;     /* the old directory */
	guint        files;     /* taken so far */
	gint64       bytes;
} Take;

/*
 * @name of the old state directory to @into, a name nothing else has.
 * %TRUE with nothing done when there is no such file.
 */
static gboolean
take(
	Take        *all,
	const gchar *name,
	const gchar *into,
	GError     **error
){
	const gchar *state = all->state;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *buffer = NULL;
	struct stat st;
	gint from;
	gint64 left;
	gint to;
	gboolean ok = TRUE;

	from = clawt_beneath_open(state, name, FALSE, NULL, &local);
	if (from < 0) {
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
			return TRUE;
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	if (fstat(from, &st) != 0) {
		fail_errno(error, "cannot read", name);
		close(from);
		return FALSE;
	}

	all->bytes += (gint64)st.st_size;
	if (all->bytes > TAKE_MAX) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
		            "%s/%s: larger than anything clawtilla would have "
		            "written there", state, name);
		close(from);
		return FALSE;
	}

	to = open(into, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	          0600);
	if (to < 0) {
		fail_errno(error, "cannot make", into);
		close(from);
		return FALSE;
	}

	/*
	 * No further than it was long when it was opened, and a hole stays a
	 * hole: the length of a file is not what it takes on the disk.
	 */
	buffer = g_malloc(BLOCK);
	left = (gint64)st.st_size;
	while (ok && left > 0) {
		gssize got = read(from, buffer, (gsize)MIN(left, BLOCK));
		gssize done = 0;

		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0)
			ok = fail_errno(error, "cannot read", name);
		if (got <= 0)
			break;

		left -= got;
		if (buffer[0] == 0 &&
		    memcmp(buffer, buffer + 1, (gsize)got - 1) == 0) {
			if (lseek(to, got, SEEK_CUR) < 0)
				ok = fail_errno(error, "cannot write", into);
			continue;
		}

		while (ok && done < got) {
			gssize wrote = write(to, buffer + done, (gsize)(got - done));

			if (wrote < 0 && errno == EINTR)
				continue;
			if (wrote < 0)
				ok = fail_errno(error, "cannot write", into);
			else
				done += wrote;
		}
	}

	if (ok && ftruncate(to, (off_t)(st.st_size - left)) != 0)
		ok = fail_errno(error, "cannot write", into);

	/* When it was last changed is worth keeping, and nothing rests on it. */
	if (ok) {
		struct timespec times[2];

		times[0] = st.st_atim;
		times[1] = st.st_mtim;
		if (futimens(to, times) != 0)
			g_debug("%s: its times were not kept: %s", into,
			        g_strerror(errno));
	}
	if (ok && fsync(to) != 0)
		ok = fail_errno(error, "cannot sync", into);
	if (close(to) != 0 && ok)
		ok = fail_errno(error, "cannot close", into);
	close(from);

	if (ok)
		all->files++;
	return ok;
}

/* A database, or any file: with what SQLite left beside it, first. */
static gboolean
take_whole(
	Take        *all,
	const gchar *name,
	const gchar *into,
	GError     **error
){
	gint i;

	for (i = (gint)G_N_ELEMENTS(BESIDE) - 1; i >= 0; i--) {
		g_autofree gchar *from = g_strconcat(name, BESIDE[i], NULL);
		g_autofree gchar *to = g_strconcat(into, BESIDE[i], NULL);

		if (!take(all, from, to, error))
			return FALSE;
	}
	return TRUE;
}

/* The sessions directories in @state that may hold a ledger. */
static GPtrArray *
ledger_dirs(
	const gchar *state
){
	GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDir) dir = g_dir_open(state, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
		if (g_strcmp0(name, SESSIONS) == 0 ||
		    g_str_has_prefix(name, SESSIONS ".reset-"))
			g_ptr_array_add(names, g_strdup(name));
	return names;
}

/* Every old file, or %NULL with none. */
static gchar *
first_old_file(
	const gchar *state
){
	g_autoptr(GPtrArray) dirs = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(KEPT); i++) {
		gchar *path = g_build_filename(state, KEPT[i], NULL);
		struct stat st;

		if (lstat(path, &st) == 0)
			return path;
		g_free(path);
	}

	dirs = ledger_dirs(state);
	for (i = 0; i < dirs->len; i++) {
		g_autofree gchar *name = g_build_filename(
			g_ptr_array_index(dirs, i), OLD_LEDGER, NULL);

		if (clawt_beneath_exists(state, name, FALSE))
			return g_build_filename(state, name, NULL);
	}
	return NULL;
}

static gboolean
take_all(
	Take        *all,
	const gchar *incoming,
	GError     **error
){
	g_autoptr(GPtrArray) dirs = ledger_dirs(all->state);
	g_autofree gchar *ledgers = g_build_filename(incoming, LEDGERS, NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(KEPT); i++) {
		g_autofree gchar *into = g_build_filename(incoming, KEPT[i], NULL);

		if (!take_whole(all, KEPT[i], into, error))
			return FALSE;
	}

	if (g_mkdir(ledgers, 0700) != 0)
		return fail_errno(error, "cannot make", ledgers);

	for (i = 0; i < dirs->len; i++) {
		const gchar *dir = g_ptr_array_index(dirs, i);
		g_autofree gchar *name = g_build_filename(dir, OLD_LEDGER, NULL);
		g_autofree gchar *file = g_strconcat(dir, ".db", NULL);
		g_autofree gchar *into = g_build_filename(ledgers, file, NULL);

		if (!take_whole(all, name, into, error))
			return FALSE;
	}

	return sync_dir(ledgers, error);
}

/* The old files, once the store has their contents. */
static gboolean
remove_old(
	const gchar *state
){
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) dirs = ledger_dirs(state);
	static const gchar *const beside[] = { "", "-wal", "-journal", "-shm" };
	gboolean ok = TRUE;
	guint i;
	guint j;

	for (i = 0; i < G_N_ELEMENTS(KEPT); i++)
		g_ptr_array_add(names, g_strdup(KEPT[i]));
	for (i = 0; i < dirs->len; i++)
		g_ptr_array_add(names, g_build_filename(
			g_ptr_array_index(dirs, i), OLD_LEDGER, NULL));

	for (i = 0; i < names->len; i++) {
		for (j = 0; j < G_N_ELEMENTS(beside); j++) {
			g_autofree gchar *name = g_strconcat(
				g_ptr_array_index(names, i), beside[j], NULL);
			g_autoptr(GError) error = NULL;

			/* A link goes, and never what it leads to. */
			if (!clawt_beneath_remove(state, name, FALSE, &error) &&
			    !g_error_matches(error, G_IO_ERROR,
			                     G_IO_ERROR_NOT_FOUND)) {
				g_warning("%s: the old %s was not removed: %s", state,
				          name, error->message);
				ok = FALSE;
			}
		}
	}
	return ok;
}

/* ── Making one ──────────────────────────────────────────────────── */

/* Test hook: %TRUE from here is a daemon that died at @stage. */
static gint die_at;             /* atomic */
void clawt_agent_store_die_at(gint stage);

void
clawt_agent_store_die_at(
	gint stage
){
	g_atomic_int_set(&die_at, stage);
}

static gboolean
died(
	gint     stage,
	GError **error
){
	if (g_atomic_int_get(&die_at) != stage)
		return FALSE;

	g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
	                    "stopped here by a test");
	return TRUE;
}

static gboolean
mark(
	const gchar *store,
	const gchar *what,
	GError     **error
){
	g_autofree gchar *marker = g_build_filename(store, MARKER, NULL);

	return g_file_set_contents_full(
		marker, what, -1,
		G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600,
		error);
}

/* Said once a run: a store is asked for on every ledger write. */
static void
warn_of_leftovers(
	const gchar *store,
	const gchar *state
){
	g_autofree gchar *old = NULL;

	if (warned == NULL)
		warned = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	if (!g_hash_table_add(warned, g_strdup(store)))
		return;

	old = first_old_file(state);
	if (old != NULL)
		g_warning("%s: clawtilla keeps this in %s and does not read it here; "
		          "the agent can write this directory, so it is not taken. "
		          "It is from the agent, or from an older clawtilla run "
		          "since.  Look at it before it goes: if it is the one to "
		          "keep, stop clawtillad, move %s away whole and start it "
		          "again; if not, remove it", old, store, store);
}

/*
 * Whether @store is without the database @path names while the old place
 * has one.
 *
 * That is a fleet that went back to an older clawtilla, whose files were
 * moved to where that one reads them, and that came forward again: the
 * marker still says there is nothing to take, and the agent would start
 * with an empty mailbox beside its real one.  It is not taken here
 * either, because the agent could have put it there: said as the reason
 * the agent does not start, for a person to decide.
 */
static gboolean
left_behind(
	const gchar *store,
	const gchar *state,
	const gchar *path,
	GError     **error
){
	static const gchar *const databases[] = {
		"mailbox.db", "memory.db", NULL
	};
	g_autofree gchar *name = g_path_get_basename(path);
	g_autofree gchar *old = g_build_filename(state, name, NULL);
	struct stat st;

	if (!g_strv_contains(databases, name) || lstat(path, &st) == 0 ||
	    errno != ENOENT || lstat(old, &st) != 0)
		return FALSE;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
	            "%s is not there, and there is a %s: nothing was opened and "
	            "nothing was changed. If an older clawtilla ran since, it is "
	            "this agent's: stop clawtillad, move %s away whole, with the "
	            ".store in it, and start it again. If the agent made it, "
	            "remove it and restart clawtillad", path, old, store);
	return TRUE;
}

/*
 * What the marker of @store says, in @out, or %NULL there for none.
 * %FALSE when it could not be read, which is not the same as none: taken
 * for it, a disk that gave one error had a whole store set aside.
 */
static gboolean
read_marker(
	const gchar *store,
	gchar      **out,
	GError     **error
){
	g_autofree gchar *marker = g_build_filename(store, MARKER, NULL);
	g_autoptr(GError) local = NULL;
	struct stat st;

	*out = NULL;

	if (lstat(marker, &st) != 0) {
		if (errno == ENOENT)
			return TRUE;
		return fail_errno(error, "cannot tell whether this agent's files "
		                  "are whole, and nothing was changed: cannot read",
		                  marker);
	}

	if (!g_file_get_contents(marker, out, NULL, &local)) {
		g_propagate_prefixed_error(
			error, g_steal_pointer(&local),
			"cannot tell whether this agent's files are whole, and nothing "
			"was changed: ");
		return FALSE;
	}

	if (g_strcmp0(*out, MARKER_CLEAN) != 0 &&
	    g_strcmp0(*out, MARKER_MOVED) != 0) {
		g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
		            "%s does not say what clawtilla writes there, and "
		            "nothing was changed: restore it, or the whole of %s, "
		            "from a backup", marker, store);
		g_clear_pointer(out, g_free);
		return FALSE;
	}

	return TRUE;
}

/* Under the lock. */
static gboolean
make_store(
	const gchar *store,
	const gchar *state,
	GError     **error
){
	g_autofree gchar *root = g_path_get_dirname(store);
	g_autofree gchar *incoming = g_strconcat(store, ".incoming", NULL);
	g_autofree gchar *state_of = NULL;
	g_autoptr(GError) local = NULL;
	Take all = { state, 0, 0 };

	if (!read_marker(store, &state_of, error))
		return FALSE;

	if (state_of != NULL) {
		if (g_strcmp0(state_of, MARKER_CLEAN) == 0) {
			warn_of_leftovers(store, state);
			return TRUE;
		}
		/* A daemon that died between the two. */
		if (remove_old(state))
			mark(store, MARKER_CLEAN, NULL);
		return TRUE;
	}

	if (!clawt_ensure_dir(root, 0700, error))
		return FALSE;

	/*
	 * A store with no marker was made by something that did not come
	 * through here.  With nothing to move it is simply taken over; with
	 * something, which of the two is the agent's cannot be told, and the
	 * old files are what the last clawtilla wrote.
	 */
	if (g_file_test(store, G_FILE_TEST_EXISTS)) {
		g_autofree gchar *old = first_old_file(state);
		g_autofree gchar *aside = NULL;

		if (old == NULL)
			return mark(store, MARKER_CLEAN, error);

		aside = g_strdup_printf("%s.unmarked-%" G_GINT64_FORMAT, store,
		                        g_get_real_time() / G_USEC_PER_SEC);
		if (g_rename(store, aside) != 0)
			return fail_errno(error, "cannot move aside", store);
		g_warning("%s was not finished; it is now %s, and the agent's files "
		          "are taken from %s", store, aside, state);
	}

	/* What an earlier try got as far as.  Nothing was removed for it. */
	if (!clawt_remove_tree(incoming, root, error))
		return FALSE;
	if (g_mkdir(incoming, 0700) != 0)
		return fail_errno(error, "cannot make", incoming);

	if (!take_all(&all, incoming, &local)) {
		g_set_error(error, local->domain, local->code,
		            "what clawtilla keeps for this agent was not moved from "
		            "%s to %s: %s%s", state, store, local->message,
		            g_error_matches(local, CLAWT_ERROR,
		                            CLAWT_ERROR_CONFINEMENT)
		            ? "; put a plain file in its place, or move it away, and "
		              "restart clawtillad" : "");
		clawt_remove_tree(incoming, root, NULL);
		return FALSE;
	}
	if (died(1, error))
		return FALSE;

	/* Whole on disk before it has the name, and named before the rest go. */
	if (!mark(incoming, all.files > 0 ? MARKER_MOVED : MARKER_CLEAN,
	          error) ||
	    !sync_dir(incoming, error))
		return FALSE;
	if (died(2, error))
		return FALSE;
	if (g_rename(incoming, store) != 0)
		return fail_errno(error, "cannot make", store);
	if (!sync_dir(root, error))
		return FALSE;
	if (died(3, error))
		return FALSE;

	if (all.files == 0)
		return TRUE;

	if (remove_old(state)) {
		if (died(4, error))
			return FALSE;
		mark(store, MARKER_CLEAN, NULL);
	}
	g_message("%s: %u file(s) that only clawtilla writes are now in %s",
	          state, all.files, store);
	return TRUE;
}

gboolean
clawt_agent_store_ready(
	const gchar *path,
	GError     **error
){
	g_autofree gchar *store = NULL;
	g_autofree gchar *state = NULL;
	gboolean ok;

	g_return_val_if_fail(path != NULL, FALSE);

	store = store_of(path);
	if (store == NULL)
		return TRUE;
	state = across(store, STORES, AGENTS);

	g_mutex_lock(&store_lock);
	ok = make_store(store, state, error) &&
	     !left_behind(store, state, path, error);
	g_mutex_unlock(&store_lock);

	return ok;
}

gboolean
clawt_agent_store_adopt(
	const gchar *agent_state_dir,
	GError     **error
){
	g_autofree gchar *store = NULL;
	g_autofree gchar *old = NULL;
	gboolean ok = TRUE;

	g_return_val_if_fail(agent_state_dir != NULL, FALSE);

	store = across(agent_state_dir, AGENTS, STORES);
	if (store == NULL)
		return TRUE;

	/*
	 * Looked for under the lock.  A removal takes the old files into the
	 * store before it deletes either, so one going on meanwhile is seen
	 * with nothing left to take, and its store is not made again.
	 */
	g_mutex_lock(&store_lock);
	if (!g_file_test(store, G_FILE_TEST_EXISTS)) {
		old = first_old_file(agent_state_dir);
		if (old != NULL)
			ok = make_store(store, agent_state_dir, error);
	}
	g_mutex_unlock(&store_lock);

	return ok;
}

/* ── The ledgers ─────────────────────────────────────────────────── */

gboolean
clawt_agent_store_ledger_ready(
	const gchar *ledger_path,
	GError     **error
){
	g_autofree gchar *store = NULL;
	g_autofree gchar *dir = NULL;

	g_return_val_if_fail(ledger_path != NULL, FALSE);

	store = store_of(ledger_path);
	if (store == NULL)
		return TRUE;

	if (!g_file_test(store, G_FILE_TEST_IS_DIR)) {
		g_autofree gchar *state = across(store, STORES, AGENTS);
		g_autofree gchar *base = g_path_get_basename(ledger_path);
		g_autofree gchar *sessions = NULL;

		if (g_str_has_suffix(base, ".db"))
			base[strlen(base) - 3] = '\0';
		sessions = g_build_filename(state, base, NULL);
		if (!g_file_test(sessions, G_FILE_TEST_IS_DIR)) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
			            "%s: that agent's files are gone", store);
			return FALSE;
		}
	}

	if (!clawt_agent_store_ready(ledger_path, error))
		return FALSE;

	/* One level only: the store itself is not made by a label. */
	dir = g_path_get_dirname(ledger_path);
	if (g_mkdir(dir, 0700) != 0 && errno != EEXIST)
		return fail_errno(error, "cannot make", dir);
	return TRUE;
}

gboolean
clawt_agent_store_ledger_follow(
	const gchar *from,
	const gchar *to,
	GError     **error
){
	static const gchar *const beside[] = { "-wal", "-journal", "-shm", "" };
	g_autofree gchar *old_db = g_build_filename(from, "libreclaw.db", NULL);
	g_autofree gchar *new_db = g_build_filename(to, "libreclaw.db", NULL);
	g_autofree gchar *old_path = clawt_agent_store_ledger_path(old_db);
	g_autofree gchar *new_path = clawt_agent_store_ledger_path(new_db);
	g_autofree gchar *store = store_of(old_path);
	guint i;

	/* Beside its sessions, so it has moved already. */
	if (store == NULL)
		return TRUE;

	/*
	 * The -wal first: a ledger under its new name without the commits
	 * still in its -wal would have lost them, and a -wal on its own is
	 * only a file.  The -shm goes too, for the ledger's writer has it
	 * mapped until its next label.
	 */
	for (i = 0; i < G_N_ELEMENTS(beside); i++) {
		g_autofree gchar *a = g_strconcat(old_path, beside[i], NULL);
		g_autofree gchar *b = g_strconcat(new_path, beside[i], NULL);

		if (g_rename(a, b) != 0 && errno != ENOENT)
			return fail_errno(error, "cannot rename", a);
	}
	return TRUE;
}
