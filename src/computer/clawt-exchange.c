/*
 * clawt-exchange.c - The shared drop-box agents pass files through
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "computer/clawt-exchange.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct _ClawtExchange {
    GObject parent_instance;

    gchar  *root;
    gint64  max_bytes;
};

G_DEFINE_FINAL_TYPE(ClawtExchange, clawt_exchange, G_TYPE_OBJECT)

ClawtExchange *
clawt_exchange_new(const gchar *root, gint64 max_bytes)
{
    ClawtExchange *self = g_object_new(CLAWT_TYPE_EXCHANGE, NULL);

    g_return_val_if_fail(root != NULL, NULL);

    self->root = clawt_expand_path(root);
    self->max_bytes = max_bytes;

    return self;
}

const gchar *
clawt_exchange_get_root(ClawtExchange *self)
{
    g_return_val_if_fail(CLAWT_IS_EXCHANGE(self), NULL);

    return self->root;
}

/*
 * Applies defaults.exchange_max_bytes, oldest file first.
 *
 * The cap had been declared, defaulted to a gigabyte, generated into the
 * example config and documented since the schema was written, while
 * clawt_exchange_sweep() -- the only thing that reads max_bytes -- was
 * called by nothing outside a test.  So the exchange grew without limit
 * and the setting that says otherwise had never removed a byte.
 *
 * Here rather than on a timer because this is the moment the exchange is
 * asked for anything: the daemon prepares it when an agent starts and
 * again before every file put, which is every way the daemon knows of
 * that it can grow.  A file an agent writes through the mount inside its
 * own computer is not seen until one of those happens -- which makes
 * this a cap rather than a watchdog, and the schema says so.
 */
static void
enforce_cap(ClawtExchange *self)
{
    guint removed;

    if (self->max_bytes <= 0)
        return;

    removed = clawt_exchange_sweep(self, 0);

    /*
     * Said out loud.  Deleting somebody's files silently, on a path they
     * did not ask to run, is how a cap gets mistaken for data loss.
     */
    if (removed > 0)
        g_message("exchange: removed %u file%s to stay under the "
                  "%" G_GINT64_FORMAT " byte cap "
                  "(defaults.exchange_max_bytes)",
                  removed, (removed == 1) ? "" : "s", self->max_bytes);
}

gboolean
clawt_exchange_prepare(ClawtExchange *self, const gchar *agent_id,
                       GError **error)
{
    g_autofree gchar *shared = NULL;
    g_autofree gchar *own = NULL;

    g_return_val_if_fail(CLAWT_IS_EXCHANGE(self), FALSE);

    if (!clawt_ensure_dir(self->root, 0700, error))
        return FALSE;

    shared = g_build_filename(self->root, "shared", NULL);
    if (!clawt_ensure_dir(shared, 0700, error))
        return FALSE;

    if (agent_id != NULL) {
        own = g_build_filename(self->root, agent_id, NULL);

        if (!clawt_ensure_dir(own, 0700, error))
            return FALSE;
    }

    enforce_cap(self);

    return TRUE;
}

