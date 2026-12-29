/*
 * clawt-task-scope.c - A cgroup per task, ended with the task
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Every cgroup filesystem call in this file runs on one private
 * GThreadPool thread (max 1, exclusive).  The main context only queues
 * a job and applies the result.  The pool is FIFO, so a scope's mkdir,
 * cgroup.kill and rmdir cannot pass each other.  g_mkdir, g_rmdir,
 * g_dir_open, g_file_get_contents, g_file_test, setxattr, getxattr, the
 * cgroup.kill write and g_usleep appear only in the worker_* helpers
 * and in scope_worker(), which is the pool function.
 *
 * Two daemons can share one cgroup and know a task by the same id: one
 * was started on a copy of the other's state.  So a scope carries its
 * owner in an extended attribute, and only the owner's are ended
 * (VENTURE #1080).  One with no mark, from an older daemon that may be
 * running still, is somebody else's as well.
 *
 * clawt_task_scopes_stop() does not iterate the caller's context.  The
 * worker pushes each finished job onto a queue and wakes that context.
 * Stop publishes a second context before the flush job is queued, then
 * iterates only the second one.  A source already attached to the
 * caller's context (a broker completion, a spend refresh) stays queued.
 */

#include "clawtilla.h"
#include "task/clawt-task-scope.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <glib/gstdio.h>

#define SCOPE_PREFIX       "clawtilla-task-"
#define PROBE_TEMPLATE     "clawtilla-probe-XXXXXX"
#define END_POLL_MS        (50)
#define END_RETRY_MS       (1000)
#define DISPOSE_WAIT_US    (G_USEC_PER_SEC)
#define MAX_GENERATIONS    (64)

/* Whose a scope is: what clawt_task_scopes_set_owner() was given. */
#define OWNER_XATTR        "user.clawtilla.owner"
#define OWNER_MAX          (128)

typedef enum {
    JOB_PROBE,
    JOB_LEFTOVERS,
    JOB_ENTER,
    JOB_END,
    JOB_FLUSH
} JobKind;

typedef struct {
    ClawtTaskScopes *self;
    gchar           *path;
    GSource         *source;
    gint64           deadline;
    gboolean         warned;
    gboolean         busy;
} Ending;

typedef struct {
    ClawtTaskScopesEnterFunc  func;
    gpointer                  user_data;
    GDestroyNotify            notify;
} EnterWait;

typedef struct {
    gchar     *task_id;
    GPtrArray *waiters;
    gboolean   end_requested;
    gboolean   queued;
} Pending;

/*
 * Copied inputs and the worker's answer.  The pool thread never reads
 * the object's hashes.  The main context frees the job after apply.
 */
typedef struct {
    JobKind        kind;
    ClawtTaskScopes *self;
    guint          delay_ms;
    gboolean       plain;
    gboolean       counted;
    gboolean       mark_unavailable;
    gint           code;
    gint           err;
    gboolean       empty;
    gboolean       removed;
    gchar         *base;
    gchar         *owner;
    gchar         *task_id;
    gchar         *path;
    gchar         *made_path;
    gchar         *reason;
    GPtrArray     *paths;
    GPtrArray     *names;
    GPtrArray     *foreign;
    GPtrArray     *collides;
} Job;

struct _ClawtTaskScopes {
    GObject       parent_instance;

    GMainContext *context;
    GMainContext *stop_context; /* atomic; stop iterates only this */
    GSource      *reply_source; /* caller's context; does not ref self */
    GSource      *stop_source;  /* stop_context; does not ref self */
    GMutex        reply_mu;
    GQueue        replies;      /* Job *; worker pushes, a context pops */
    gint          reply_hold;   /* atomic; stop owns the queue while set */
    gchar        *base;
    gchar        *owner;
    gchar        *unavailable;
    gboolean      probing;
    gboolean      plain;
    gboolean      stopping;
    gboolean      stop_done;
    guint         delay_ms;
    guint         inflight;
    GThreadPool  *pool;
    GPtrArray    *made;       /* pool thread only, after the pool exists */
    GHashTable   *scopes;     /* task id -> dir */
    GHashTable   *ending;     /* dir -> Ending */
    GHashTable   *pending;    /* task id -> Pending */
    ClawtTaskScopesOwnsFunc owns;
    gpointer      owns_data;
};

G_DEFINE_FINAL_TYPE(ClawtTaskScopes, clawt_task_scopes, G_TYPE_OBJECT)

static void queue_job(ClawtTaskScopes *self, Job *job);
static void begin_ending(ClawtTaskScopes *self, const gchar *dir);
static void finish_pending(ClawtTaskScopes *self, const gchar *task_id,
                           const gchar *dir, const GError *error);
static void ensure_reply_source(ClawtTaskScopes *self);
static void ensure_stop_context(ClawtTaskScopes *self);

static gboolean
task_id_is_plain(const gchar *task_id)
{
    const gchar *p;

    if (task_id == NULL || *task_id == '\0')
        return FALSE;

    for (p = task_id; *p != '\0'; p++) {
        if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
            return FALSE;
    }
    return TRUE;
}

static gchar *
scope_name_task_id(const gchar *name)
{
    const gchar *dot;
    g_autofree gchar *task_id = NULL;

    if (!g_str_has_prefix(name, SCOPE_PREFIX))
        return NULL;

    name += strlen(SCOPE_PREFIX);
    dot = strchr(name, '.');
    task_id = dot != NULL ? g_strndup(name, (gsize)(dot - name))
                          : g_strdup(name);
    return task_id_is_plain(task_id) ? g_steal_pointer(&task_id) : NULL;
}

static gchar *
scope_dir_in(const gchar *base, const gchar *task_id, guint generation)
{
    g_autofree gchar *name = NULL;

    if (generation == 1)
        name = g_strconcat(SCOPE_PREFIX, task_id, NULL);
    else
        name = g_strdup_printf(SCOPE_PREFIX "%s.%u", task_id, generation);
    return g_build_filename(base, name, NULL);
}

/* --- pool thread: filesystem --------------------------------------- */

/*
 * Pool thread.  Reads /proc/self/cgroup.  Not called from the main
 * context.
 */
