/*
 * clawt-zoom.c - App-wide zoom steps, shared by the GTK and lrg clients
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The step table, the clamp and the scroll accumulator live here so a
 * test can move them with no display.  The preference file is
 * ui-zoom.yaml beside appearance.yaml.  appearance.yaml's own save is
 * synchronous on the main loop in both clients; this file does not call
 * it.  A change arms a timeout, and the timeout hands the bytes to a
 * GTask worker, so the loop never writes the file itself.
 */

#include "clawt-zoom.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include <glib/gstdio.h>

/* Whole notches are counted in thousandths, so twenty 0.05 deltas sum
 * to one step.  A binary sum of 0.05 twenty times is not 1.0. */
#define ZOOM_MILLI_NOTCH (1000)
#define ZOOM_SAVE_DELAY_MS (500)

static const gint ZOOM_STEPS[] = {
    50, 67, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300
};

typedef struct {
    gint ref_count;
    gint in_worker;
    gint writes;
} ClawtZoomIo;

struct _ClawtZoom {
    gint          index;
    gint          accum_milli;
    gchar        *path;
    guint         delay_ms;
    guint         save_id;
    ClawtZoomIo  *io;
};

typedef struct {
    gchar       *path;
    gchar       *text;
    ClawtZoomIo *io;
} ZoomWrite;

static ClawtZoomIo *
io_new(void)
{
    ClawtZoomIo *io = g_new0(ClawtZoomIo, 1);

    io->ref_count = 1;
    return io;
}

static ClawtZoomIo *
io_ref(ClawtZoomIo *io)
{
    g_atomic_int_inc(&io->ref_count);
    return io;
}

static void
io_unref(ClawtZoomIo *io)
{
    if (io == NULL)
        return;

    if (g_atomic_int_dec_and_test(&io->ref_count))
        g_free(io);
}

static gint
default_index(void)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS(ZOOM_STEPS); i++) {
        if (ZOOM_STEPS[i] == 100)
            return (gint)i;
    }

    return 0;
}

static void
clear_accum(ClawtZoom *self)
{
    self->accum_milli = 0;
}

ClawtZoom *
clawt_zoom_new(void)
{
    ClawtZoom *self = g_new0(ClawtZoom, 1);

    self->index = default_index();
    self->path = clawt_zoom_default_path();
    self->delay_ms = ZOOM_SAVE_DELAY_MS;
    self->io = io_new();
    return self;
}

void
clawt_zoom_free(ClawtZoom *self)
{
    if (self == NULL)
        return;

    if (self->save_id != 0) {
        g_source_remove(self->save_id);
        self->save_id = 0;
    }

    g_free(self->path);
    io_unref(self->io);
    g_free(self);
}

gint
clawt_zoom_get_percent(ClawtZoom *self)
{
    g_return_val_if_fail(self != NULL, 100);
    return ZOOM_STEPS[self->index];
}

gdouble
clawt_zoom_get_factor(ClawtZoom *self)
{
    return (gdouble)clawt_zoom_get_percent(self) / 100.0;
}

gint
clawt_zoom_get_index(ClawtZoom *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return self->index;
}

guint
clawt_zoom_n_steps(void)
{
    return G_N_ELEMENTS(ZOOM_STEPS);
}

gint
clawt_zoom_step_percent(guint index)
{
    if (index >= G_N_ELEMENTS(ZOOM_STEPS))
        return 0;

    return ZOOM_STEPS[index];
}

gint
clawt_zoom_zoom_in(ClawtZoom *self)
{
    g_return_val_if_fail(self != NULL, 100);

    clear_accum(self);

    if ((guint)self->index + 1u < G_N_ELEMENTS(ZOOM_STEPS))
        self->index++;

    return ZOOM_STEPS[self->index];
}

gint
clawt_zoom_zoom_out(ClawtZoom *self)
{
    g_return_val_if_fail(self != NULL, 100);

    clear_accum(self);

    if (self->index > 0)
        self->index--;

    return ZOOM_STEPS[self->index];
}

gint
clawt_zoom_reset(ClawtZoom *self)
{
    g_return_val_if_fail(self != NULL, 100);

    clear_accum(self);
    self->index = default_index();
    return ZOOM_STEPS[self->index];
}

