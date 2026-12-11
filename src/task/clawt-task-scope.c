/*
 * clawt-task-scope.c - A cgroup per task, ended with the task
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "task/clawt-task-scope.h"

#include <errno.h>
#include <fcntl.h>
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

typedef struct {
    ClawtTaskScopes *self;
    gchar           *path;
    GSource         *source;
    gint64           deadline;
    gboolean         warned;
} Ending;

struct _ClawtTaskScopes {
    GObject       parent_instance;

    GMainContext *context;
    gchar        *base;
    gchar        *unavailable;
    gboolean      probing;
    GHashTable   *scopes;
    GHashTable   *ending;
};

G_DEFINE_FINAL_TYPE(ClawtTaskScopes, clawt_task_scopes, G_TYPE_OBJECT)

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
own_cgroup_dir(void)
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

static gboolean
write_one(const gchar *dir, const gchar *file, const gchar *text)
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

static gboolean
cgroup_is_empty(const gchar *dir)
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

static gboolean
remove_tree(const gchar *dir)
{
    g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
    const gchar *name;

    while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
        g_autofree gchar *child = g_build_filename(dir, name, NULL);

        if (g_file_test(child, G_FILE_TEST_IS_DIR) &&
            !g_file_test(child, G_FILE_TEST_IS_SYMLINK) &&
            !remove_tree(child))
            return FALSE;
    }
    return g_rmdir(dir) == 0 || errno == ENOENT;
}

static gboolean
end_scope(const gchar *dir)
{
    if (setxattr(dir, LC_TASK_CGROUP_ENDED_XATTR, "1", 1, 0) != 0 &&
        errno != ENOENT)
        g_warning("task scope: cannot mark %s ended: %s", dir,
                  g_strerror(errno));

    return write_one(dir, "cgroup.kill", "1");
}

static void
end_now(GPtrArray *dirs, gint64 wait_us)
{
    gint64 deadline = g_get_monotonic_time() + wait_us;
    guint i;

    for (i = 0; i < dirs->len; i++)
        end_scope(g_ptr_array_index(dirs, i));

    for (i = 0; i < dirs->len; i++) {
        const gchar *dir = g_ptr_array_index(dirs, i);

        while (!cgroup_is_empty(dir) && g_get_monotonic_time() < deadline)
            g_usleep(10 * 1000);

        if (!cgroup_is_empty(dir))
            g_warning("task scope: %s still holds a process after "
                      "cgroup.kill; left in place", dir);
        else if (!remove_tree(dir))
            g_warning("task scope: cannot remove %s: %s", dir,
                      g_strerror(errno));
    }
}

static gboolean
on_ending_tick(gpointer data)
{
    Ending *ending = data;
    ClawtTaskScopes *self = ending->self;
    gint64 now = g_get_monotonic_time();

    if (cgroup_is_empty(ending->path)) {
        if (remove_tree(ending->path)) {
            g_hash_table_remove(self->ending, ending->path);
            return G_SOURCE_REMOVE;
        }
        if (errno != EBUSY) {
            g_warning("task scope: cannot remove %s: %s", ending->path,
                      g_strerror(errno));
            g_hash_table_remove(self->ending, ending->path);
            return G_SOURCE_REMOVE;
        }
    }

    if (!write_one(ending->path, "cgroup.kill", "1") && errno != ENOENT)
        g_warning("task scope: cannot end %s: %s", ending->path,
                  g_strerror(errno));

    if (now >= ending->deadline && !ending->warned) {
        g_warning("task scope: %s still holds a process %d s after "
                  "cgroup.kill; ending it again every %d ms", ending->path,
                  CLAWT_TASK_SCOPE_END_SECONDS, END_RETRY_MS);
        ending->warned = TRUE;
    }

    g_source_set_ready_time(ending->source,
        now + (ending->warned ? END_RETRY_MS : END_POLL_MS) * 1000);
    return G_SOURCE_CONTINUE;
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

static void
ending_free(gpointer data)
{
    Ending *ending = data;

    g_free(ending->path);
    g_free(ending);
}

static void
source_destroy_unref(gpointer data)
{
    GSource *source = data;

    g_source_destroy(source);
    g_source_unref(source);
}

static void
begin_ending(ClawtTaskScopes *self, const gchar *dir)
{
    Ending *ending;

    if (g_hash_table_contains(self->ending, dir))
        return;

    if (!end_scope(dir) && errno != ENOENT)
        g_warning("task scope: cannot end %s: %s", dir, g_strerror(errno));

    ending = g_new0(Ending, 1);
    ending->self = self;
    ending->path = g_strdup(dir);
    ending->deadline = g_get_monotonic_time() +
                       CLAWT_TASK_SCOPE_END_SECONDS * G_USEC_PER_SEC;

    ending->source = g_source_new(&ending_funcs, sizeof(GSource));
    g_source_set_callback(ending->source, on_ending_tick, ending,
                          ending_free);
    g_source_set_static_name(ending->source, "clawtilla task scope end");
    g_source_set_ready_time(ending->source,
        g_get_monotonic_time() + END_POLL_MS * 1000);
    g_source_attach(ending->source, self->context);
    g_hash_table_replace(self->ending, g_strdup(dir), ending->source);
}

static gboolean
mark_unavailable(ClawtTaskScopes  *self,
                 GError          **error,
                 const gchar      *format,
                 ...) G_GNUC_PRINTF(3, 4);

static gboolean
mark_unavailable(ClawtTaskScopes  *self,
                 GError          **error,
                 const gchar      *format,
                 ...)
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

static gboolean
resolve_base(ClawtTaskScopes *self, GError **error)
{
    if (self->base != NULL)
        return TRUE;

    self->base = own_cgroup_dir();
    if (self->base == NULL)
        return mark_unavailable(self, error,
                                "this process has no cgroup v2 path");
    return TRUE;
}

/* What the probe thread found: the directory scopes go in, or why not. */
typedef struct {
    gchar *base;
    gchar *reason;
} Probe;