static gchar *
worker_own_cgroup_dir(void)
{
    g_autofree gchar *contents = NULL;
    g_auto(GStrv) lines = NULL;
    gsize i;

    if (!g_file_get_contents("/proc/self/cgroup", &contents, NULL, NULL))
        return NULL;

    lines = g_strsplit(contents, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        const gchar *path;

        if (!g_str_has_prefix(lines[i], "0::"))
            continue;

        path = lines[i] + 3;
        if (*path == '\0' || g_strcmp0(path, "/") == 0)
            return g_strdup("/sys/fs/cgroup");
        if (*path != '/')
            return g_strconcat("/sys/fs/cgroup/", path, NULL);
        return g_strconcat("/sys/fs/cgroup", path, NULL);
    }
    return NULL;
}

/* Pool thread.  Writes one cgroup file, including cgroup.kill. */
static gboolean
worker_write_one(const gchar *dir, const gchar *file, const gchar *text)
{
    g_autofree gchar *path = g_build_filename(dir, file, NULL);
    gssize written;
    gint saved;
    gint fd;

    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return FALSE;

    written = write(fd, text, strlen(text));
    saved = errno;
    close(fd);
    errno = saved;
    return written == (gssize)strlen(text);
}

/* Pool thread.  Reads cgroup.events. */
static gboolean
worker_cgroup_is_empty(const gchar *dir)
{
    g_autofree gchar *path = g_build_filename(dir, "cgroup.events", NULL);
    g_autofree gchar *contents = NULL;
    g_auto(GStrv) lines = NULL;
    gsize i;

    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return !g_file_test(dir, G_FILE_TEST_EXISTS);

    lines = g_strsplit(contents, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        if (g_str_has_prefix(lines[i], "populated "))
            return g_strcmp0(lines[i] + strlen("populated "), "0") == 0;
    }
    return FALSE;
}

/* Pool thread.  Lists and rmdirs. */
static gboolean
worker_remove_tree(const gchar *dir)
{
    g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
    const gchar *name;

    while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
        g_autofree gchar *child = g_build_filename(dir, name, NULL);

        if (g_file_test(child, G_FILE_TEST_IS_DIR) &&
            !g_file_test(child, G_FILE_TEST_IS_SYMLINK) &&
            !worker_remove_tree(child))
            return FALSE;
    }
    return g_rmdir(dir) == 0 || errno == ENOENT;
}

/* Pool thread.  setxattr and the cgroup.kill write. */
static void
worker_end_scope(const gchar *dir)
{
    if (setxattr(dir, LC_TASK_CGROUP_ENDED_XATTR, "1", 1, 0) != 0 &&
        errno != ENOENT)
        g_warning("task scope: cannot mark %s ended: %s", dir,
                  g_strerror(errno));

    if (!worker_write_one(dir, "cgroup.kill", "1") && errno != ENOENT)
        g_warning("task scope: cannot end %s: %s", dir, g_strerror(errno));
}

/* Pool thread.  Says whose @dir is.  A plain test directory may not take it. */
static void
worker_mark_owner(const gchar *dir, const gchar *owner, gboolean plain)
{
    if (owner == NULL)
        return;

    if (setxattr(dir, OWNER_XATTR, owner, strlen(owner), 0) != 0 && !plain)
        g_message("task scope: cannot mark %s as this daemon's, so a later "
                  "run will leave it alone: %s", dir, g_strerror(errno));
}

/* Pool thread.  Whether @dir carries @owner's mark. */
static gboolean
worker_is_owned(const gchar *dir, const gchar *owner)
{
    gchar mark[OWNER_MAX];
    gssize length;

    if (owner == NULL)
        return FALSE;

    length = getxattr(dir, OWNER_XATTR, mark, sizeof(mark));

    return length == (gssize)strlen(owner) &&
           memcmp(mark, owner, (gsize)length) == 0;
}

static void
worker_made_drop(GPtrArray *made, const gchar *path)
{
    guint i;

    if (made == NULL || path == NULL)
        return;

    for (i = 0; i < made->len; i++) {
        if (g_strcmp0(g_ptr_array_index(made, i), path) == 0) {
            g_ptr_array_remove_index(made, i);
            return;
        }
    }
}

static void
worker_note_made(GPtrArray *made, const gchar *path)
{
    if (made != NULL && path != NULL)
        g_ptr_array_add(made, g_strdup(path));
}

/* Pool thread.  One directory: kill, then remove once it is empty. */
static void
worker_end(Job *job, GPtrArray *made)
{
    if (!job->plain)
        worker_end_scope(job->path);

    /*
     * A plain directory has no cgroup.events.  Treat it as empty so a
     * test does not wait the full second a populated cgroup waits.
     */
    if (job->plain || worker_cgroup_is_empty(job->path)) {
        job->empty = TRUE;
        if (worker_remove_tree(job->path)) {
            job->removed = TRUE;
            job->err = 0;
            worker_made_drop(made, job->path);
        } else {
            job->removed = FALSE;
            job->err = errno;
        }
    } else {
        job->empty = FALSE;
        job->err = 0;
    }
}

/*
 * Pool thread.  The bounded wait that used to run in dispose.  One
 * second per directory, slept here, never on the main context.
 */
static void
worker_flush_one(const gchar *dir, gboolean plain)
{
    gint64 deadline;

    if (dir == NULL)
        return;

    deadline = g_get_monotonic_time() + DISPOSE_WAIT_US;
    if (!plain)
        worker_end_scope(dir);

    while (!plain && !worker_cgroup_is_empty(dir) &&
           g_get_monotonic_time() < deadline)
        g_usleep(10 * 1000);

    if (!plain && !worker_cgroup_is_empty(dir)) {
        g_warning("task scope: %s still holds a process after "
                  "cgroup.kill; left in place", dir);
        return;
    }

    if (!worker_remove_tree(dir))
        g_warning("task scope: cannot remove %s: %s", dir, g_strerror(errno));
}

static void
worker_flush(Job *job, GPtrArray *made)
{
    g_autoptr(GPtrArray) extra = NULL;
    guint i;

    extra = g_ptr_array_new_with_free_func(g_free);
    if (made != NULL) {
        for (i = 0; i < made->len; i++)
            g_ptr_array_add(extra, g_strdup(g_ptr_array_index(made, i)));
        g_ptr_array_set_size(made, 0);
    }

    if (job->paths != NULL) {
        for (i = 0; i < job->paths->len; i++)
            worker_flush_one(g_ptr_array_index(job->paths, i), job->plain);
    }
    for (i = 0; i < extra->len; i++)
        worker_flush_one(g_ptr_array_index(extra, i), job->plain);
}

