/*
 * clawt-agent-db.c - Reading a database an agent can write
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* F_OFD_SETLK */
#endif

#include "clawtilla.h"
#include "usage/clawt-agent-db.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <libreclaw.h>

/* The bytes SQLite locks in a database file (os.h). */
#define PENDING_BYTE  (0x40000000)
#define RESERVED_BYTE (PENDING_BYTE + 1)
#define SHARED_FIRST  (PENDING_BYTE + 2)
#define SHARED_SIZE   (510)

/*
 * And in its -shm (wal.c): the readers' locks begin at 120 + 3.  The
 * first is what a checkpoint needs exclusively before it writes the
 * database, and any other what a writer needs before it begins the WAL
 * again from its start.  The last is taken for that: no reader sets a
 * mark there while another is free, so nobody waits for it.
 */
#define SHM_READ_FIRST (123)
#define SHM_READ_LAST  (127)

/* How long a reader waits for a checkpoint to let go of those. */
#define SHM_WAIT_MS (1000)

/*
 * What a database here may be.  libreclaw checkpoints at a thousand
 * pages, so a WAL is a few megabytes and is read whole; the rows of a
 * busy year are some hundred thousand.  Past these it is not a history,
 * it is somebody spending the daemon's memory.
 */
#define WAL_MAX_BYTES  ((gint64)256 * 1024 * 1024)
#define ROWS_MAX       (2000000)
#define TEXT_MAX       ((gsize)512 * 1024 * 1024)
#define VALUE_MAX      (1024 * 1024)
#define QUERY_SECONDS  (15)

typedef struct {
	sqlite3_file  base;
	gint          fd;       /* -1 for a WAL that is not there */
	gint          shm;      /* -1 until asked for, or when there is none */
	gboolean      shm_asked;
	gboolean      writable;
	gint          lock;
	gchar        *path;     /* for the -shm; SQLite's own copy may go */
} AgentFile;

/* ── Names ───────────────────────────────────────────────────────── */

/* `<state dir>` of `<state dir>/sessions/<file>`. */
static gchar *
root_of(const gchar *path)
{
	g_autofree gchar *dir = g_path_get_dirname(path);

	return g_path_get_dirname(dir);
}

/*
 * @path opened from the state directory's descriptor, following no link
 * below it, and judged by its own descriptor.  Returns -1 with errno
 * set; ELOOP is a link, EINVAL something that is not a plain file.
 */
static gint
open_guarded(const gchar *path, gint flags)
{
	g_autofree gchar *root = root_of(path);
	g_autofree gchar *dir_path = g_path_get_dirname(path);
	g_autofree gchar *name = g_path_get_basename(path);
	struct stat st;
	gint dir;
	gint fd;
	gint saved;

	dir = clawt_beneath_open_dir(root, dir_path, FALSE, NULL);
	if (dir < 0) {
		errno = ELOOP;
		return -1;
	}

	do {
		fd = openat(dir, name, flags | O_NOFOLLOW | O_NONBLOCK |
		            O_NOCTTY | O_CLOEXEC, 0600);
	} while (fd < 0 && errno == EINTR);

	saved = errno;
	close(dir);

	if (fd < 0) {
		errno = saved;
		return -1;
	}

	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink > 1) {
		close(fd);
		errno = EINVAL;
		return -1;
	}

	return fd;
}

/* ── Locks ───────────────────────────────────────────────────────── */

/*
 * An open file description lock: it conflicts with the POSIX locks
 * SQLite takes in libreclaw's process and belongs to this descriptor
 * alone, so two connections in the daemon do not drop each other's.
 */
static gboolean
lock_range(gint fd, gshort type, off_t start, off_t length)
{
	struct flock lock;

	memset(&lock, 0, sizeof lock);
	lock.l_type = type;
	lock.l_whence = SEEK_SET;
	lock.l_start = start;
	lock.l_len = length;

	return fcntl(fd, F_OFD_SETLK, &lock) == 0;
}