GPtrArray *
clawt_exchange_get_mounts(ClawtExchange *self, const gchar *agent_id)
{
    GPtrArray *mounts;
    ClawtMount *mount;

    g_return_val_if_fail(CLAWT_IS_EXCHANGE(self), NULL);

    mounts = g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);

    /*
     * The whole exchange, read-only.  Reading across the exchange is
     * deliberate -- that is how an agent picks up what another left for
     * it -- and the read-write grants below are layered on top.
     *
     * Shared relabelling (:z), not private (:Z).  Several containers see
     * this directory at once, and a private label would let whichever one
     * started last make it unreadable to the others -- which is exactly
     * the failure the exchange exists to avoid.
     */
    mount = clawt_mount_new(self->root, CLAWT_EXCHANGE_MOUNT_POINT);
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RO);
    clawt_mount_set_create(mount, TRUE);
    clawt_mount_set_relabel(mount, CLAWT_RELABEL_SHARED);
    g_ptr_array_add(mounts, mount);

    {
        g_autofree gchar *shared_source = g_build_filename(self->root,
                                                           "shared", NULL);
        g_autofree gchar *shared_target =
            g_build_filename(CLAWT_EXCHANGE_MOUNT_POINT, "shared", NULL);

        mount = clawt_mount_new(shared_source, shared_target);
        clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
        clawt_mount_set_create(mount, TRUE);
        clawt_mount_set_relabel(mount, CLAWT_RELABEL_SHARED);
        g_ptr_array_add(mounts, mount);
    }

    if (agent_id != NULL) {
        g_autofree gchar *own_source = g_build_filename(self->root, agent_id,
                                                        NULL);
        g_autofree gchar *own_target =
            g_build_filename(CLAWT_EXCHANGE_MOUNT_POINT, agent_id, NULL);

        mount = clawt_mount_new(own_source, own_target);
        clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
        clawt_mount_set_create(mount, TRUE);
        clawt_mount_set_relabel(mount, CLAWT_RELABEL_SHARED);
        g_ptr_array_add(mounts, mount);
    }

    return mounts;
}

gchar *
clawt_exchange_resolve(ClawtExchange  *self,
                       const gchar    *agent_id,
                       const gchar    *relative,
                       gboolean        for_writing,
                       GError        **error)
{
    g_autofree gchar *joined = NULL;
    g_autofree gchar *canonical = NULL;
    g_autofree gchar *root_canonical = NULL;
    g_autofree gchar *shared_prefix = NULL;
    g_autofree gchar *own_prefix = NULL;

    g_return_val_if_fail(CLAWT_IS_EXCHANGE(self), NULL);
    g_return_val_if_fail(relative != NULL, NULL);

    if (g_path_is_absolute(relative)) {
        /*
         * An agent may hand back the in-computer path it was given, which
         * is the mount point rather than the host directory.  Accepting it
         * saves a class of confusing refusal; anything else absolute is
         * still rejected below by the containment check.
         */
        if (g_str_has_prefix(relative, CLAWT_EXCHANGE_MOUNT_POINT))
            relative += strlen(CLAWT_EXCHANGE_MOUNT_POINT);
    }

    while (*relative == G_DIR_SEPARATOR)
        relative++;

    joined = g_build_filename(self->root, relative, NULL);

    /*
     * Canonicalised before the check, so `..` and a symlink whose target
     * is outside are caught by the same test.  Two separate tests for the
     * two cases is how one of them ends up not quite matching the other.
     */
    canonical = clawt_canonicalize_missing(joined);
    root_canonical = clawt_canonicalize_missing(self->root);

    if (canonical == NULL || root_canonical == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' could not be resolved", relative);
        return NULL;
    }

    if (!clawt_path_is_within(canonical, root_canonical)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "'%s' is outside the exchange", relative);
        return NULL;
    }

    if (!for_writing)
        return g_steal_pointer(&canonical);

    /*
     * Reading is open across the exchange; writing is not.  An agent that
     * could overwrite another's drop-box could quietly replace the file
     * that agent was about to act on.
     */
    shared_prefix = g_build_filename(root_canonical, "shared", NULL);

    if (clawt_path_is_within(canonical, shared_prefix))
        return g_steal_pointer(&canonical);

    if (agent_id != NULL) {
        own_prefix = g_build_filename(root_canonical, agent_id, NULL);

        if (clawt_path_is_within(canonical, own_prefix))
            return g_steal_pointer(&canonical);
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                "you may write to shared/ and to %s/, not to '%s'",
                agent_id != NULL ? agent_id : "your own directory", relative);

    return NULL;
}