/* Pool thread.  mkdir the scope, or record a generation still there. */
static void
worker_enter(Job *job, GPtrArray *made)
{
    guint generation;

    if (job->base == NULL)
        job->base = worker_own_cgroup_dir();
    if (job->base == NULL) {
        job->reason = g_strdup("this process has no cgroup v2 path");
        job->code = G_IO_ERROR_NOT_SUPPORTED;
        job->mark_unavailable = TRUE;
        return;
    }

    job->collides = g_ptr_array_new_with_free_func(g_free);

    for (generation = 1; generation <= MAX_GENERATIONS; generation++) {
        g_autofree gchar *dir = NULL;
        g_autofree gchar *kill_path = NULL;

        dir = scope_dir_in(job->base, job->task_id, generation);
        if (g_mkdir(dir, 0755) == 0) {
            worker_note_made(made, dir);
            worker_mark_owner(dir, job->owner, job->plain);
            if (!job->plain) {
                kill_path = g_build_filename(dir, "cgroup.kill", NULL);
                if (!g_file_test(kill_path, G_FILE_TEST_EXISTS)) {
                    g_rmdir(dir);
                    worker_made_drop(made, dir);
                    job->reason = g_strdup_printf(
                        "%s has no cgroup.kill (Linux 5.14)", dir);
                    job->code = G_IO_ERROR_NOT_SUPPORTED;
                    job->mark_unavailable = TRUE;
                    return;
                }
            }
            job->made_path = g_steal_pointer(&dir);
            return;
        }

        if (errno != EEXIST) {
            job->reason = g_strdup_printf("cannot make %s: %s", dir,
                                          g_strerror(errno));
            job->code = G_IO_ERROR_NOT_SUPPORTED;
            job->mark_unavailable = TRUE;
            return;
        }

        /*
         * Already there, so this run did not make it.  end_collides()
         * ends it from the main thread.  It is not recorded in made:
         * a flush must not remove a directory this job did not create.
         * Another daemon's is stepped over: its task is running in it.
         */
        if (worker_is_owned(dir, job->owner))
            g_ptr_array_add(job->collides, g_strdup(dir));
    }

    job->reason = g_strdup_printf("task %s has %d scopes still ending",
                                  job->task_id, MAX_GENERATIONS);
    job->code = G_IO_ERROR_EXISTS;
}

/* Pool thread.  Makes a child and removes it, the availability probe. */
static void
worker_probe(Job *job)
{
    g_autofree gchar *child = NULL;
    g_autofree gchar *kill_path = NULL;

    if (job->plain)
        return;

    if (job->base == NULL)
        job->base = worker_own_cgroup_dir();
    if (job->base == NULL) {
        job->reason = g_strdup("this process has no cgroup v2 path");
        return;
    }

    child = g_build_filename(job->base, PROBE_TEMPLATE, NULL);
    if (g_mkdtemp_full(child, 0755) == NULL) {
        job->reason = g_strdup_printf("cannot make a cgroup in %s: %s",
                                      job->base, g_strerror(errno));
        return;
    }

    kill_path = g_build_filename(child, "cgroup.kill", NULL);
    if (!g_file_test(kill_path, G_FILE_TEST_EXISTS))
        job->reason = g_strdup_printf("a cgroup in %s has no cgroup.kill "
                                      "(Linux 5.14)", job->base);
    if (g_rmdir(child) != 0)
        g_message("task scope: cannot remove %s: %s", child,
                  g_strerror(errno));
}

/* Pool thread.  Lists scope directories.  owns() runs on the main thread. */
static void
worker_leftovers(Job *job)
{
    g_autoptr(GDir) listing = NULL;
    const gchar *name;

    if (job->base == NULL)
        job->base = worker_own_cgroup_dir();
    if (job->base == NULL)
        return;

    job->names = g_ptr_array_new_with_free_func(g_free);
    job->foreign = g_ptr_array_new_with_free_func(g_free);
    listing = g_dir_open(job->base, 0, NULL);
    while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
        g_autofree gchar *task_id = scope_name_task_id(name);
        gboolean ours;
        g_autofree gchar *dir = NULL;

        if (task_id == NULL)
            continue;

        dir = g_build_filename(job->base, name, NULL);
        if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
            continue;

        ours = worker_is_owned(dir, job->owner);
        g_ptr_array_add(ours ? job->names : job->foreign,
                        g_steal_pointer(&dir));
    }
}

static void
job_free(Job *job)
{
    g_free(job->base);
    g_free(job->owner);
    g_free(job->task_id);
    g_free(job->path);
    g_free(job->made_path);
    g_free(job->reason);
    g_clear_pointer(&job->paths, g_ptr_array_unref);
    g_clear_pointer(&job->names, g_ptr_array_unref);
    g_clear_pointer(&job->foreign, g_ptr_array_unref);
    g_clear_pointer(&job->collides, g_ptr_array_unref);
    g_free(job);
}

/*
 * Pool thread, or the caller when the pool could not be started.
 * The queue owns the job until a context applies it.  Waking the
 * caller's context during stop is harmless: that source reports not
 * ready while reply_hold is set, and does not pop.
 */
static void
defer_job(Job *job)
{
    ClawtTaskScopes *self = job->self;
    GMainContext *stop_context;

    g_mutex_lock(&self->reply_mu);
    g_queue_push_tail(&self->replies, job);
    g_mutex_unlock(&self->reply_mu);

    g_main_context_wakeup(self->context);
    stop_context = g_atomic_pointer_get(&self->stop_context);
    if (stop_context != NULL)
        g_main_context_wakeup(stop_context);
}

/*
 * The one pool thread.  g_usleep for the test delay is here, and only
 * here, plus the flush poll inside worker_flush_one().
 */