static gint
file_lock(sqlite3_file *base, gint level)
{
	AgentFile *file = (AgentFile *)base;

	if (file->fd < 0 || level <= file->lock)
		return SQLITE_OK;

	if (file->lock == SQLITE_LOCK_NONE) {
		gboolean ok;

		/* A writer waiting for the readers to go has PENDING. */
		if (!lock_range(file->fd, F_RDLCK, PENDING_BYTE, 1))
			return SQLITE_BUSY;
		ok = lock_range(file->fd, F_RDLCK, SHARED_FIRST, SHARED_SIZE);
		lock_range(file->fd, F_UNLCK, PENDING_BYTE, 1);
		if (!ok)
			return SQLITE_BUSY;
		file->lock = SQLITE_LOCK_SHARED;
	}

	if (level == SQLITE_LOCK_SHARED)
		return SQLITE_OK;
	if (!file->writable)
		return SQLITE_READONLY;

	if (file->lock < SQLITE_LOCK_RESERVED) {
		if (!lock_range(file->fd, F_WRLCK, RESERVED_BYTE, 1))
			return SQLITE_BUSY;
		file->lock = SQLITE_LOCK_RESERVED;
	}

	if (level == SQLITE_LOCK_RESERVED)
		return SQLITE_OK;

	if (file->lock < SQLITE_LOCK_PENDING) {
		if (!lock_range(file->fd, F_WRLCK, PENDING_BYTE, 1))
			return SQLITE_BUSY;
		file->lock = SQLITE_LOCK_PENDING;
	}

	if (level == SQLITE_LOCK_PENDING)
		return SQLITE_OK;

	if (!lock_range(file->fd, F_WRLCK, SHARED_FIRST, SHARED_SIZE))
		return SQLITE_BUSY;
	file->lock = SQLITE_LOCK_EXCLUSIVE;

	return SQLITE_OK;
}

static gint
file_unlock(sqlite3_file *base, gint level)
{
	AgentFile *file = (AgentFile *)base;

	if (file->fd < 0 || level >= file->lock)
		return SQLITE_OK;

	if (level == SQLITE_LOCK_SHARED) {
		if (!lock_range(file->fd, F_RDLCK, SHARED_FIRST, SHARED_SIZE))
			return SQLITE_IOERR_RDLOCK;
		lock_range(file->fd, F_UNLCK, PENDING_BYTE, 2);
	} else {
		lock_range(file->fd, F_UNLCK, PENDING_BYTE, 2 + SHARED_SIZE);
	}

	file->lock = level;
	return SQLITE_OK;
}

static gint
file_check_reserved(sqlite3_file *base, gint *out)
{
	AgentFile *file = (AgentFile *)base;
	struct flock lock;

	*out = 0;
	if (file->fd < 0)
		return SQLITE_OK;
	if (file->lock >= SQLITE_LOCK_RESERVED) {
		*out = 1;
		return SQLITE_OK;
	}

	memset(&lock, 0, sizeof lock);
	lock.l_type = F_WRLCK;
	lock.l_whence = SEEK_SET;
	lock.l_start = RESERVED_BYTE;
	lock.l_len = 1;

	/* A read-only descriptor may ask, though it could not take it. */
	if (fcntl(file->fd, F_OFD_GETLK, &lock) == 0)
		*out = lock.l_type != F_UNLCK;

	return SQLITE_OK;
}

/* ── Files ───────────────────────────────────────────────────────── */

static gint
file_close(sqlite3_file *base)
{
	AgentFile *file = (AgentFile *)base;

	if (file->shm >= 0)
		close(file->shm);
	if (file->fd >= 0)
		close(file->fd);
	g_clear_pointer(&file->path, g_free);
	file->shm = -1;
	file->fd = -1;

	return SQLITE_OK;
}

static gint
file_read(sqlite3_file *base, void *buffer, gint amount, sqlite3_int64 offset)
{
	AgentFile *file = (AgentFile *)base;
	gint done = 0;

	while (file->fd >= 0 && done < amount) {
		gssize got = pread(file->fd, (gchar *)buffer + done,
		                   (gsize)(amount - done), (off_t)offset + done);

		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0)
			return SQLITE_IOERR_READ;
		if (got == 0)
			break;
		done += (gint)got;
	}

	if (done == amount)
		return SQLITE_OK;

	/* The rest is zeroed: SQLite says so, and reads it. */
	memset((gchar *)buffer + done, 0, (gsize)(amount - done));
	return SQLITE_IOERR_SHORT_READ;
}

