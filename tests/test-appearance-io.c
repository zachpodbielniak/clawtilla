/*
 * test-appearance-io.c - Appearance writes and reads off the main loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A FIFO stands in for a file that will not complete. The worker blocks
 * in open or read, and a 50 ms timeout on this thread has to keep firing
 * until the other end is released. Same shape as /zoom/one-write-off-the-loop.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <clawtilla.h>

#include <glib.h>
#include <glib/gstdio.h>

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
    gint fd = open((const gchar *)path, O_RDONLY);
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
    GThread *thread = g_thread_new("appearance-fifo", drain_fifo,
                                   g_strdup(path));

    g_thread_join(thread);
}

static void
one_write(const gchar *leaf, gboolean sidebar)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appearance-XXXXXX", &error);
    g_autofree gchar *path = NULL;
    ClawtAppearance *appearance;
    ClawtAppearanceWriter *writer;
    gint beats = 0;
    gint beats_at_stall;
    guint beat_id;
    gint i;
    gint64 start;

    g_assert_no_error(error);
    path = g_build_filename(dir, leaf, NULL);
    g_assert_cmpint(mkfifo(path, 0600), ==, 0);

    appearance = clawt_appearance_new();
    writer = clawt_appearance_writer_new(path);
    clawt_appearance_writer_set_delay(writer, 40);
    beat_id = g_timeout_add(50, beat, &beats);

    for (i = 0; i < 20; i++) {
        if (sidebar)
            clawt_appearance_set_sidebar_collapsed(appearance, i != 19);
        else
            clawt_appearance_set_font(appearance,
                                     (i % 2) == 0 ? "One" : "Two");

        clawt_appearance_writer_save_soon(writer, appearance);
    }

    start = g_get_monotonic_time();

    while (!clawt_appearance_writer_active(writer)) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_true(clawt_appearance_writer_active(writer));
    g_assert_cmpint(clawt_appearance_writer_writes_started(writer), ==, 1);

    beats_at_stall = beats;
    start = g_get_monotonic_time();

    while (beats < beats_at_stall + 2) {
        g_assert_true(clawt_appearance_writer_active(writer));
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_cmpint(beats, >=, beats_at_stall + 2);
    g_assert_true(clawt_appearance_writer_active(writer));

    release_fifo(path);

    start = g_get_monotonic_time();

    while (clawt_appearance_writer_active(writer)) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_false(clawt_appearance_writer_active(writer));
    g_assert_cmpint(clawt_appearance_writer_writes_started(writer), ==, 1);

    g_source_remove(beat_id);
    clawt_appearance_writer_free(writer);
    clawt_appearance_free(appearance);
    g_unlink(path);
    g_rmdir(dir);
}

static void
test_one_write_off_the_loop(void)
{
    one_write("appearance.yaml", FALSE);
}

static void
test_sidebar_one_write_off_the_loop(void)
{
    one_write("sidebar.yaml", TRUE);
}

typedef struct {
    gchar *path;
    gchar *text;
} Feed;

static gpointer
feed_fifo(gpointer data)
{
    Feed *feed = data;
    gint fd;
    gsize off = 0;
    gsize len;

    do {
        fd = open(feed->path, O_WRONLY);
    } while (fd < 0 && errno == EINTR);

    len = strlen(feed->text);

    if (fd >= 0) {
        while (off < len) {
            gssize n = write(fd, feed->text + off, len - off);

            if (n < 0) {
                if (errno == EINTR)
                    continue;

                break;
            }

            off += (gsize)n;
        }

        close(fd);
    }

    g_free(feed->path);
    g_free(feed->text);
    g_free(feed);
    return NULL;
}

typedef struct {
    gboolean         done;
    ClawtAppearance *appearance;
} LoadGot;

static void
on_test_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
    LoadGot *got = user_data;

    (void)source;
    got->appearance = clawt_appearance_load_finish(result, NULL);
    got->done = TRUE;
}

static ClawtAppearance *
load_kept(const gchar *leaf, ClawtAppearance *seed)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appearance-XXXXXX", &error);
    g_autofree gchar *path = NULL;
    g_autofree gchar *text = NULL;
    LoadGot got = { FALSE, NULL };
    Feed *feed;
    GThread *thread;
    gint beats = 0;
    guint beat_id;
    gint64 start;

    g_assert_no_error(error);
    path = g_build_filename(dir, leaf, NULL);
    g_assert_cmpint(mkfifo(path, 0600), ==, 0);
    text = clawt_appearance_to_data(seed);

    beat_id = g_timeout_add(50, beat, &beats);
    clawt_appearance_load_async(path, NULL, on_test_loaded, &got);

    start = g_get_monotonic_time();

    while (beats < 2 && !got.done) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_false(got.done);
    g_assert_cmpint(beats, >=, 2);

    feed = g_new0(Feed, 1);
    feed->path = g_strdup(path);
    feed->text = g_steal_pointer(&text);
    thread = g_thread_new("appearance-feed", feed_fifo, feed);
    g_thread_join(thread);

    start = g_get_monotonic_time();

    while (!got.done) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_true(got.done);
    g_assert_nonnull(got.appearance);

    g_source_remove(beat_id);
    g_unlink(path);
    g_rmdir(dir);
    return got.appearance;
}

static void
test_load_keeps_the_loop(void)
{
    ClawtAppearance *seed = clawt_appearance_new();
    ClawtAppearance *loaded;

    clawt_appearance_set_font(seed, "Kept Face");
    loaded = load_kept("appearance.yaml", seed);
    g_assert_cmpstr(clawt_appearance_get_font(loaded), ==, "Kept Face");
    clawt_appearance_free(loaded);
    clawt_appearance_free(seed);
}

static void
test_sidebar_load_keeps_the_loop(void)
{
    ClawtAppearance *seed = clawt_appearance_new();
    ClawtAppearance *loaded;

    clawt_appearance_set_sidebar_collapsed(seed, TRUE);
    loaded = load_kept("sidebar.yaml", seed);
    g_assert_true(clawt_appearance_get_sidebar_collapsed(loaded));
    clawt_appearance_free(loaded);
    clawt_appearance_free(seed);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/appearance/io/one-write-off-the-loop",
                    test_one_write_off_the_loop);
    g_test_add_func("/appearance/io/load-keeps-the-loop",
                    test_load_keeps_the_loop);
    g_test_add_func("/appearance/sidebar/one-write-off-the-loop",
                    test_sidebar_one_write_off_the_loop);
    g_test_add_func("/appearance/sidebar/load-keeps-the-loop",
                    test_sidebar_load_keeps_the_loop);
    return g_test_run();
}
