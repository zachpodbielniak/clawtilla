/*
 * test-zoom.c - The shared zoom table, with no display
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * clients/clawt-zoom.c is linked into the GTK and lrg clients.  The test
 * includes it, the same way tests/test-lrg-models.c includes a model,
 * so the suite does not need a window.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "../clients/clawt-zoom.c"

static void
test_steps_and_reset(void)
{
    ClawtZoom *zoom = clawt_zoom_new();
    guint i;

    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 100);
    g_assert_cmpint(clawt_zoom_n_steps(), ==, 12);

    while (clawt_zoom_get_index(zoom) > 0)
        clawt_zoom_zoom_out(zoom);

    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 50);

    for (i = 0; i + 1 < clawt_zoom_n_steps(); i++) {
        gint after = clawt_zoom_zoom_in(zoom);

        g_assert_cmpint(after, ==, clawt_zoom_step_percent(i + 1));
        g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, after);
    }

    for (i = clawt_zoom_n_steps() - 1; i > 0; i--) {
        gint after = clawt_zoom_zoom_out(zoom);

        g_assert_cmpint(after, ==, clawt_zoom_step_percent(i - 1));
    }

    clawt_zoom_zoom_in(zoom);
    g_assert_cmpint(clawt_zoom_reset(zoom), ==, 100);
    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 100);
    clawt_zoom_free(zoom);
}

static void
test_clamp(void)
{
    ClawtZoom *zoom = clawt_zoom_new();
    gint last = 0;
    guint i;

    for (i = 0; i < clawt_zoom_n_steps() + 3; i++)
        last = clawt_zoom_zoom_in(zoom);

    g_assert_cmpint(last, ==, 300);
    g_assert_cmpint(clawt_zoom_zoom_in(zoom), ==, 300);
    g_assert_cmpint(clawt_zoom_scroll(zoom, 1.0), ==, 1);
    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 300);
    /* the spent notch is gone: the next one is still one step, not two */
    g_assert_cmpint(clawt_zoom_scroll(zoom, 1.0), ==, 1);
    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 300);

    for (i = 0; i < clawt_zoom_n_steps() + 3; i++)
        last = clawt_zoom_zoom_out(zoom);

    g_assert_cmpint(last, ==, 50);
    g_assert_cmpint(clawt_zoom_zoom_out(zoom), ==, 50);
    g_assert_cmpint(clawt_zoom_scroll(zoom, -1.0), ==, 1);
    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 50);

    clawt_zoom_free(zoom);
}

static void
test_scroll_accumulator(void)
{
    ClawtZoom *zoom = clawt_zoom_new();
    gint start = clawt_zoom_get_percent(zoom);
    gint i;

    for (i = 0; i < 19; i++)
        g_assert_cmpint(clawt_zoom_scroll(zoom, 0.05), ==, 0);

    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, start);
    g_assert_cmpint(clawt_zoom_scroll(zoom, 0.05), ==, 1);
    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 110);

    g_assert_cmpint(clawt_zoom_scroll(zoom, 1.0), ==, 1);
    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 125);

    g_assert_cmpint(clawt_zoom_scroll(zoom, -1.0), ==, 1);
    g_assert_cmpint(clawt_zoom_get_percent(zoom), ==, 110);

    clawt_zoom_free(zoom);
}

static gboolean
beat(gpointer user_data)
{
    gint *beats = user_data;

    (*beats)++;
    return G_SOURCE_CONTINUE;
}

static gpointer
drain_fifo(gpointer path)
{
    gint fd = open(path, O_RDONLY);
    gchar buf[128];

    if (fd >= 0) {
        while (read(fd, buf, sizeof(buf)) > 0)
            ;
        close(fd);
    }

    g_free(path);
    return NULL;
}

static void
release_fifo(const gchar *path)
{
    GThread *thread = g_thread_new("zoom-fifo", drain_fifo, g_strdup(path));

    g_thread_join(thread);
}

static void
test_one_write_off_the_loop(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-zoom-XXXXXX", &error);
    g_autofree gchar *path = NULL;
    ClawtZoom *zoom;
    gint beats = 0;
    gint beats_at_stall;
    guint beat_id;
    gint i;
    gint64 start;

    g_assert_no_error(error);
    path = g_build_filename(dir, "ui-zoom.yaml", NULL);
    g_assert_cmpint(mkfifo(path, 0600), ==, 0);

    zoom = clawt_zoom_new();
    clawt_zoom_set_path(zoom, path);
    clawt_zoom_set_save_delay(zoom, 40);

    beat_id = g_timeout_add(50, beat, &beats);

    for (i = 0; i < 20; i++) {
        if ((i % 2) == 0)
            clawt_zoom_zoom_in(zoom);
        else
            clawt_zoom_zoom_out(zoom);

        clawt_zoom_save_soon(zoom);
    }

    start = g_get_monotonic_time();

    while (!clawt_zoom_worker_active(zoom)) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_true(clawt_zoom_worker_active(zoom));
    g_assert_cmpint(clawt_zoom_writes_started(zoom), ==, 1);

    beats_at_stall = beats;
    start = g_get_monotonic_time();

    while (beats < beats_at_stall + 2) {
        g_assert_true(clawt_zoom_worker_active(zoom));
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_cmpint(beats, >=, beats_at_stall + 2);
    g_assert_true(clawt_zoom_worker_active(zoom));

    release_fifo(path);

    start = g_get_monotonic_time();

    while (clawt_zoom_worker_active(zoom)) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_false(clawt_zoom_worker_active(zoom));
    g_assert_cmpint(clawt_zoom_writes_started(zoom), ==, 1);

    g_source_remove(beat_id);
    clawt_zoom_free(zoom);
    g_unlink(path);
    g_rmdir(dir);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/zoom/steps-and-reset", test_steps_and_reset);
    g_test_add_func("/zoom/clamp", test_clamp);
    g_test_add_func("/zoom/scroll-accumulator", test_scroll_accumulator);
    g_test_add_func("/zoom/one-write-off-the-loop", test_one_write_off_the_loop);
    return g_test_run();
}