static void
scope_worker(gpointer data, gpointer user_data)
{
    Job *job = data;
    GPtrArray *made = user_data;

    if (job->delay_ms > 0)
        g_usleep((gulong)job->delay_ms * 1000UL);

    switch (job->kind) {
    case JOB_PROBE:
        worker_probe(job);
        break;
    case JOB_LEFTOVERS:
        worker_leftovers(job);
        break;
    case JOB_ENTER:
        worker_enter(job, made);
        break;
    case JOB_END:
        worker_end(job, made);
        break;
    case JOB_FLUSH:
        worker_flush(job, made);
        break;
    default:
        break;
    }

    defer_job(job);
}

static gboolean
ensure_pool(ClawtTaskScopes *self, GError **error)
{
    if (self->pool != NULL)
        return TRUE;

    self->made = g_ptr_array_new_with_free_func(g_free);
    self->pool = g_thread_pool_new(scope_worker, self->made, 1, TRUE, error);
    if (self->pool == NULL) {
        g_clear_pointer(&self->made, g_ptr_array_unref);
        return FALSE;
    }
    return TRUE;
}

static void
queue_job(ClawtTaskScopes *self, Job *job)
{
    GError *error = NULL;

    ensure_reply_source(self);
    job->self = g_object_ref(self);
    job->delay_ms = self->delay_ms;
    job->plain = self->plain;
    job->owner = g_strdup(self->owner);

    if (!ensure_pool(self, &error) ||
        !g_thread_pool_push(self->pool, job, &error)) {
        job->reason = g_strdup(error != NULL ? error->message
                                             : "scope worker is unavailable");
        job->code = G_IO_ERROR_FAILED;
        job->counted = FALSE;
        g_clear_error(&error);
        defer_job(job);
        return;
    }

    job->counted = TRUE;
    self->inflight++;
}

/* --- main context: apply ------------------------------------------- */

static gboolean
mark_unavailable(ClawtTaskScopes *self, GError **error,
                 const gchar *format, ...) G_GNUC_PRINTF(3, 4);

static gboolean
mark_unavailable(ClawtTaskScopes *self, GError **error,
                 const gchar *format, ...)
{
    va_list args;

    va_start(args, format);
    g_free(self->unavailable);
    self->unavailable = g_strdup_vprintf(format, args);
    va_end(args);

    g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                "task scopes are unavailable: %s", self->unavailable);
    return FALSE;
}

static void
ending_free_full(gpointer data)
{
    Ending *ending = data;

    if (ending->source != NULL) {
        g_source_destroy(ending->source);
        g_source_unref(ending->source);
        ending->source = NULL;
    }
    g_free(ending->path);
    g_free(ending);
}

static gboolean
ending_dispatch(GSource *source, GSourceFunc callback, gpointer data)
{
    (void)source;

    return callback(data);
}

static GSourceFuncs ending_funcs = {
    NULL, NULL, ending_dispatch, NULL, NULL, NULL
};

static gboolean
on_ending_tick(gpointer data)
{
    Ending *ending = data;
    ClawtTaskScopes *self = ending->self;
    Job *job;

    if (self->stopping || ending->busy)
        return G_SOURCE_CONTINUE;

    ending->busy = TRUE;
    g_source_set_ready_time(ending->source, -1);

    job = g_new0(Job, 1);
    job->kind = JOB_END;
    job->path = g_strdup(ending->path);
    queue_job(self, job);
    return G_SOURCE_CONTINUE;
}

static void
begin_ending(ClawtTaskScopes *self, const gchar *dir)
{
    Ending *ending;
    Job *job;

    if (self->stopping || dir == NULL)
        return;
    if (g_hash_table_contains(self->ending, dir))
        return;

    ending = g_new0(Ending, 1);
    ending->self = self;
    ending->path = g_strdup(dir);
    ending->deadline = g_get_monotonic_time() +
                       (gint64)CLAWT_TASK_SCOPE_END_SECONDS * G_USEC_PER_SEC;
    ending->busy = TRUE;
    ending->source = g_source_new(&ending_funcs, sizeof(GSource));
    g_source_set_callback(ending->source, on_ending_tick, ending, NULL);
    g_source_set_static_name(ending->source, "clawtilla task scope end");
    g_source_set_ready_time(ending->source, -1);
    g_source_attach(ending->source, self->context);
    g_hash_table_insert(self->ending, g_strdup(dir), ending);

    job = g_new0(Job, 1);
    job->kind = JOB_END;
    job->path = g_strdup(dir);
    queue_job(self, job);
}

static void
finish_pending(ClawtTaskScopes *self, const gchar *task_id,
               const gchar *dir, const GError *error)
{
    Pending *pending;
    gchar *key = NULL;
    guint i;

    if (task_id == NULL)
        return;
    if (!g_hash_table_steal_extended(self->pending, task_id,
                                     (gpointer *)&key,
                                     (gpointer *)&pending))
        return;

    g_free(key);
    for (i = 0; i < pending->waiters->len; i++) {
        EnterWait *wait = g_ptr_array_index(pending->waiters, i);

        if (wait->func != NULL)
            wait->func(self, pending->task_id, dir, error, wait->user_data);
        if (wait->notify != NULL)
            wait->notify(wait->user_data);
        g_free(wait);
    }
    g_ptr_array_free(pending->waiters, TRUE);
    g_free(pending->task_id);
    g_free(pending);
}

static void
fail_all_pending(ClawtTaskScopes *self, gint code, const gchar *message)
{
    GHashTableIter iter;
    gpointer key;
    g_autoptr(GPtrArray) ids = NULL;
    guint i;

    ids = g_ptr_array_new_with_free_func(g_free);
    g_hash_table_iter_init(&iter, self->pending);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(ids, g_strdup(key));

    for (i = 0; i < ids->len; i++) {
        g_autoptr(GError) error = NULL;

        g_set_error(&error, G_IO_ERROR, code, "%s",
                    message != NULL ? message : "task scopes failed");
        finish_pending(self, g_ptr_array_index(ids, i), NULL, error);
    }
}

static void
queue_enter(ClawtTaskScopes *self, Pending *pending)
{
    Job *job;

    if (pending->queued || self->stopping)
        return;

    pending->queued = TRUE;
    job = g_new0(Job, 1);
    job->kind = JOB_ENTER;
    job->task_id = g_strdup(pending->task_id);
    job->base = g_strdup(self->base);
    queue_job(self, job);
}