/* Nearest thousandth of a notch, so 0.05 * 20 lands on 1000 exactly. */
static gint
milli_of(gdouble delta)
{
    gdouble scaled = delta * (gdouble)ZOOM_MILLI_NOTCH;

    if (scaled >= 0.0)
        return (gint)(scaled + 0.5);

    return (gint)(scaled - 0.5);
}

gint
clawt_zoom_scroll(ClawtZoom *self, gdouble delta)
{
    gint milli;
    gint notches = 0;

    g_return_val_if_fail(self != NULL, 0);

    milli = milli_of(delta);

    if (milli == 0)
        return 0;

    self->accum_milli += milli;

    while (self->accum_milli >= ZOOM_MILLI_NOTCH) {
        self->accum_milli -= ZOOM_MILLI_NOTCH;
        notches++;

        if ((guint)self->index + 1u < G_N_ELEMENTS(ZOOM_STEPS))
            self->index++;
    }

    while (self->accum_milli <= -ZOOM_MILLI_NOTCH) {
        self->accum_milli += ZOOM_MILLI_NOTCH;
        notches++;

        if (self->index > 0)
            self->index--;
    }

    return notches;
}

void
clawt_zoom_set_percent(ClawtZoom *self, gint percent)
{
    guint i;
    guint best = 0;
    gint best_dist = G_MAXINT;

    g_return_if_fail(self != NULL);

    for (i = 0; i < G_N_ELEMENTS(ZOOM_STEPS); i++) {
        gint dist = ABS(ZOOM_STEPS[i] - percent);

        if (dist < best_dist) {
            best_dist = dist;
            best = i;
        }
    }

    self->index = (gint)best;
    clear_accum(self);
}

void
clawt_zoom_set_index(ClawtZoom *self, guint index)
{
    g_return_if_fail(self != NULL);

    if (index >= G_N_ELEMENTS(ZOOM_STEPS))
        index = G_N_ELEMENTS(ZOOM_STEPS) - 1;

    self->index = (gint)index;
    clear_accum(self);
}

gchar *
clawt_zoom_default_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "clawtilla",
                            "ui-zoom.yaml", NULL);
}

void
clawt_zoom_set_path(ClawtZoom *self, const gchar *path)
{
    g_return_if_fail(self != NULL);

    g_free(self->path);
    self->path = (path != NULL && path[0] != '\0')
        ? g_strdup(path)
        : clawt_zoom_default_path();
}

void
clawt_zoom_set_save_delay(ClawtZoom *self, guint delay_ms)
{
    g_return_if_fail(self != NULL);
    self->delay_ms = delay_ms;
}

static gboolean
write_all(gint fd, const gchar *text, GError **error)
{
    gsize len = strlen(text);
    gsize off = 0;

    while (off < len) {
        gssize n = write(fd, text + off, len - off);

        if (n < 0) {
            if (errno == EINTR)
                continue;

            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "writing zoom: %s", g_strerror(errno));
            return FALSE;
        }

        off += (gsize)n;
    }

    return TRUE;
}

/*
 * A FIFO has to be opened directly.  g_file_set_contents() writes a
 * temporary and rename()s it onto the destination, and rename() replaces
 * a FIFO with a regular file instead of blocking, which would hide a
 * stalled write from the main loop.
 */
static gboolean
write_bytes(const gchar *path, const gchar *text, GError **error)
{
    gboolean special;
    gint fd;

    special = g_file_test(path, G_FILE_TEST_EXISTS) &&
              !g_file_test(path, G_FILE_TEST_IS_REGULAR);

    if (special) {
        do {
            fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        } while (fd < 0 && errno == EINTR);

        if (fd < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "opening %s: %s", path, g_strerror(errno));
            return FALSE;
        }

        if (!write_all(fd, text, error)) {
            close(fd);
            return FALSE;
        }

        if (close(fd) < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "closing %s: %s", path, g_strerror(errno));
            return FALSE;
        }

        return TRUE;
    }

    {
        g_autofree gchar *tmp = g_strdup_printf("%s.XXXXXX", path);
        gboolean ok;

        fd = g_mkstemp(tmp);

        if (fd < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "creating %s: %s", tmp, g_strerror(errno));
            return FALSE;
        }

        ok = write_all(fd, text, error);

        if (ok && close(fd) < 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "closing %s: %s", tmp, g_strerror(errno));
            ok = FALSE;
        } else if (!ok) {
            close(fd);
        }

        if (ok && g_rename(tmp, path) != 0) {
            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
                        "replacing %s: %s", path, g_strerror(errno));
            ok = FALSE;
        }

        if (!ok)
            g_unlink(tmp);

        return ok;
    }
}