static void
probe_free(gpointer data)
{
    Probe *probe = data;

    g_free(probe->base);
    g_free(probe->reason);
    g_free(probe);
}

static void
weak_ref_free(gpointer data)
{
    GWeakRef *ref = data;

    g_weak_ref_clear(ref);
    g_free(ref);
}

/*
 * Runs on a worker thread, so it touches nothing of the object's.  It
 * makes a child cgroup the way a task's would be made and removes it
 * again, which answers a read-only mount, a missing permission (for
 * root too) and a kernel without cgroup.kill alike.  The base's own
 * cgroup.kill is not looked at: the root cgroup has none.
 */
static void
probe_thread(GTask        *task,
             gpointer      source_object,
             gpointer      task_data,
             GCancellable *cancellable)
{
    const gchar *wanted = task_data;
    Probe *probe = g_new0(Probe, 1);
    g_autofree gchar *child = NULL;
    g_autofree gchar *kill_path = NULL;

    (void)source_object;
    (void)cancellable;

    probe->base = wanted != NULL ? g_strdup(wanted) : own_cgroup_dir();
    if (probe->base == NULL) {
        probe->reason = g_strdup("this process has no cgroup v2 path");
        g_task_return_pointer(task, probe, probe_free);
        return;
    }

    child = g_build_filename(probe->base, PROBE_TEMPLATE, NULL);
    if (g_mkdtemp_full(child, 0755) == NULL) {
        probe->reason = g_strdup_printf("cannot make a cgroup in %s: %s",
                                        probe->base, g_strerror(errno));
        g_task_return_pointer(task, probe, probe_free);
        return;
    }

    kill_path = g_build_filename(child, "cgroup.kill", NULL);
    if (!g_file_test(kill_path, G_FILE_TEST_EXISTS))
        probe->reason = g_strdup_printf("a cgroup in %s has no cgroup.kill "
                                        "(Linux 5.14)", probe->base);
    if (g_rmdir(child) != 0)
        g_message("task scope: cannot remove %s: %s", child,
                  g_strerror(errno));

    g_task_return_pointer(task, probe, probe_free);
}

/* Back on the object's context with what probe_thread() found. */
static void
on_probed(GObject *source_object, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(ClawtTaskScopes) self = g_weak_ref_get(user_data);
    Probe *probe;

    (void)source_object;

    probe = g_task_propagate_pointer(G_TASK(result), NULL);
    weak_ref_free(user_data);

    if (self != NULL && probe != NULL) {
        self->probing = FALSE;
        if (probe->reason != NULL) {
            mark_unavailable(self, NULL, "%s", probe->reason);
            g_message("task scope: unavailable, so what a task starts "
                      "outlives it: %s", probe->reason);
        } else if (self->base == NULL) {
            self->base = g_steal_pointer(&probe->base);
        }
    }
    g_clear_pointer(&probe, probe_free);
}

static void
clawt_task_scopes_dispose(GObject *object)
{
    ClawtTaskScopes *self = CLAWT_TASK_SCOPES(object);
    g_autoptr(GPtrArray) dirs = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer value;

    if (self->scopes != NULL) {
        g_hash_table_iter_init(&iter, self->scopes);
        while (g_hash_table_iter_next(&iter, NULL, &value))
            g_ptr_array_add(dirs, g_strdup(value));
        g_hash_table_remove_all(self->scopes);
    }
    if (self->ending != NULL) {
        g_hash_table_iter_init(&iter, self->ending);
        while (g_hash_table_iter_next(&iter, &value, NULL))
            g_ptr_array_add(dirs, g_strdup(value));
        g_hash_table_remove_all(self->ending);
    }
    end_now(dirs, DISPOSE_WAIT_US);

    G_OBJECT_CLASS(clawt_task_scopes_parent_class)->dispose(object);
}

static void
clawt_task_scopes_finalize(GObject *object)
{
    ClawtTaskScopes *self = CLAWT_TASK_SCOPES(object);

    g_clear_pointer(&self->scopes, g_hash_table_unref);
    g_clear_pointer(&self->ending, g_hash_table_unref);
    g_clear_pointer(&self->context, g_main_context_unref);
    g_free(self->base);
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
clawt_task_scopes_init(ClawtTaskScopes *self)
{
    self->scopes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                         g_free);
    self->ending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                         source_destroy_unref);
}