static void
start_unqueued(ClawtTaskScopes *self)
{
    GHashTableIter iter;
    gpointer value;

    if (self->stopping)
        return;

    g_hash_table_iter_init(&iter, self->pending);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Pending *pending = value;

        if (!pending->queued)
            queue_enter(self, pending);
    }
}

static void
end_collides(ClawtTaskScopes *self, Job *job)
{
    guint i;

    if (job->collides == NULL || self->stopping)
        return;

    for (i = 0; i < job->collides->len; i++) {
        const gchar *path = g_ptr_array_index(job->collides, i);

        if (g_hash_table_contains(self->ending, path))
            continue;

        g_message("task scope: %s was left by an earlier run; ending "
                  "what is in it", path);
        begin_ending(self, path);
    }
}

static void
apply_probe(ClawtTaskScopes *self, Job *job)
{
    self->probing = FALSE;

    if (self->stopping) {
        fail_all_pending(self, G_IO_ERROR_CANCELLED,
                         "task scopes are stopping");
        return;
    }

    if (self->plain) {
        start_unqueued(self);
        return;
    }

    if (job->reason != NULL) {
        mark_unavailable(self, NULL, "%s", job->reason);
        g_message("task scope: unavailable, so what a task starts "
                  "outlives it: %s", job->reason);
        fail_all_pending(self, G_IO_ERROR_NOT_SUPPORTED, job->reason);
        return;
    }

    if (self->base == NULL && job->base != NULL)
        self->base = g_strdup(job->base);
    start_unqueued(self);
}

static void
apply_leftovers(ClawtTaskScopes *self, Job *job)
{
    guint i;

    if (self->stopping || self->owns == NULL || job->names == NULL) {
        self->owns = NULL;
        self->owns_data = NULL;
        return;
    }

    for (i = 0; i < job->names->len; i++) {
        const gchar *dir = g_ptr_array_index(job->names, i);
        g_autofree gchar *name = g_path_get_basename(dir);
        g_autofree gchar *task_id = scope_name_task_id(name);

        if (task_id == NULL || !self->owns(task_id, self->owns_data))
            continue;
        if (g_hash_table_contains(self->scopes, task_id))
            continue;
        if (g_hash_table_contains(self->pending, task_id))
            continue;
        if (g_hash_table_contains(self->ending, dir))
            continue;

        g_message("task scope: %s was left by an earlier run; ending "
                  "what is in it", dir);
        begin_ending(self, dir);
    }

    /* Said, because one nobody ends runs until somebody finds it. */
    for (i = 0; i < job->foreign->len; i++) {
        const gchar *dir = g_ptr_array_index(job->foreign, i);
        g_autofree gchar *name = g_path_get_basename(dir);
        g_autofree gchar *task_id = scope_name_task_id(name);

        if (task_id != NULL && self->owns(task_id, self->owns_data))
            g_message("task scope: %s is for a task this daemon knows but "
                      "was made by another one, or by a version before "
                      "0.110.8; leaving it alone", dir);
    }

    self->owns = NULL;
    self->owns_data = NULL;
}

static void
apply_enter(ClawtTaskScopes *self, Job *job)
{
    Pending *pending;
    gboolean end_requested = FALSE;
    g_autoptr(GError) error = NULL;

    if (self->base == NULL && job->base != NULL && job->reason == NULL)
        self->base = g_strdup(job->base);

    pending = g_hash_table_lookup(self->pending, job->task_id);
    if (pending != NULL)
        end_requested = pending->end_requested;

    if (!self->stopping)
        end_collides(self, job);

    if (job->reason != NULL) {
        gboolean host_was_open;
        gint code;

        /*
         * NOT_SUPPORTED is the probe's code.  An enter that fails after
         * the host looked usable uses FAILED, so a delivery that waited
         * on the probe can warn without also warning when the probe
         * itself refused the host.  clawt_task_scopes_enter() still
         * reports NOT_SUPPORTED once the scopes are marked unavailable.
         */
        host_was_open = self->unavailable == NULL && !self->stopping;
        code = job->code != 0 ? job->code : G_IO_ERROR_FAILED;
        if (host_was_open && job->mark_unavailable)
            code = G_IO_ERROR_FAILED;
        if (job->mark_unavailable && !self->plain)
            mark_unavailable(self, NULL, "%s", job->reason);
        g_set_error(&error, G_IO_ERROR, code, "%s", job->reason);
        finish_pending(self, job->task_id, NULL, error);
        return;
    }

    if (self->stopping || end_requested) {
        if (end_requested && !self->stopping && job->made_path != NULL)
            begin_ending(self, job->made_path);
        g_set_error(&error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                    "task scope %s was ended before its directory was "
                    "published", job->task_id);
        finish_pending(self, job->task_id, NULL, error);
        return;
    }

    if (job->made_path == NULL) {
        g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                    "task %s scope was not made", job->task_id);
        finish_pending(self, job->task_id, NULL, error);
        return;
    }

    g_hash_table_insert(self->scopes, g_strdup(job->task_id),
                        g_strdup(job->made_path));
    finish_pending(self, job->task_id, job->made_path, NULL);
}

static void
apply_end(ClawtTaskScopes *self, Job *job)
{
    Ending *ending;

    if (self->stopping)
        return;

    ending = g_hash_table_lookup(self->ending, job->path);
    if (ending == NULL)
        return;

    if (job->empty && (job->removed || job->err == ENOENT)) {
        g_hash_table_remove(self->ending, job->path);
        return;
    }

    if (job->empty && job->err != EBUSY) {
        g_warning("task scope: cannot remove %s: %s", job->path,
                  g_strerror(job->err));
        g_hash_table_remove(self->ending, job->path);
        return;
    }

    if (!ending->warned && g_get_monotonic_time() >= ending->deadline) {
        g_warning("task scope: %s still holds a process %d s after "
                  "cgroup.kill; ending it again every %d ms",
                  ending->path, CLAWT_TASK_SCOPE_END_SECONDS, END_RETRY_MS);
        ending->warned = TRUE;
    }

    ending->busy = FALSE;
    g_source_set_ready_time(ending->source,
        g_get_monotonic_time() +
        (ending->warned ? END_RETRY_MS : END_POLL_MS) * (gint64)1000);
}