static gint
file_write(sqlite3_file *base, const void *buffer, gint amount,
           sqlite3_int64 offset)
{
	AgentFile *file = (AgentFile *)base;
	gint done = 0;

	if (!file->writable || file->fd < 0)
		return SQLITE_READONLY;

	while (done < amount) {
		gssize put = pwrite(file->fd, (const gchar *)buffer + done,
		                    (gsize)(amount - done), (off_t)offset + done);

		if (put < 0 && errno == EINTR)
			continue;
		if (put <= 0)
			return errno == ENOSPC ? SQLITE_FULL : SQLITE_IOERR_WRITE;
		done += (gint)put;
	}

	return SQLITE_OK;
}

static gint
file_truncate(sqlite3_file *base, sqlite3_int64 size)
{
	AgentFile *file = (AgentFile *)base;

	if (!file->writable || file->fd < 0)
		return SQLITE_READONLY;

	return ftruncate(file->fd, (off_t)size) == 0 ? SQLITE_OK
	                                             : SQLITE_IOERR_TRUNCATE;
}

static gint
file_sync(sqlite3_file *base, gint flags)
{
	AgentFile *file = (AgentFile *)base;

	(void)flags;

	if (!file->writable || file->fd < 0)
		return SQLITE_OK;

	return fdatasync(file->fd) == 0 ? SQLITE_OK : SQLITE_IOERR_FSYNC;
}

static gint
file_size(sqlite3_file *base, sqlite3_int64 *out)
{
	AgentFile *file = (AgentFile *)base;
	struct stat st;

	*out = 0;
	if (file->fd < 0)
		return SQLITE_OK;
	if (fstat(file->fd, &st) != 0)
		return SQLITE_IOERR_FSTAT;

	*out = (sqlite3_int64)st.st_size;
	return SQLITE_OK;
}

static gint
file_control(sqlite3_file *base, gint op, void *arg)
{
	(void)base;
	(void)op;
	(void)arg;

	return SQLITE_NOTFOUND;
}

static gint
file_sector_size(sqlite3_file *base)
{
	(void)base;

	return 4096;
}

static gint
file_characteristics(sqlite3_file *base)
{
	(void)base;

	return 0;
}

/*
 * The shared WAL index, which is never mapped: "it is there, and this
 * connection cannot vouch for it" sends SQLite to the WAL itself, for an
 * index in private memory.  What the index would have told the other
 * connections is told by the locks alone, taken once, here, before the
 * WAL is read: while they are held no checkpoint writes the database and
 * nobody begins the WAL again.
 *
 * No -shm is no connection that could do either.
 */
static gint
file_shm_map(sqlite3_file *base, gint region, gint size, gint extend,
             void volatile **out)
{
	AgentFile *file = (AgentFile *)base;
	gint64 deadline;

	(void)region;
	(void)size;
	(void)extend;

	*out = NULL;

	if (!file->shm_asked) {
		g_autofree gchar *shm_path = g_strconcat(file->path, "-shm", NULL);

		file->shm_asked = TRUE;
		file->shm = open_guarded(shm_path, O_RDONLY);
		if (file->shm < 0 && errno != ENOENT)
			return SQLITE_CANTOPEN;
	}

	if (file->shm < 0)
		return SQLITE_READONLY_CANTINIT;

	deadline = g_get_monotonic_time() + SHM_WAIT_MS * 1000;

	while (!lock_range(file->shm, F_RDLCK, SHM_READ_FIRST, 1) ||
	       !lock_range(file->shm, F_RDLCK, SHM_READ_LAST, 1)) {
		if (g_get_monotonic_time() >= deadline)
			return SQLITE_BUSY;
		g_usleep(2000);
	}

	return SQLITE_READONLY_CANTINIT;
}

static gint
file_shm_lock(sqlite3_file *base, gint offset, gint n, gint flags)
{
	(void)base;
	(void)offset;
	(void)n;
	(void)flags;

	/* Held already, all that a reader needs of them. */
	return SQLITE_OK;
}

static void
file_shm_barrier(sqlite3_file *base)
{
	(void)base;
}