GPtrArray *
clawt_exchange_list(ClawtExchange *self, const gchar *relative)
{
    g_autofree gchar *path = NULL;
    g_autoptr(GDir) dir = NULL;
    GPtrArray *out;
    const gchar *name;

    g_return_val_if_fail(CLAWT_IS_EXCHANGE(self), NULL);

    path = (relative != NULL && *relative != '\0')
           ? clawt_exchange_resolve(self, NULL, relative, FALSE, NULL)
           : g_strdup(self->root);

    if (path == NULL)
        return NULL;

    dir = g_dir_open(path, 0, NULL);
    if (dir == NULL)
        return NULL;

    out = g_ptr_array_new_with_free_func(g_free);

    while ((name = g_dir_read_name(dir)) != NULL)
        g_ptr_array_add(out, g_strdup(name));

    g_ptr_array_sort_values(out, (GCompareFunc)g_strcmp0);

    return out;
}

typedef struct {
    gchar  *path;       /* below the exchange's root */
    dev_t   device;
    ino_t   inode;
    gint64  mtime;
    gint64  size;
} FileEntry;

static void
file_entry_free(gpointer data)
{
    FileEntry *entry = data;

    g_free(entry->path);
    g_free(entry);
}

/* For tests only: a pause per entry the walk reads (VENTURE #212). */
static gint collect_delay_us = 0;

void
clawt_exchange_set_walk_delay(guint microseconds)
{
    g_atomic_int_set(&collect_delay_us, (gint)microseconds);
}

/*
 * The files under @fd, which is taken over, with paths from @where.
 *
 * Every agent's computer has a directory in here that it can write, so
 * each one is entered from the one above and never through a link: a name
 * asked about and then opened again from the top could be a link to the
 * operator's own files by then, and the sweep would delete those.
 */
static void
collect_at(gint fd, const gchar *where, GPtrArray *out)
{
    DIR *dir = fdopendir(fd);
    struct dirent *item;

    if (dir == NULL) {
        close(fd);
        return;
    }

    while ((item = readdir(dir)) != NULL) {
        g_autofree gchar *child = NULL;
        struct stat info;
        gint delay = g_atomic_int_get(&collect_delay_us);

        if (strcmp(item->d_name, ".") == 0 ||
            strcmp(item->d_name, "..") == 0)
            continue;

        if (delay > 0)
            g_usleep((gulong)delay);

        if (fstatat(fd, item->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0)
            continue;

        if (S_ISLNK(info.st_mode))
            continue;

        child = (*where != '\0')
                ? g_strconcat(where, "/", item->d_name, NULL)
                : g_strdup(item->d_name);

        if (S_ISDIR(info.st_mode)) {
            gint below = openat(fd, item->d_name,
                                O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
                                O_CLOEXEC);

            if (below >= 0)
                collect_at(below, child, out);
        } else {
            FileEntry *entry = g_new0(FileEntry, 1);

            entry->path = g_steal_pointer(&child);
            entry->device = info.st_dev;
            entry->inode = info.st_ino;
            entry->mtime = (gint64)info.st_mtime;
            entry->size = (gint64)info.st_size;
            g_ptr_array_add(out, entry);
        }
    }

    closedir(dir);
}

static void
collect(const gchar *root, GPtrArray *out)
{
    gint fd = clawt_beneath_open_dir(root, NULL, FALSE, NULL);

    if (fd >= 0)
        collect_at(fd, "", out);
}

/*
 * Removes one file the walk found, if it is still that file.  Its
 * directory is opened again from the root, following nothing, and the
 * name in it has to be the inode that was measured: anything else was put
 * there since, and is not what was judged old or too much.
 */
static gboolean
remove_entry(const gchar *root, const FileEntry *entry)
{
    g_autofree gchar *parent = g_path_get_dirname(entry->path);
    g_autofree gchar *name = g_path_get_basename(entry->path);
    struct stat info;
    gboolean gone;
    gint dir;

    dir = clawt_beneath_open_dir(root, parent, FALSE, NULL);
    if (dir < 0)
        return FALSE;

    gone = fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) == 0 &&
           info.st_dev == entry->device && info.st_ino == entry->inode &&
           unlinkat(dir, name, 0) == 0;
    close(dir);

    return gone;
}

