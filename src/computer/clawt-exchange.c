/*
 * clawt-exchange.c - The shared drop-box agents pass files through
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "clawt-walk.h"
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
clawt_exchange_make(ClawtExchange *self, const gchar *agent_id,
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

    return TRUE;
}

gboolean
clawt_exchange_prepare(ClawtExchange *self, const gchar *agent_id,
                       GError **error)
{
    if (!clawt_exchange_make(self, agent_id, error))
        return FALSE;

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

/*
 * How many entries the directory of one agent, or shared/, may hold: a
 * directory costs no bytes, so the size limit alone let the walk that
 * applies it take as long as an agent liked.
 */
#define BOX_ENTRIES (500000)

static gint box_entries = BOX_ENTRIES;

void
clawt_exchange_set_box_entries(guint entries)
{
    g_atomic_int_set(&box_entries, entries > 0 ? (gint)entries : BOX_ENTRIES);
}

typedef struct {
    gchar    *path;     /* below the exchange's root */
    gboolean  tree;     /* a directory taken as one entry, all of it */
    gboolean  deep;     /* as far down as the walk goes: not measured */
    dev_t     device;
    ino_t     inode;
    gint64    mtime;
    gint64    size;
    guint     entries;  /* of a box's item, how many are in it */
    gint64    changed;  /* its ctime in nanoseconds, which nobody can set */
    guint     weight;   /* the entries of all items of its size in the box */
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
 * TRUE the first time it is asked about @entry.  The sweep comes round
 * every few minutes, and something it cannot remove is there each time.
 */
static gboolean
say_once(const FileEntry *entry)
{
    static GMutex lock;
    static GHashTable *said = NULL;
    gchar *key = g_strdup_printf("%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT,
                                 (guint64)entry->device,
                                 (guint64)entry->inode);
    gboolean first;

    g_mutex_lock(&lock);
    if (said == NULL)
        said = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    /* The agents choose how many there are. */
    if (g_hash_table_size(said) >= 1000)
        g_hash_table_remove_all(said);
    first = g_hash_table_add(said, key);
    g_mutex_unlock(&lock);

    return first;
}

typedef struct {
    GPtrArray *out;     /* FileEntry: files, and directories too deep */
    GPtrArray *items;   /* FileEntry: what is in the box now walked */
    GPtrArray *full;    /* FileEntry: the items of the boxes over the limit */
    guint      limit;
    guint      entries; /* in the box now walked */
} CollectWalk;

static FileEntry *
file_entry_new(ClawtWalk *walk, const gchar *name, const struct stat *info)
{
    const gchar *where = clawt_walk_get_where(walk);
    FileEntry *entry = g_new0(FileEntry, 1);

    entry->path = (*where != '\0') ? g_strconcat(where, "/", name, NULL)
                                   : g_strdup(name);
    entry->tree = S_ISDIR(info->st_mode);
    entry->device = info->st_dev;
    entry->inode = info->st_ino;
    entry->mtime = (gint64)info->st_mtime;
    entry->changed = (gint64)info->st_ctim.tv_sec * 1000000000 +
                     (gint64)info->st_ctim.tv_nsec;

    return entry;
}

/* The box now walked is done with: its items matter if it was too full. */
static void
box_done(CollectWalk *collect)
{
    if (collect->entries > collect->limit) {
        guint i;

        for (i = 0; i < collect->items->len; i++)
            g_ptr_array_add(collect->full,
                            g_ptr_array_index(collect->items, i));
        g_ptr_array_set_free_func(collect->items, NULL);
        g_ptr_array_set_size(collect->items, 0);
        g_ptr_array_set_free_func(collect->items, file_entry_free);
    }
    g_ptr_array_set_size(collect->items, 0);
    collect->entries = 0;
}

/*
 * The files under the exchange, with paths from its root.
 *
 * Every agent's computer has a directory in here that it can write, so
 * each one is entered from the one above and never through a link: a name
 * asked about and then opened again from the top could be a link to the
 * operator's own files by then, and the sweep would delete those.
 *
 * A directory as deep as the walk goes is one entry that nothing is known
 * about but that it is there.
 */
static ClawtWalkAnswer
on_collect_walk(ClawtWalk *walk, ClawtWalkEvent event, gint dir,
                const gchar *name, const struct stat *info, gint errnum,
                gpointer user_data)
{
    CollectWalk *collect = user_data;
    gint delay = g_atomic_int_get(&collect_delay_us);
    guint depth = clawt_walk_get_depth(walk);
    FileEntry *entry;

    (void)dir;
    (void)errnum;

    if (event == CLAWT_WALK_LEFT && depth == 0)
        box_done(collect);

    if (event == CLAWT_WALK_DEEP) {
        entry = file_entry_new(walk, name, info);
        entry->deep = TRUE;
        g_ptr_array_add(collect->out, entry);
        return CLAWT_WALK_NEXT;
    }

    if (event != CLAWT_WALK_FOUND)
        return depth > 0 && collect->entries > collect->limit
            ? CLAWT_WALK_UP : CLAWT_WALK_NEXT;

    if (delay > 0)
        g_usleep((gulong)delay);

    if (depth > 0) {
        if (depth == 1)
            g_ptr_array_add(collect->items, file_entry_new(walk, name, info));
        ((FileEntry *)g_ptr_array_index(collect->items,
                                        collect->items->len - 1))->entries++;
        if (++collect->entries > collect->limit)
            return CLAWT_WALK_UP;
    }

    if (S_ISLNK(info->st_mode))
        return CLAWT_WALK_NEXT;
    if (S_ISDIR(info->st_mode))
        return CLAWT_WALK_ENTER;

    entry = file_entry_new(walk, name, info);
    entry->size = (gint64)info->st_size;
    g_ptr_array_add(collect->out, entry);

    return CLAWT_WALK_NEXT;
}

/* @full: (nullable): the items of the directories that hold too much */
static void
collect(const gchar *root, GPtrArray *out, GPtrArray *full)
{
    g_autoptr(GPtrArray) items =
        g_ptr_array_new_with_free_func(file_entry_free);
    g_autoptr(GPtrArray) unwanted =
        g_ptr_array_new_with_free_func(file_entry_free);
    CollectWalk walk = { NULL, NULL, NULL, 0, 0 };
    gint fd = clawt_beneath_open_dir(root, NULL, FALSE, NULL);

    walk.out = out;
    walk.items = items;
    walk.full = full != NULL ? full : unwanted;
    walk.limit = (guint)g_atomic_int_get(&box_entries);
    if (fd >= 0)
        clawt_walk(fd, on_collect_walk, &walk);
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
    g_autoptr(GError) error = NULL;
    struct stat info;
    gboolean gone;
    gint dir;

    dir = clawt_beneath_open_dir(root, parent, FALSE, NULL);
    if (dir < 0)
        return FALSE;

    gone = fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) == 0 &&
           info.st_dev == entry->device && info.st_ino == entry->inode &&
           (entry->tree
                ? clawt_beneath_remove_at(dir, name, entry->path, &error)
                : unlinkat(dir, name, 0) == 0);
    close(dir);

    if (error != NULL && say_once(entry))
        g_message("exchange: %s", error->message);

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
    collect(self->root, files, NULL);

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

/* Of the size there is most of first, and of that the newest first. */
static gint
by_weight(gconstpointer a, gconstpointer b)
{
    const FileEntry *left = *(FileEntry * const *)a;
    const FileEntry *right = *(FileEntry * const *)b;

    if (left->weight != right->weight)
        return left->weight > right->weight ? -1 : 1;
    if (left->changed != right->changed)
        return left->changed > right->changed ? -1 : 1;

    return 0;
}

/*
 * Whose an item is cannot be told: every computer writes as the user the
 * daemon runs as.  But whatever filled the box is most of what is in it,
 * so the items are put together by size -- loose files, small directories,
 * larger ones, each up to twice the one before -- and each is given the
 * entries of all of its size.  A hundred thousand loose files then weigh
 * more than one directory of a hundred, which is somebody else's.
 */
static void
weigh_items(GPtrArray *full)
{
    g_autoptr(GHashTable) sizes = g_hash_table_new_full(g_str_hash,
                                                        g_str_equal,
                                                        g_free, NULL);
    guint pass;
    guint i;

    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < full->len; i++) {
            FileEntry *item = g_ptr_array_index(full, i);
            const gchar *end = strchr(item->path, '/');
            g_autofree gchar *key = g_strdup_printf(
                "%u/%.*s", g_bit_storage(item->entries),
                end != NULL ? (gint)(end - item->path)
                            : (gint)strlen(item->path), item->path);
            guint sum = GPOINTER_TO_UINT(g_hash_table_lookup(sizes, key));

            if (pass == 0)
                g_hash_table_replace(sizes, g_steal_pointer(&key),
                                     GUINT_TO_POINTER(sum + item->entries));
            else
                item->weight = sum;
        }
    }
}