static gint
file_shm_unmap(sqlite3_file *base, gint delete_flag)
{
	AgentFile *file = (AgentFile *)base;

	(void)delete_flag;

	if (file->shm >= 0)
		close(file->shm);
	file->shm = -1;
	file->shm_asked = FALSE;

	return SQLITE_OK;
}

static const sqlite3_io_methods read_methods = {
	2,
	file_close, file_read, file_write, file_truncate, file_sync, file_size,
	file_lock, file_unlock, file_check_reserved, file_control,
	file_sector_size, file_characteristics,
	file_shm_map, file_shm_lock, file_shm_barrier, file_shm_unmap,
	NULL, NULL
};

/*
 * No shared index at all for a connection that writes: it holds the
 * database exclusively, and SQLite then keeps the index to itself.
 */
static const sqlite3_io_methods write_methods = {
	1,
	file_close, file_read, file_write, file_truncate, file_sync, file_size,
	file_lock, file_unlock, file_check_reserved, file_control,
	file_sector_size, file_characteristics,
	NULL, NULL, NULL, NULL,
	NULL, NULL
};

/* ── The file system ─────────────────────────────────────────────── */

/* pAppData: whether this one writes. */
static gint write_mark;

static gint
vfs_open(sqlite3_vfs *vfs, const char *name, sqlite3_file *base,
         gint flags, gint *out_flags)
{
	AgentFile *file = (AgentFile *)base;
	gboolean writable = vfs->pAppData == &write_mark;
	gint fd;

	memset(file, 0, sizeof *file);
	file->fd = -1;
	file->shm = -1;

	/*
	 * A temporary file has no name.  There is none: a connection here
	 * sorts in memory.  A super-journal is a name read out of a journal
	 * the agent can write, and no transaction here has one.
	 */
	if (name == NULL || (flags & (SQLITE_OPEN_MAIN_DB |
	                              SQLITE_OPEN_MAIN_JOURNAL |
	                              SQLITE_OPEN_WAL)) == 0)
		return SQLITE_CANTOPEN;

	fd = open_guarded(name, !writable ? O_RDONLY
	                        : (flags & SQLITE_OPEN_MAIN_DB) != 0
	                              ? O_RDWR : O_RDWR | O_CREAT);

	if (fd < 0 && !(errno == ENOENT && !writable &&
	                (flags & SQLITE_OPEN_WAL) != 0))
		return SQLITE_CANTOPEN;

	if (fd >= 0 && (flags & SQLITE_OPEN_WAL) != 0) {
		struct stat st;

		if (fstat(fd, &st) != 0 || (gint64)st.st_size > WAL_MAX_BYTES) {
			close(fd);
			return SQLITE_TOOBIG;
		}
	}

	file->fd = fd;
	file->writable = writable;
	file->path = g_strdup(name);
	file->base.pMethods = writable ? &write_methods : &read_methods;

	if (out_flags != NULL)
		*out_flags = writable ? flags
		                      : (flags & ~(SQLITE_OPEN_READWRITE |
		                                   SQLITE_OPEN_CREATE)) |
		                            SQLITE_OPEN_READONLY;

	return SQLITE_OK;
}

/* Only a file SQLite keeps beside a database is ever its to remove. */
static gboolean
is_beside(const gchar *name)
{
	return g_str_has_suffix(name, "-wal") ||
	       g_str_has_suffix(name, "-journal");
}

static gint
vfs_delete(sqlite3_vfs *vfs, const char *name, gint sync_dir)
{
	g_autofree gchar *root = root_of(name);

	(void)sync_dir;

	if (vfs->pAppData != &write_mark || !is_beside(name))
		return SQLITE_IOERR_DELETE;

	return clawt_beneath_remove(root, name, FALSE, NULL)
	           ? SQLITE_OK : SQLITE_IOERR_DELETE;
}

static gint
vfs_access(sqlite3_vfs *vfs, const char *name, gint flags, gint *out)
{
	g_autofree gchar *root = root_of(name);

	(void)vfs;
	(void)flags;

	/* A link there is there, and the open that follows refuses it. */
	*out = clawt_beneath_exists(root, name, FALSE);
	return SQLITE_OK;
}