static void
apply_job(Job *job)
{
    ClawtTaskScopes *self = job->self;

    if (job->counted && self->inflight > 0)
        self->inflight--;

    switch (job->kind) {
    case JOB_PROBE:
        apply_probe(self, job);
        break;
    case JOB_LEFTOVERS:
        apply_leftovers(self, job);
        break;
    case JOB_ENTER:
        apply_enter(self, job);
        break;
    case JOB_END:
        apply_end(self, job);
        break;
    case JOB_FLUSH:
        self->stop_done = TRUE;
        break;
    default:
        break;
    }
}

typedef struct {
    GSource          parent;
    ClawtTaskScopes *self;
    gboolean         stop_side;
} ReplySource;

static gboolean
reply_is_ready(ReplySource *reply)
{
    gboolean ready;

    /*
     * Stop iterates its own context.  The caller's source stays
     * attached and must not pop the same queue.
     */
    if (!reply->stop_side &&
        g_atomic_int_get(&reply->self->reply_hold))
        return FALSE;

    g_mutex_lock(&reply->self->reply_mu);
    ready = !g_queue_is_empty(&reply->self->replies);
    g_mutex_unlock(&reply->self->reply_mu);
    return ready;
}

static gboolean
reply_prepare(GSource *source, gint *timeout)
{
    *timeout = -1;
    return reply_is_ready((ReplySource *)source);
}

static gboolean
reply_check(GSource *source)
{
    return reply_is_ready((ReplySource *)source);
}

/*
 * One job per dispatch, so a timeout on the caller's context still
 * runs between completions.  The last unref may finalize this object
 * from inside the dispatch; do not touch the source after the unref.
 */
static gboolean
reply_dispatch(GSource *source, GSourceFunc callback, gpointer user_data)
{
    ReplySource *reply = (ReplySource *)source;
    Job *job;

    (void)callback;
    (void)user_data;

    if (!reply->stop_side &&
        g_atomic_int_get(&reply->self->reply_hold))
        return G_SOURCE_CONTINUE;

    g_mutex_lock(&reply->self->reply_mu);
    job = g_queue_pop_head(&reply->self->replies);
    g_mutex_unlock(&reply->self->reply_mu);
    if (job == NULL)
        return G_SOURCE_CONTINUE;

    apply_job(job);
    g_object_unref(job->self);
    job_free(job);
    return G_SOURCE_CONTINUE;
}

static GSourceFuncs reply_funcs = {
    reply_prepare, reply_check, reply_dispatch, NULL, NULL, NULL
};

static GSource *
attach_reply_source(ClawtTaskScopes *self, GMainContext *context,
                    gboolean stop_side, const gchar *name)
{
    GSource *source;

    source = g_source_new(&reply_funcs, sizeof(ReplySource));
    ((ReplySource *)source)->self = self;
    ((ReplySource *)source)->stop_side = stop_side;
    /*
     * Higher than the stop budget timer, so a reply that is already
     * queued is applied in the iteration where the bound also expires.
     * The caller's source stays at the default priority and interleaves
     * with that context's timeouts.
     */
    g_source_set_priority(source, stop_side ? G_PRIORITY_HIGH
                                            : G_PRIORITY_DEFAULT);
    g_source_set_static_name(source, name);
    g_source_attach(source, context);
    return source;
}

static void
ensure_reply_source(ClawtTaskScopes *self)
{
    if (self->reply_source != NULL)
        return;

    self->reply_source = attach_reply_source(self, self->context, FALSE,
                                             "clawtilla task scope reply");
}

static void
ensure_stop_context(ClawtTaskScopes *self)
{
    GMainContext *context;

    if (g_atomic_pointer_get(&self->stop_context) != NULL)
        return;

    context = g_main_context_new();
    self->stop_source = attach_reply_source(self, context, TRUE,
                                            "clawtilla task scope stop reply");
    /*
     * Publish after the source is attached.  A job that finished
     * earlier is already on the queue.  The flush job is queued
     * after this returns, and its completion wakes this context.
     */
    g_atomic_pointer_set(&self->stop_context, context);
}

typedef struct {
    ClawtTaskScopes *self;
    gchar           *task_id;
    gchar           *dir;
    GError          *error;
    EnterWait       *wait;
} Early;

static gboolean
fire_early(gpointer data)
{
    Early *early = data;

    if (early->wait->func != NULL)
        early->wait->func(early->self, early->task_id, early->dir,
                          early->error, early->wait->user_data);
    if (early->wait->notify != NULL)
        early->wait->notify(early->wait->user_data);
    g_free(early->wait);
    g_clear_error(&early->error);
    g_free(early->task_id);
    g_free(early->dir);
    g_object_unref(early->self);
    g_free(early);
    return G_SOURCE_REMOVE;
}

/*
 * Always a 0 ms source, never g_main_context_invoke().  Invoke runs
 * inline on the context's thread and would call back before the
 * router had put the leased delivery back.
 */
static void
defer_early(ClawtTaskScopes *self, const gchar *task_id, const gchar *dir,
            gint code, const gchar *message, EnterWait *wait)
{
    Early *early;
    GSource *source;

    early = g_new0(Early, 1);
    early->self = g_object_ref(self);
    early->task_id = g_strdup(task_id);
    early->dir = g_strdup(dir);
    early->wait = wait;
    if (code != 0)
        g_set_error(&early->error, G_IO_ERROR, code, "%s",
                    message != NULL ? message : "task scope failed");

    source = g_timeout_source_new(0);
    g_source_set_callback(source, fire_early, early, NULL);
    g_source_set_name(source, "clawtilla task scope enter");
    g_source_attach(source, self->context);
    g_source_unref(source);
}

static gboolean
stop_timed_out(gpointer data)
{
    gboolean *flag = data;

    *flag = TRUE;
    return G_SOURCE_REMOVE;
}