gint64
clawt_exchange_get_size(ClawtExchange *self)
{
    g_autoptr(GPtrArray) files = NULL;
    gint64 total = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_EXCHANGE(self), 0);

    files = g_ptr_array_new_with_free_func(file_entry_free);
    collect(self->root, files);

    for (i = 0; i < files->len; i++)
        total += ((FileEntry *)g_ptr_array_index(files, i))->size;

    return total;
}

static gint
by_mtime(gconstpointer a, gconstpointer b)
{
    const FileEntry *left = *(FileEntry * const *)a;
    const FileEntry *right = *(FileEntry * const *)b;

    if (left->mtime < right->mtime)
        return -1;
    if (left->mtime > right->mtime)
        return 1;

    return 0;
}

/*
 * The walk and the removals, from a root and a cap: no member of the
 * object is read, so it runs on a worker as well as on the caller's
 * thread.
 */
static guint
sweep_root(const gchar *root, gint64 max_bytes, gint max_age_days)
{
    g_autoptr(GPtrArray) files = NULL;
    gint64 now;
    gint64 total = 0;
    guint removed = 0;
    guint i;

    files = g_ptr_array_new_with_free_func(file_entry_free);
    collect(root, files);

    now = g_get_real_time() / G_USEC_PER_SEC;

    for (i = 0; i < files->len; i++)
        total += ((FileEntry *)g_ptr_array_index(files, i))->size;

    g_ptr_array_sort(files, by_mtime);

    for (i = 0; i < files->len; i++) {
        FileEntry *entry = g_ptr_array_index(files, i);
        gboolean too_old = (max_age_days > 0) &&
                           (now - entry->mtime >
                            (gint64)max_age_days * 24 * 60 * 60);
        gboolean over_cap = (max_bytes > 0) && (total > max_bytes);

        if (!too_old && !over_cap)
            continue;

        if (!remove_entry(root, entry))
            continue;

        total -= entry->size;
        removed++;
    }

    return removed;
}

guint
clawt_exchange_sweep(ClawtExchange *self, gint max_age_days)
{
    g_return_val_if_fail(CLAWT_IS_EXCHANGE(self), 0);

    return sweep_root(self->root, self->max_bytes, max_age_days);
}

typedef struct {
    gchar  *root;
    gint64  max_bytes;
    gint    max_age_days;
} SweepJob;

static void
sweep_job_free(gpointer data)
{
    SweepJob *job = data;

    g_free(job->root);
    g_free(job);
}

static void
sweep_in_thread(GTask *task, gpointer source, gpointer task_data,
                GCancellable *cancellable)
{
    SweepJob *job = task_data;

    (void)source;
    (void)cancellable;

    g_task_return_int(task, (gssize)sweep_root(job->root, job->max_bytes,
                                               job->max_age_days));
}

void
clawt_exchange_sweep_async(ClawtExchange       *self,
                           gint                 max_age_days,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    g_autoptr(GTask) task = NULL;
    SweepJob *job;

    g_return_if_fail(CLAWT_IS_EXCHANGE(self));

    job = g_new0(SweepJob, 1);
    job->root = g_strdup(self->root);
    job->max_bytes = self->max_bytes;
    job->max_age_days = max_age_days;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, clawt_exchange_sweep_async);
    g_task_set_task_data(task, job, sweep_job_free);
    g_task_run_in_thread(task, sweep_in_thread);
}

guint
clawt_exchange_sweep_finish(ClawtExchange  *self,
                            GAsyncResult   *result,
                            GError        **error)
{
    gssize removed;

    g_return_val_if_fail(g_task_is_valid(result, self), 0);

    removed = g_task_propagate_int(G_TASK(result), error);

    return removed > 0 ? (guint)removed : 0;
}

static void
clawt_exchange_finalize(GObject *object)
{
    ClawtExchange *self = CLAWT_EXCHANGE(object);

    g_free(self->root);

    G_OBJECT_CLASS(clawt_exchange_parent_class)->finalize(object);
}

static void
clawt_exchange_class_init(ClawtExchangeClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = clawt_exchange_finalize;
}

static void
clawt_exchange_init(ClawtExchange *self)
{
    (void)self;
}