static gint
vfs_full_pathname(sqlite3_vfs *vfs, const char *name, gint n, char *out)
{
	(void)vfs;

	if (g_strlcpy(out, name, (gsize)n) >= (gsize)n)
		return SQLITE_CANTOPEN;

	return SQLITE_OK;
}

static sqlite3_vfs *
plain_vfs(void)
{
	return sqlite3_vfs_find("unix");
}

static gint
vfs_randomness(sqlite3_vfs *vfs, gint n, char *out)
{
	sqlite3_vfs *plain = plain_vfs();

	(void)vfs;

	return plain->xRandomness(plain, n, out);
}

static gint
vfs_sleep(sqlite3_vfs *vfs, gint microseconds)
{
	(void)vfs;

	g_usleep((gulong)microseconds);
	return microseconds;
}

static gint
vfs_current_time(sqlite3_vfs *vfs, double *out)
{
	(void)vfs;

	*out = 2440587.5 + (double)g_get_real_time() / 86400000000.0;
	return SQLITE_OK;
}

static gint
vfs_last_error(sqlite3_vfs *vfs, gint n, char *out)
{
	(void)vfs;
	(void)n;
	(void)out;

	return errno;
}

static void
fill_vfs(sqlite3_vfs *vfs, const gchar *name, void *data)
{
	memset(vfs, 0, sizeof *vfs);
	vfs->iVersion = 1;
	vfs->szOsFile = sizeof(AgentFile);
	vfs->mxPathname = 4096;
	vfs->zName = name;
	vfs->pAppData = data;
	vfs->xOpen = vfs_open;
	vfs->xDelete = vfs_delete;
	vfs->xAccess = vfs_access;
	vfs->xFullPathname = vfs_full_pathname;
	vfs->xRandomness = vfs_randomness;
	vfs->xSleep = vfs_sleep;
	vfs->xCurrentTime = vfs_current_time;
	vfs->xGetLastError = vfs_last_error;
}

#define READ_VFS  "clawt-agent-read"
#define WRITE_VFS "clawt-agent-write"

static gboolean
register_vfs(void)
{
	static sqlite3_vfs reading;
	static sqlite3_vfs writing;
	static gsize once = 0;

	if (g_once_init_enter(&once)) {
		gboolean ok;

		fill_vfs(&reading, READ_VFS, NULL);
		fill_vfs(&writing, WRITE_VFS, &write_mark);
		ok = sqlite3_vfs_register(&reading, 0) == SQLITE_OK &&
		     sqlite3_vfs_register(&writing, 0) == SQLITE_OK;
		g_once_init_leave(&once, ok ? 1 : 2);
	}

	return once == 1;
}

/* ── In this process ─────────────────────────────────────────────── */

static GMutex      in_process_lock;
static GHashTable *in_process_paths = NULL;

void
clawt_agent_db_set_in_process(const gchar *db_path, gboolean in_process)
{
	guint count;

	g_return_if_fail(db_path != NULL);

	g_mutex_lock(&in_process_lock);
	if (in_process_paths == NULL)
		in_process_paths = g_hash_table_new_full(g_str_hash, g_str_equal,
		                                         g_free, NULL);

	/* Counted: a restarted agent's old runtime can go after its new one. */
	count = GPOINTER_TO_UINT(g_hash_table_lookup(in_process_paths, db_path));
	if (in_process)
		count++;
	else if (count > 0)
		count--;

	if (count > 0)
		g_hash_table_replace(in_process_paths, g_strdup(db_path),
		                     GUINT_TO_POINTER(count));
	else
		g_hash_table_remove(in_process_paths, db_path);
	g_mutex_unlock(&in_process_lock);
}

static gboolean
is_in_process(const gchar *db_path)
{
	gboolean found;

	g_mutex_lock(&in_process_lock);
	found = in_process_paths != NULL &&
	        g_hash_table_contains(in_process_paths, db_path);
	g_mutex_unlock(&in_process_lock);

	return found;
}

/* ── Opening ─────────────────────────────────────────────────────── */

/* A statement over a file somebody crafted has an end. */
static gint
past_deadline(void *data)
{
	/* In milliseconds, as a pointer: nothing to free with the connection. */
	return (gsize)(g_get_monotonic_time() / 1000) > GPOINTER_TO_SIZE(data);
}