static void
await_stop(ClawtTaskScopes *self, guint budget_ms)
{
    GSource *timer;
    gboolean timed_out = FALSE;
    GMainContext *stop_context;

    if (self->stop_done)
        return;

    ensure_reply_source(self);
    ensure_stop_context(self);
    stop_context = g_atomic_pointer_get(&self->stop_context);

    timer = g_timeout_source_new(budget_ms);
    g_source_set_callback(timer, stop_timed_out, &timed_out, NULL);
    g_source_attach(timer, stop_context);

    /*
     * Iterate only the stop context.  The caller's context keeps every
     * other source queued: a broker completion dispatched from here
     * aborts daemon stop (VENTURE #308).  The bound is slept on the
     * worker, inside the flush job.  This loop only applies that job
     * and anything already on the reply queue.
     */
    g_atomic_int_set(&self->reply_hold, TRUE);
    g_main_context_push_thread_default(stop_context);
    while (!self->stop_done && !timed_out)
        g_main_context_iteration(stop_context, TRUE);
    g_main_context_pop_thread_default(stop_context);
    g_atomic_int_set(&self->reply_hold, FALSE);

    g_source_destroy(timer);
    g_source_unref(timer);
}

static GPtrArray *
snapshot_dirs(ClawtTaskScopes *self)
{
    GPtrArray *dirs;
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    dirs = g_ptr_array_new_with_free_func(g_free);
    if (self->scopes != NULL) {
        g_hash_table_iter_init(&iter, self->scopes);
        while (g_hash_table_iter_next(&iter, NULL, &value))
            g_ptr_array_add(dirs, g_strdup(value));
    }
    if (self->ending != NULL) {
        g_hash_table_iter_init(&iter, self->ending);
        while (g_hash_table_iter_next(&iter, &key, NULL))
            g_ptr_array_add(dirs, g_strdup(key));
    }
    return dirs;
}

static void
clawt_task_scopes_dispose(GObject *object)
{
    ClawtTaskScopes *self = CLAWT_TASK_SCOPES(object);

    /*
     * No g_usleep and no cgroup I/O.  Directories still live are
     * clawt_task_scopes_stop()'s to remove.  A last in-flight job holds
     * a reference, so this runs on the main context only after that
     * job's completion has applied and dropped the reference.
     */
    fail_all_pending(self, G_IO_ERROR_CANCELLED, "task scopes were dropped");
    if (self->scopes != NULL)
        g_hash_table_remove_all(self->scopes);
    if (self->ending != NULL)
        g_hash_table_remove_all(self->ending);

    G_OBJECT_CLASS(clawt_task_scopes_parent_class)->dispose(object);
}

static void
clawt_task_scopes_finalize(GObject *object)
{
    ClawtTaskScopes *self = CLAWT_TASK_SCOPES(object);

    /*
     * Jobs hold a reference until their completion, which is this
     * thread, so the pool is idle here and the join does not wait on
     * a thread blocked in the filesystem.
     */
    if (self->pool != NULL)
        g_thread_pool_free(self->pool, FALSE, TRUE);
    self->pool = NULL;
    /*
     * The pool is idle, so nothing else pushes.  A job still queued
     * would hold a reference and this finalize would not be running.
     * Free any leftover record without unreffing self.
     */
    g_mutex_lock(&self->reply_mu);
    while (!g_queue_is_empty(&self->replies))
        job_free(g_queue_pop_head(&self->replies));
    g_mutex_unlock(&self->reply_mu);
    if (self->reply_source != NULL) {
        g_source_destroy(self->reply_source);
        g_source_unref(self->reply_source);
        self->reply_source = NULL;
    }
    if (self->stop_source != NULL) {
        g_source_destroy(self->stop_source);
        g_source_unref(self->stop_source);
        self->stop_source = NULL;
    }
    g_clear_pointer(&self->stop_context, g_main_context_unref);
    g_mutex_clear(&self->reply_mu);
    g_clear_pointer(&self->made, g_ptr_array_unref);
    g_clear_pointer(&self->scopes, g_hash_table_unref);
    g_clear_pointer(&self->ending, g_hash_table_unref);
    g_clear_pointer(&self->pending, g_hash_table_unref);
    g_clear_pointer(&self->context, g_main_context_unref);
    g_free(self->base);
    g_free(self->owner);
    g_free(self->unavailable);

    G_OBJECT_CLASS(clawt_task_scopes_parent_class)->finalize(object);
}

static void
clawt_task_scopes_class_init(ClawtTaskScopesClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_task_scopes_dispose;
    object_class->finalize = clawt_task_scopes_finalize;
}

static void
pending_free(gpointer data)
{
    Pending *pending = data;
    guint i;

    if (pending->waiters != NULL) {
        for (i = 0; i < pending->waiters->len; i++) {
            EnterWait *wait = g_ptr_array_index(pending->waiters, i);

            if (wait->notify != NULL)
                wait->notify(wait->user_data);
            g_free(wait);
        }
        g_ptr_array_free(pending->waiters, TRUE);
    }
    g_free(pending->task_id);
    g_free(pending);
}

static void
clawt_task_scopes_init(ClawtTaskScopes *self)
{
    g_mutex_init(&self->reply_mu);
    g_queue_init(&self->replies);
    self->scopes = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, g_free);
    self->ending = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, ending_free_full);
    self->pending = g_hash_table_new_full(g_str_hash, g_str_equal,
                                          g_free, pending_free);
}

ClawtTaskScopes *
clawt_task_scopes_new(GMainContext *context)
{
    ClawtTaskScopes *self = g_object_new(CLAWT_TYPE_TASK_SCOPES, NULL);

    if (context != NULL)
        self->context = g_main_context_ref(context);
    ensure_reply_source(self);
    return self;
}

void
clawt_task_scopes_set_owner(ClawtTaskScopes *self, const gchar *owner)
{
    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));
    g_return_if_fail(owner == NULL || strlen(owner) < OWNER_MAX);

    g_free(self->owner);
    self->owner = g_strdup(owner);
}

void
clawt_task_scopes_probe(ClawtTaskScopes *self, const gchar *base)
{
    Job *job;

    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));
    g_return_if_fail(!self->probing);

    if (self->stopping)
        return;

    self->probing = TRUE;
    job = g_new0(Job, 1);
    job->kind = JOB_PROBE;
    job->base = g_strdup(base);
    queue_job(self, job);
}

gboolean
clawt_task_scopes_get_probing(ClawtTaskScopes *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_SCOPES(self), FALSE);

    return self->probing;
}