ClawtTaskScopes *
clawt_task_scopes_new(GMainContext *context)
{
    ClawtTaskScopes *self = g_object_new(CLAWT_TYPE_TASK_SCOPES, NULL);

    if (context != NULL)
        self->context = g_main_context_ref(context);
    return self;
}

void
clawt_task_scopes_probe(ClawtTaskScopes *self, const gchar *base)
{
    g_autoptr(GTask) task = NULL;
    GWeakRef *ref;

    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));
    g_return_if_fail(!self->probing);

    self->probing = TRUE;

    /*
     * A weak ref rather than the task's source object: a daemon that
     * stops before the answer arrives must still dispose its scopes.
     */
    ref = g_new0(GWeakRef, 1);
    g_weak_ref_init(ref, self);

    /* The callback runs on whatever context is the default right here. */
    g_main_context_push_thread_default(self->context);
    task = g_task_new(NULL, NULL, on_probed, ref);
    g_main_context_pop_thread_default(self->context);

    g_task_set_task_data(task, g_strdup(base), g_free);
    g_task_run_in_thread(task, probe_thread);
}

gboolean
clawt_task_scopes_get_probing(ClawtTaskScopes *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_SCOPES(self), FALSE);

    return self->probing;
}

static gchar *
scope_dir(ClawtTaskScopes *self, const gchar *task_id, guint generation)
{
    g_autofree gchar *name = NULL;

    if (generation == 1)
        name = g_strconcat(SCOPE_PREFIX, task_id, NULL);
    else
        name = g_strdup_printf(SCOPE_PREFIX "%s.%u", task_id, generation);
    return g_build_filename(self->base, name, NULL);
}

static gchar *
scope_task_id(const gchar *name)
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

const gchar *
clawt_task_scopes_enter(ClawtTaskScopes  *self,
                        const gchar      *task_id,
                        GError          **error)
{
    g_autofree gchar *dir = NULL;
    g_autofree gchar *kill_path = NULL;
    const gchar *known;
    guint generation;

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

    if (!resolve_base(self, error))
        return NULL;

    for (generation = 1; generation <= MAX_GENERATIONS; generation++) {
        g_clear_pointer(&dir, g_free);
        dir = scope_dir(self, task_id, generation);

        if (g_mkdir(dir, 0755) == 0)
            break;

        if (errno != EEXIST) {
            mark_unavailable(self, error, "cannot make %s: %s", dir,
                             g_strerror(errno));
            return NULL;
        }

        if (!g_hash_table_contains(self->ending, dir)) {
            g_message("task scope: %s was left by an earlier run; ending "
                      "what is in it", dir);
            begin_ending(self, dir);
        }
    }

    if (generation > MAX_GENERATIONS) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                    "task %s has %d scopes still ending", task_id,
                    MAX_GENERATIONS);
        return NULL;
    }

    kill_path = g_build_filename(dir, "cgroup.kill", NULL);
    if (!g_file_test(kill_path, G_FILE_TEST_EXISTS)) {
        g_rmdir(dir);
        mark_unavailable(self, error, "%s has no cgroup.kill (Linux 5.14)",
                         dir);
        return NULL;
    }

    g_hash_table_insert(self->scopes, g_strdup(task_id),
                        g_steal_pointer(&dir));
    return g_hash_table_lookup(self->scopes, task_id);
}

gboolean
clawt_task_scopes_get_available(ClawtTaskScopes *self)
{
    g_return_val_if_fail(CLAWT_IS_TASK_SCOPES(self), FALSE);

    return !self->probing && self->unavailable == NULL;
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
    g_autofree gchar *key = NULL;
    g_autofree gchar *dir = NULL;

    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));

    if (task_id == NULL ||
        !g_hash_table_steal_extended(self->scopes, task_id,
                                     (gpointer *)&key, (gpointer *)&dir))
        return;

    begin_ending(self, dir);
}

void
clawt_task_scopes_end_leftovers(ClawtTaskScopes         *self,
                                ClawtTaskScopesOwnsFunc  owns,
                                gpointer                 user_data)
{
    g_autofree gchar *base = NULL;
    g_autoptr(GDir) listing = NULL;
    const gchar *name;

    g_return_if_fail(CLAWT_IS_TASK_SCOPES(self));
    g_return_if_fail(owns != NULL);

    base = self->base != NULL ? g_strdup(self->base) : own_cgroup_dir();
    if (base == NULL)
        return;

    listing = g_dir_open(base, 0, NULL);
    while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
        g_autofree gchar *task_id = scope_task_id(name);
        g_autofree gchar *dir = NULL;

        if (task_id == NULL || !owns(task_id, user_data))
            continue;

        dir = g_build_filename(base, name, NULL);
        if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
            continue;

        g_message("task scope: %s was left by an earlier run; ending what "
                  "is in it", dir);
        begin_ending(self, dir);
    }
}
