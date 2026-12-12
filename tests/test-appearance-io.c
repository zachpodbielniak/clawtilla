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

/*
 * Teardown join. save_soon leaves the text pending for the delay, and
 * finish() is what lrg calls after its frame loop has returned: drop
 * the delay, pump until the worker has written, then free. This thread
 * is the test thread, not a UI loop.
 */
static void
test_quit_finish_writes(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appearance-XXXXXX", &error);
    g_autofree gchar *path = NULL;
    ClawtAppearance *appearance;
    ClawtAppearance *loaded;
    ClawtAppearanceWriter *writer;

    g_assert_no_error(error);
    path = g_build_filename(dir, "appearance.yaml", NULL);
    appearance = clawt_appearance_new();
    clawt_appearance_set_font(appearance, "Quit Face");
    writer = clawt_appearance_writer_new(path);
    clawt_appearance_writer_set_delay(writer, 5000);
    clawt_appearance_writer_save_soon(writer, appearance);
    clawt_appearance_writer_finish(writer, 2000);

    loaded = clawt_appearance_load(path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(loaded);
    g_assert_cmpstr(clawt_appearance_get_font(loaded), ==, "Quit Face");

    clawt_appearance_free(loaded);
    clawt_appearance_free(appearance);
    g_unlink(path);
    g_rmdir(dir);
}

typedef struct {
    GApplication *app;
    gboolean      released;
} QuitGate;

static void
on_quit_settled(gpointer user_data)
{
    QuitGate *gate = user_data;

    if (gate->released || gate->app == NULL)
        return;

    gate->released = TRUE;
    g_application_release(gate->app);
}

/*
 * GTK quit. free() kicks the worker and returns, the same as the window
 * dispose path. The GApplication hold is what keeps a real process up;
 * here the settled callback releases it, and the file has the new font
 * once that has run. The delay is long so only the free-time kick writes.
 */
static void
test_quit_hold_releases(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appearance-XXXXXX", &error);
    g_autofree gchar *path = NULL;
    ClawtAppearance *appearance;
    ClawtAppearance *loaded;
    ClawtAppearanceWriter *writer;
    GApplication *app;
    QuitGate gate;
    gint beats = 0;
    gint64 start;
    guint tick;

    g_assert_no_error(error);
    path = g_build_filename(dir, "appearance.yaml", NULL);
    app = g_application_new("org.clawtilla.test.AppearanceQuit",
                            G_APPLICATION_NON_UNIQUE);
    gate.app = app;
    gate.released = FALSE;

    appearance = clawt_appearance_new();
    clawt_appearance_set_font(appearance, "Quit Face");
    writer = clawt_appearance_writer_new(path);
    clawt_appearance_writer_set_delay(writer, 5000);
    clawt_appearance_writer_set_settled_func(writer, on_quit_settled,
                                            &gate, NULL);
    clawt_appearance_writer_save_soon(writer, appearance);
    g_application_hold(app);
    clawt_appearance_writer_free(writer);

    tick = g_timeout_add(50, beat, &beats);
    start = g_get_monotonic_time();

    while (!gate.released) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_source_remove(tick);
    (void)beats;
    g_assert_true(gate.released);

    loaded = clawt_appearance_load(path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(loaded);
    g_assert_cmpstr(clawt_appearance_get_font(loaded), ==, "Quit Face");

    clawt_appearance_free(loaded);
    clawt_appearance_free(appearance);
    g_object_unref(app);
    g_unlink(path);
    g_rmdir(dir);
}

/*
 * An edit while the initial load is held must not be written as the
 * defaults, and must not be discarded. The clients do this in
 * on_gtk_appearance_loaded and on_lrg_appearance_loaded: merge the edit
 * onto the loaded settings, save_soon while still held, then release.
 */
static void
test_edit_during_load_is_saved(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appearance-XXXXXX", &error);
    g_autofree gchar *path = NULL;
    ClawtAppearance *seed;
    ClawtAppearance *baseline;
    ClawtAppearance *user;
    ClawtAppearance *loaded;
    ClawtAppearance *back;
    ClawtAppearanceWriter *writer;

    g_assert_no_error(error);
    path = g_build_filename(dir, "appearance.yaml", NULL);

    seed = clawt_appearance_new();
    clawt_appearance_set_font(seed, "From File");
    clawt_appearance_set_sidebar_collapsed(seed, TRUE);
    g_assert_true(clawt_appearance_save(seed, path, &error));
    g_assert_no_error(error);

    baseline = clawt_appearance_new();
    user = clawt_appearance_new();
    clawt_appearance_set_font(user, "User Face");

    writer = clawt_appearance_writer_new(path);
    clawt_appearance_writer_set_delay(writer, 40);
    clawt_appearance_writer_set_hold(writer, TRUE);
    clawt_appearance_writer_save_soon(writer, user);

    loaded = clawt_appearance_load(path, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(clawt_appearance_get_font(loaded), ==, "From File");
    g_assert_true(clawt_appearance_get_sidebar_collapsed(loaded));

    clawt_appearance_merge_edits(loaded, baseline, user);
    g_assert_cmpstr(clawt_appearance_get_font(loaded), ==, "User Face");
    g_assert_true(clawt_appearance_get_sidebar_collapsed(loaded));

    clawt_appearance_writer_save_soon(writer, loaded);
    clawt_appearance_writer_set_hold(writer, FALSE);
    clawt_appearance_writer_finish(writer, 2000);

    back = clawt_appearance_load(path, &error);
    g_assert_no_error(error);
    g_assert_nonnull(back);
    g_assert_cmpstr(clawt_appearance_get_font(back), ==, "User Face");
    g_assert_true(clawt_appearance_get_sidebar_collapsed(back));

    clawt_appearance_free(back);
    clawt_appearance_free(loaded);
    clawt_appearance_free(user);
    clawt_appearance_free(baseline);
    clawt_appearance_free(seed);
    g_unlink(path);
    g_rmdir(dir);
}

/*
 * VENTURE #414: the GTK client read style.css on its UI thread, once per
 * appearance change.  The read is a worker's now, and the window only
 * parses the text it is handed.  A FIFO stands in for a filesystem that
 * does not answer: the worker blocks in open, and a 10 ms tick on this
 * thread keeps firing until the other end is fed.
 */
typedef struct {
    gboolean  done;
    gchar    *text;
    GError   *error;
} CssGot;

static void
on_css_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
    CssGot *got = user_data;

    (void)source;
    got->text = clawt_appearance_load_user_css_finish(result, &got->error);
    got->done = TRUE;
}

static void
wait_css(CssGot *got)
{
    gint64 start = g_get_monotonic_time();

    while (!got->done) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }
}

static void
test_user_css_keeps_the_loop(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appearance-XXXXXX", &error);
    g_autofree gchar *path = NULL;
    const gchar *sheet = ".clawt-badge { font-weight: 900; }\n";
    CssGot got = { FALSE, NULL, NULL };
    Feed *feed;
    GThread *thread;
    gint beats = 0;
    guint beat_id;
    gint64 start;

    g_assert_no_error(error);
    path = g_build_filename(dir, "style.css", NULL);
    g_assert_cmpint(mkfifo(path, 0600), ==, 0);

    beat_id = g_timeout_add(10, beat, &beats);
    clawt_appearance_load_user_css_async(path, NULL, on_css_loaded, &got);

    /* Twenty ticks while the read is stuck: a stalled loop gets none. */
    start = g_get_monotonic_time();

    while (beats < 20 && !got.done) {
        g_main_context_iteration(NULL, TRUE);

        if (g_get_monotonic_time() - start > 2 * G_USEC_PER_SEC)
            break;
    }

    g_assert_false(got.done);
    g_assert_cmpint(beats, >=, 20);

    feed = g_new0(Feed, 1);
    feed->path = g_strdup(path);
    feed->text = g_strdup(sheet);
    thread = g_thread_new("appearance-css-feed", feed_fifo, feed);
    g_thread_join(thread);

    wait_css(&got);
    g_assert_true(got.done);
    g_assert_no_error(got.error);
    g_assert_cmpstr(got.text, ==, sheet);

    g_source_remove(beat_id);
    g_free(got.text);
    g_unlink(path);
    g_rmdir(dir);
}

/* No stylesheet is the ordinary case: nothing, and no error either. */
static void
test_user_css_absent_is_nothing(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-appearance-XXXXXX", &error);
    g_autofree gchar *missing = NULL;
    CssGot got = { FALSE, NULL, NULL };
    CssGot dir_got = { FALSE, NULL, NULL };

    g_assert_no_error(error);
    missing = g_build_filename(dir, "style.css", NULL);

    clawt_appearance_load_user_css_async(missing, NULL, on_css_loaded, &got);
    wait_css(&got);
    g_assert_true(got.done);
    g_assert_no_error(got.error);
    g_assert_null(got.text);

    /* A directory where the file should be reads as no file. */
    clawt_appearance_load_user_css_async(dir, NULL, on_css_loaded,
                                         &dir_got);
    wait_css(&dir_got);
    g_assert_true(dir_got.done);
    g_assert_no_error(dir_got.error);
    g_assert_null(dir_got.text);

    g_rmdir(dir);
}

/* The default name is under the config directory and opens nothing. */
static void
test_user_css_path(void)
{
    g_autofree gchar *path = clawt_appearance_user_css_path();
    g_autofree gchar *want = g_build_filename(g_get_user_config_dir(),
                                              "clawtilla", "style.css",
                                              NULL);

    g_assert_cmpstr(path, ==, want);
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
    g_test_add_func("/appearance/io/quit-finish-writes",
                    test_quit_finish_writes);
    g_test_add_func("/appearance/io/quit-hold-releases",
                    test_quit_hold_releases);
    g_test_add_func("/appearance/io/user-css-keeps-the-loop",
                    test_user_css_keeps_the_loop);
    g_test_add_func("/appearance/io/user-css-absent-is-nothing",
                    test_user_css_absent_is_nothing);
    g_test_add_func("/appearance/io/user-css-path", test_user_css_path);
    g_test_add_func("/appearance/io/edit-during-load-is-saved",
                    test_edit_during_load_is_saved);
    return g_test_run();
}