const gchar *
clawt_task_scopes_enter(ClawtTaskScopes *self, const gchar *task_id,
                        GError **error)
{
    const gchar *known;

    g_return_val_if_fail(CLAWT_IS_TASK_SCOPES(self), NULL);
    g_return_val_if_fail(error == NULL || *error == NULL, NULL);

    if (!task_id_is_plain(task_id)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a task id", task_id != NULL ? task_id : "");
        return NULL;
    }

    known = g_hash_table_lookup(self->scopes, task_id);
    if (known != NULL)
        return known;

    if (self->stopping) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                    "task scopes are stopping");
        return NULL;
    }

    if (self->probing) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_PENDING,
                    "task scopes are not yet known to be available");
        return NULL;
    }

    if (self->unavailable != NULL) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                    "task scopes are unavailable: %s", self->unavailable);
        return NULL;
    }

    g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                "task %s has no scope yet", task_id);
    return NULL;
}

void
clawt_task_scopes_enter_async(ClawtTaskScopes *self, const gchar *task_id,
                              ClawtTaskScopesEnterFunc func,
                              gpointer user_data, GDestroyNotify notify)
{
    EnterWait *wait;
    Pending *pending;
    const gchar *known;

    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));

    wait = g_new0(EnterWait, 1);
    wait->func = func;
    wait->user_data = user_data;
    wait->notify = notify;

    if (!task_id_is_plain(task_id)) {
        defer_early(self, task_id, NULL, G_IO_ERROR_INVALID_ARGUMENT,
                    "not a task id", wait);
        return;
    }

    if (self->stopping) {
        defer_early(self, task_id, NULL, G_IO_ERROR_CANCELLED,
                    "task scopes are stopping", wait);
        return;
    }

    known = g_hash_table_lookup(self->scopes, task_id);
    if (known != NULL) {
        defer_early(self, task_id, known, 0, NULL, wait);
        return;
    }

    if (self->unavailable != NULL && !self->probing) {
        defer_early(self, task_id, NULL, G_IO_ERROR_NOT_SUPPORTED,
                    self->unavailable, wait);
        return;
    }

    pending = g_hash_table_lookup(self->pending, task_id);
    if (pending == NULL) {
        pending = g_new0(Pending, 1);
        pending->task_id = g_strdup(task_id);
        pending->waiters = g_ptr_array_new();
        g_hash_table_insert(self->pending, g_strdup(task_id), pending);
    }
    g_ptr_array_add(pending->waiters, wait);

    if (!self->probing)
        queue_enter(self, pending);
}

gboolean
clawt_task_scopes_get_available(ClawtTaskScopes *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_SCOPES(self), FALSE);

    return !self->stopping && !self->probing && self->unavailable == NULL;
}

GPtrArray *
clawt_task_scopes_dup_ids(ClawtTaskScopes *self)
{
    GPtrArray *ids;
    GHashTableIter iter;
    gpointer key;

    g_return_val_if_fail(CLAWT_IS_TASK_SCOPES(self), NULL);

    ids = g_ptr_array_new_with_free_func(g_free);
    g_hash_table_iter_init(&iter, self->scopes);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(ids, g_strdup(key));
    return ids;
}

void
clawt_task_scopes_end(ClawtTaskScopes *self, const gchar *task_id)
{
    gchar *key = NULL;
    gchar *dir = NULL;
    Pending *pending;

    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));

    if (self->stopping || task_id == NULL)
        return;

    if (g_hash_table_steal_extended(self->scopes, task_id,
                                    (gpointer *)&key, (gpointer *)&dir)) {
        begin_ending(self, dir);
        g_free(key);
        g_free(dir);
        return;
    }

    pending = g_hash_table_lookup(self->pending, task_id);
    if (pending != NULL)
        pending->end_requested = TRUE;
}

void
clawt_task_scopes_end_leftovers(ClawtTaskScopes *self,
                                ClawtTaskScopesOwnsFunc owns,
                                gpointer user_data)
{
    Job *job;

    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));
    g_return_if_fail(owns != NULL);

    if (self->stopping)
        return;

    self->owns = owns;
    self->owns_data = user_data;
    job = g_new0(Job, 1);
    job->kind = JOB_LEFTOVERS;
    job->base = g_strdup(self->base);
    queue_job(self, job);
}

void
clawt_task_scopes_stop(ClawtTaskScopes *self)
{
    g_autoptr(GPtrArray) dirs = NULL;
    Job *job;
    guint budget_ms;
    guint n_dirs = 0;

    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));

    if (self->stop_done)
        return;

    if (self->stopping) {
        await_stop(self, 2000);
        return;
    }

    self->stopping = TRUE;
    dirs = snapshot_dirs(self);
    n_dirs = dirs->len;
    fail_all_pending(self, G_IO_ERROR_CANCELLED, "task scopes are stopping");
    if (self->scopes != NULL)
        g_hash_table_remove_all(self->scopes);
    if (self->ending != NULL)
        g_hash_table_remove_all(self->ending);

    /*
     * The flush job can finish as soon as it is queued.  The worker
     * has to be able to see the stop context before that, or the
     * reply wakes only the caller's context.
     */
    ensure_reply_source(self);
    ensure_stop_context(self);

    job = g_new0(Job, 1);
    job->kind = JOB_FLUSH;
    job->paths = g_steal_pointer(&dirs);
    queue_job(self, job);

    budget_ms = 2000 + n_dirs * 1000 + self->delay_ms;
    await_stop(self, budget_ms);
}

void
clawt_task_scopes_set_delay_for_testing(ClawtTaskScopes *self, guint delay_ms)
{
    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));

    self->delay_ms = delay_ms;
}

void
clawt_task_scopes_set_plain_for_testing(ClawtTaskScopes *self,
                                        const gchar *base)
{
    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));
    g_return_if_fail(base != NULL);

    g_free(self->base);
    self->base = g_strdup(base);
    g_clear_pointer(&self->unavailable, g_free);
    self->plain = TRUE;
    self->probing = FALSE;
    start_unqueued(self);
}

guint
clawt_task_scopes_get_pending_for_testing(ClawtTaskScopes *self)
{
    GHashTableIter iter;
    gpointer value;
    guint waiting = 0;

    g_return_val_if_fail(CLAWT_IS_TASK_SCOPES(self), 0);

    g_hash_table_iter_init(&iter, self->pending);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Pending *pending = value;

        if (!pending->queued)
            waiting++;
    }
    return self->inflight + waiting;
}