static void
set_db_error(GError **error, const gchar *db_path, sqlite3 *db)
{
	gint code = db != NULL ? sqlite3_errcode(db) : SQLITE_NOMEM;

	g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, "reading %s: %s",
	            db_path,
	            code == SQLITE_INTERRUPT ? "it took too long"
	            : db != NULL             ? sqlite3_errmsg(db)
	                                     : "out of memory");
}

sqlite3 *
clawt_agent_db_open(const gchar *db_path, gboolean writable, GError **error)
{
	g_autofree gchar *root = NULL;
	gboolean plain;
	sqlite3 *db = NULL;
	gint rc;

	g_return_val_if_fail(db_path != NULL, NULL);

	plain = is_in_process(db_path);
	root = root_of(db_path);

	if (plain) {
		if (!g_file_test(db_path, G_FILE_TEST_EXISTS))
			return NULL;
	} else {
		g_autoptr(GError) local = NULL;
		gint fd = clawt_beneath_open(root, db_path, FALSE, NULL, &local);

		/* Asked first, for an answer that says which link or FIFO. */
		if (fd < 0) {
			if (!g_error_matches(local, G_IO_ERROR,
			                     G_IO_ERROR_NOT_FOUND))
				g_propagate_error(error, g_steal_pointer(&local));
			return NULL;
		}
		close(fd);

		if (!register_vfs()) {
			g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			                    "SQLite would not take a file layer");
			return NULL;
		}
	}

	rc = sqlite3_open_v2(db_path, &db,
	                     (writable ? SQLITE_OPEN_READWRITE
	                               : SQLITE_OPEN_READONLY) |
	                         SQLITE_OPEN_PRIVATECACHE,
	                     plain ? NULL : writable ? WRITE_VFS : READ_VFS);

	if (rc != SQLITE_OK) {
		set_db_error(error, db_path, db);
		sqlite3_close(db);
		return NULL;
	}

	sqlite3_busy_timeout(db, 2000);
	sqlite3_limit(db, SQLITE_LIMIT_LENGTH, VALUE_MAX);

	/*
	 * The schema in it is as much the agent's as the rows.  A view or a
	 * trigger called what we ask for would run what it says.
	 */
	sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, NULL);
	sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL);
	sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_TRIGGER, 0, NULL);
	sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_VIEW, 0, NULL);

	sqlite3_progress_handler(
		db, 10000, past_deadline,
		GSIZE_TO_POINTER((gsize)(g_get_monotonic_time() / 1000 +
		                         QUERY_SECONDS * 1000)));

	/* Neither reads the file: the exclusive mode has to come first. */
	if (sqlite3_exec(db, "PRAGMA temp_store=MEMORY; "
	                     "PRAGMA cell_size_check=ON; "
	                     "PRAGMA mmap_size=0", NULL, NULL,
	                 NULL) != SQLITE_OK ||
	    (writable && !plain &&
	     sqlite3_exec(db, "PRAGMA locking_mode=EXCLUSIVE", NULL, NULL,
	                  NULL) != SQLITE_OK)) {
		set_db_error(error, db_path, db);
		sqlite3_close(db);
		return NULL;
	}

	/* One snapshot for everything a reader asks, and one scan of the WAL. */
	if (!writable)
		sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);

	return db;
}

void
clawt_agent_db_close(sqlite3 *db)
{
	if (db != NULL)
		sqlite3_close_v2(db);
}

/* ── What the turns cost ─────────────────────────────────────────── */

/* Whether the table has libreclaw's later columns; -1 when it is absent. */
static gint
usage_table_kind(sqlite3 *db, const gchar *db_path, GError **error)
{
	sqlite3_stmt *stmt = NULL;
	gint kind = -1;
	gint rc;

	if (sqlite3_prepare_v2(db, "PRAGMA table_info(token_usage)", -1, &stmt,
	                       NULL) != SQLITE_OK) {
		set_db_error(error, db_path, db);
		return -2;
	}

	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (kind < 0)
			kind = 0;
		if (g_strcmp0((const gchar *)sqlite3_column_text(stmt, 1),
		              "provider_total_micros") == 0)
			kind = 1;
	}

	if (rc != SQLITE_DONE) {
		set_db_error(error, db_path, db);
		kind = -2;
	}
	sqlite3_finalize(stmt);

	return kind;
}