/* How many entries @box, the first name of a path, still has in @items. */
static void
box_change(GHashTable *boxes, const gchar *path, gint by)
{
    const gchar *end = strchr(path, '/');
    gchar *box = end != NULL ? g_strndup(path, (gsize)(end - path))
                             : g_strdup(path);
    gint now = GPOINTER_TO_INT(g_hash_table_lookup(boxes, box));

    g_hash_table_replace(boxes, box, GINT_TO_POINTER(now + by));
}

static gint
box_count(GHashTable *boxes, const gchar *path)
{
    const gchar *end = strchr(path, '/');
    g_autofree gchar *box = end != NULL
        ? g_strndup(path, (gsize)(end - path)) : g_strdup(path);

    return GPOINTER_TO_INT(g_hash_table_lookup(boxes, box));
}

/*
 * Takes from each directory that holds too much what there is most of
 * (weigh_items()) until half of the limit is left of what was counted.
 * Returns how many items went.
 */
static guint
thin_out(const gchar *root, GPtrArray *full)
{
    g_autoptr(GHashTable) boxes = g_hash_table_new_full(g_str_hash,
                                                        g_str_equal,
                                                        g_free, NULL);
    const gint limit = g_atomic_int_get(&box_entries);
    guint removed = 0;
    guint i;

    for (i = 0; i < full->len; i++) {
        FileEntry *item = g_ptr_array_index(full, i);

        box_change(boxes, item->path, (gint)item->entries);
    }

    weigh_items(full);
    g_ptr_array_sort(full, by_weight);

    for (i = 0; i < full->len; i++) {
        FileEntry *item = g_ptr_array_index(full, i);

        if (box_count(boxes, item->path) <= limit / 2 ||
            !remove_entry(root, item))
            continue;
        box_change(boxes, item->path, -(gint)item->entries);
        removed++;
    }

    if (removed > 0)
        g_message("exchange: removed %u entries of directories in %s "
                  "that held more than %d files and directories",
                  removed, root, limit);

    return removed;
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
    guint deep = 0;
    guint rounds;
    guint i;

    /*
     * Again after a directory was thinned out, since the walk had left it
     * where the limit was reached; bounded, because it may be filled as
     * fast as it is emptied.
     */
    for (rounds = 0; ; rounds++) {
        g_autoptr(GPtrArray) full =
            g_ptr_array_new_with_free_func(file_entry_free);
        guint thinned;

        g_clear_pointer(&files, g_ptr_array_unref);
        files = g_ptr_array_new_with_free_func(file_entry_free);
        collect(root, files, full);

        if (max_bytes <= 0 || full->len == 0 || rounds >= 20)
            break;
        thinned = thin_out(root, full);
        if (thinned == 0)
            break;
        removed += thinned;
    }

    now = g_get_real_time() / G_USEC_PER_SEC;

    for (i = 0; i < files->len; i++)
        total += ((FileEntry *)g_ptr_array_index(files, i))->size;

    g_ptr_array_sort(files, by_mtime);

    for (i = 0; i < files->len; i++) {
        FileEntry *entry = g_ptr_array_index(files, i);
        gboolean too_old = (max_age_days > 0) &&
                           (now - entry->mtime >
                            (gint64)max_age_days * 24 * 60 * 60);
        gboolean over_cap = (max_bytes > 0) &&
                            (total > max_bytes || entry->deep);

        if (!too_old && !over_cap)
            continue;

        if (!remove_entry(root, entry))
            continue;

        total -= entry->size;
        removed++;
        if (entry->deep)
            deep++;
    }

    /* Counted, not named one by one: the agents choose how many. */
    if (deep > 0)
        g_message("exchange: removed %u director%s in %s nested more than "
                  "%d levels deep", deep, deep == 1 ? "y" : "ies", root,
                  CLAWT_WALK_LEVELS);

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