static void
zoom_write_thread(GTask *task, gpointer source, gpointer task_data,
                  GCancellable *cancellable)
{
    ZoomWrite *job = task_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;

    (void)source;
    (void)cancellable;

    /* Counted at entry, before the write can block, so a stalled open
     * is already one write and not zero. */
    g_atomic_int_inc(&job->io->writes);
    g_atomic_int_set(&job->io->in_worker, 1);

    dir = g_path_get_dirname(job->path);

    if (g_mkdir_with_parents(dir, 0700) != 0) {
        g_set_error(&error, G_FILE_ERROR, g_file_error_from_errno(errno),
                    "creating %s: %s", dir, g_strerror(errno));
    } else if (!write_bytes(job->path, job->text, &error)) {
        /* write_bytes set error */
    }

    g_atomic_int_set(&job->io->in_worker, 0);

    if (error != NULL)
        g_task_return_error(task, g_steal_pointer(&error));
    else
        g_task_return_boolean(task, TRUE);
}

static void
zoom_write_free(gpointer data)
{
    ZoomWrite *job = data;

    if (job == NULL)
        return;

    g_free(job->path);
    g_free(job->text);
    io_unref(job->io);
    g_free(job);
}

static gboolean
on_save_due(gpointer user_data)
{
    ClawtZoom *self = user_data;
    ZoomWrite *job;
    GTask *task;

    self->save_id = 0;

    /* The percent is copied here, on the loop, before the thread starts.
     * The worker never reads the zoom object. */
    job = g_new0(ZoomWrite, 1);
    job->path = g_strdup(self->path);
    job->text = g_strdup_printf("zoom: %d\n", clawt_zoom_get_percent(self));
    job->io = io_ref(self->io);

    task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, job, zoom_write_free);
    g_task_run_in_thread(task, zoom_write_thread);
    g_object_unref(task);

    return G_SOURCE_REMOVE;
}

void
clawt_zoom_save_soon(ClawtZoom *self)
{
    g_return_if_fail(self != NULL);

    if (self->save_id != 0)
        g_source_remove(self->save_id);

    self->save_id = g_timeout_add(self->delay_ms, on_save_due, self);
}

static gint
percent_in_text(const gchar *text)
{
    const gchar *p = text;

    if (text == NULL)
        return 100;

    while ((p = strstr(p, "zoom")) != NULL) {
        const gchar *colon;

        if (p != text && g_ascii_isalnum((gchar)p[-1])) {
            p += 4;
            continue;
        }

        colon = p + 4;

        while (*colon == ' ' || *colon == '\t')
            colon++;

        if (*colon != ':') {
            p += 4;
            continue;
        }

        return (gint)g_ascii_strtoll(colon + 1, NULL, 10);
    }

    return 100;
}

static void
zoom_load_thread(GTask *task, gpointer source, gpointer task_data,
                 GCancellable *cancellable)
{
    const gchar *path = task_data;
    g_autofree gchar *contents = NULL;
    g_autoptr(GError) error = NULL;

    (void)source;
    (void)cancellable;

    if (!g_file_get_contents(path, &contents, NULL, &error)) {
        if (g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            g_task_return_int(task, 100);
        else
            g_task_return_error(task, g_steal_pointer(&error));

        return;
    }

    g_task_return_int(task, percent_in_text(contents));
}

void
clawt_zoom_load_async(ClawtZoom *self, GAsyncReadyCallback callback,
                      gpointer user_data)
{
    GTask *task;

    g_return_if_fail(self != NULL);

    task = g_task_new(NULL, NULL, callback, user_data);
    g_task_set_task_data(task, g_strdup(self->path), g_free);
    g_task_run_in_thread(task, zoom_load_thread);
    g_object_unref(task);
}

gint
clawt_zoom_load_finish(GAsyncResult *result, GError **error)
{
    g_return_val_if_fail(g_task_is_valid(result, NULL), -1);
    return (gint)g_task_propagate_int(G_TASK(result), error);
}

gint
clawt_zoom_worker_active(ClawtZoom *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return g_atomic_int_get(&self->io->in_worker);
}

gint
clawt_zoom_writes_started(ClawtZoom *self)
{
    g_return_val_if_fail(self != NULL, 0);
    return g_atomic_int_get(&self->io->writes);
}