GPtrArray *
clawt_agent_db_read_usage(const gchar *db_path, gint64 since, GError **error)
{
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *sql = NULL;
	sqlite3_stmt *stmt = NULL;
	sqlite3 *db;
	gsize text = 0;
	gint kind;
	gint rc;

	db = clawt_agent_db_open(db_path, FALSE, error);
	if (db == NULL)
		return NULL;

	rows = g_ptr_array_new_with_free_func(
		(GDestroyNotify)lc_db_token_usage_free);

	kind = usage_table_kind(db, db_path, error);
	if (kind < 0) {
		clawt_agent_db_close(db);
		return kind == -1 ? g_steal_pointer(&rows) : NULL;
	}

	sql = g_strdup_printf(
		"SELECT id, recorded_at, session_key, channel, room, provider, "
		"model, input_tokens, output_tokens, cost_usd_micros%s "
		"FROM token_usage WHERE recorded_at >= ?1 "
		"ORDER BY recorded_at DESC, id DESC",
		kind == 1 ? ", provider_session, provider_total_micros" : "");

	if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
		set_db_error(error, db_path, db);
		clawt_agent_db_close(db);
		return NULL;
	}

	/* No bound at all is every row, one with a negative stamp included. */
	sqlite3_bind_int64(stmt, 1, since > 0 ? since : G_MININT64);

	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		LcDbTokenUsage *row;
		gint i;

		for (i = 2; i <= 6; i++)
			text += (gsize)sqlite3_column_bytes(stmt, i);

		if (rows->len >= ROWS_MAX || text > TEXT_MAX) {
			g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
			            "reading %s: it holds more turns than an agent "
			            "can have had", db_path);
			sqlite3_finalize(stmt);
			clawt_agent_db_close(db);
			return NULL;
		}

		row = lc_db_token_usage_new(
			sqlite3_column_int64(stmt, 0),
			sqlite3_column_int64(stmt, 1),
			(const gchar *)sqlite3_column_text(stmt, 2),
			(const gchar *)sqlite3_column_text(stmt, 3),
			(const gchar *)sqlite3_column_text(stmt, 4),
			(const gchar *)sqlite3_column_text(stmt, 5),
			(const gchar *)sqlite3_column_text(stmt, 6),
			sqlite3_column_int64(stmt, 7),
			sqlite3_column_int64(stmt, 8),
			sqlite3_column_int64(stmt, 9));

		if (kind == 1) {
			row->provider_session =
				g_strdup((const gchar *)sqlite3_column_text(stmt, 10));
			if (sqlite3_column_type(stmt, 11) != SQLITE_NULL)
				row->provider_total_micros =
					sqlite3_column_int64(stmt, 11);
		}

		g_ptr_array_add(rows, row);
	}

	if (rc != SQLITE_DONE) {
		set_db_error(error, db_path, db);
		sqlite3_finalize(stmt);
		clawt_agent_db_close(db);
		return NULL;
	}

	sqlite3_finalize(stmt);
	clawt_agent_db_close(db);

	return g_steal_pointer(&rows);
}

gboolean
clawt_agent_db_last_turn(const gchar *db_path, gint64 *last, GError **error)
{
	g_autoptr(GError) local = NULL;
	sqlite3_stmt *stmt = NULL;
	sqlite3 *db;
	gint kind;
	gboolean ok = FALSE;

	*last = 0;

	db = clawt_agent_db_open(db_path, FALSE, &local);
	if (db == NULL) {
		if (local == NULL)
			return TRUE;
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}

	kind = usage_table_kind(db, db_path, error);
	if (kind < 0) {
		clawt_agent_db_close(db);
		return kind == -1;
	}

	if (sqlite3_prepare_v2(db, "SELECT MAX(recorded_at) FROM token_usage",
	                       -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW) {
		*last = sqlite3_column_int64(stmt, 0);
		ok = TRUE;
	} else {
		set_db_error(error, db_path, db);
	}

	sqlite3_finalize(stmt);
	clawt_agent_db_close(db);

	return ok;
}
