/*
 * clawt-test-util.h - Shared helpers for the test suite
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Header-only, because the test rule compiles one .c file per binary and
 * a shared object file would mean teaching it about a second one.
 */

#pragma once

#include <errno.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <linux/capability.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "agent/clawt-session-dir-private.h"
#include "clawt-store-writer.h"

/*
 * Removes a temporary directory and everything in it.
 *
 * g_rmdir() silently does nothing on a directory that is not empty, and
 * every fixture here creates files inside the one it made -- so each run
 * of the suite left a handful of /tmp/clawt-* directories behind, for
 * ever.  Deleting the tree is what the fixtures always meant.
 */
static inline void
clawt_test_remove_tree_now(const gchar *path)
{
    GDir *dir;
    const gchar *name;

    if (path == NULL)
        return;

    dir = g_dir_open(path, 0, NULL);

    if (dir != NULL) {
        while ((name = g_dir_read_name(dir)) != NULL) {
            gchar *child = g_build_filename(path, name, NULL);

            /*
             * Symlinks are unlinked, never followed: a fixture that
             * created one pointing outside its own directory would
             * otherwise have this delete whatever it pointed at.
             */
            if (g_file_test(child, G_FILE_TEST_IS_DIR) &&
                !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
                clawt_test_remove_tree_now(child);
            else
                g_unlink(child);

            g_free(child);
        }

        g_dir_close(dir);
    }

    g_rmdir(path);
}

/*
 * The writes still queued on the store writer land first.  Transcript
 * lines and other stores are appended on that thread (VENTURE #416), so
 * a fixture that removed its tree straight after the last append had the
 * writer re-create the directory a moment later -- a room's
 * rooms/<id>.ndjson in a tree already deleted, reported as litter from a
 * green run, and only when the machine was loaded enough for the writer
 * to fall behind (VENTURE #426, test-room-rounds).  Waiting here covers
 * every fixture rather than the one that was noticed.  The writer
 * cannot wait for itself, and nothing on it removes a fixture.
 */
static inline void
clawt_test_remove_tree(const gchar *path)
{
    if (path == NULL)
        return;

    if (!clawt_store_writer_is_current())
        clawt_store_writer_flush_removals();

    clawt_test_remove_tree_now(path);
}

/*
 * Declared in core/clawt-daemon-private.h, which not every test that
 * stops a daemon includes; a test that does sees the same declaration
 * twice, and the compiler checks that the two agree.
 */
gboolean clawt_daemon_grok_wait_closed(gint64 timeout_usec);
gboolean clawt_daemon_matrix_wait_swept(gint64 timeout_usec);
gboolean clawt_daemon_state_git_wait_checked(gint64 timeout_usec);

/*
 * After clawt_daemon_stop(), before the fixture's last iteration of the
 * daemon's context: wait for the Grok store worker, as
 * clawt_daemon_run() does after its loop.  Stop does not wait for it,
 * by design, and the store's open is queued at start.  On a loaded
 * machine the open finished after a fixture's last iteration, its GTask
 * attached the completion to a context nobody iterated again, and the
 * context, the task and the Grok it held kept each other alive -- 3321
 * bytes in 54 allocations reported by ASan from test-daemon and
 * test-group-room in the parallel gate (VENTURE #426).  Every
 * clawt_daemon_stop() in the suite is followed by this, except in
 * test-grok, which holds the worker on purpose and waits for it itself.
 */
static inline void
clawt_test_daemon_stopped(void)
{
    if (!clawt_daemon_grok_wait_closed(30 * G_USEC_PER_SEC))
        g_test_message("the Grok store worker had not finished 30 s "
                       "after the daemon stopped");
    if (!clawt_daemon_matrix_wait_swept(30 * G_USEC_PER_SEC))
        g_test_message("start's sweep of the secrets directory had not "
                       "finished 30 s after the daemon stopped");
    if (!clawt_daemon_state_git_wait_checked(30 * G_USEC_PER_SEC))
        g_test_message("start's look at what git tracks had not finished "
                       "30 s after the daemon stopped");
}

/*
 * How many times @needle appears in @haystack.
 *
 * Written for the assertions that a thing is emitted exactly once, or
 * exactly as many times as it should be.  strstr() answers "at least
 * once", which is the wrong question when the failure being guarded
 * against is a duplicate.
 */
static inline guint
clawt_test_count_substrings(const gchar *haystack, const gchar *needle)
{
    const gchar *at = haystack;
    guint count = 0;

    if (haystack == NULL || needle == NULL || *needle == '\0')
        return 0;

    while ((at = strstr(at, needle)) != NULL) {
        count++;
        at += strlen(needle);
    }

    return count;
}

static inline gchar **
clawt_test_home_slot(void)
{
    static gchar *home;

    return &home;
}

static inline void
clawt_test_remove_home(void)
{
    gchar **home = clawt_test_home_slot();

    clawt_test_remove_tree(*home);
    g_clear_pointer(home, g_free);
}

/*
 * From here on a file's mode holds for this program and for what it
 * starts, whoever runs it.
 *
 * A test that makes something unreadable or unwritable with chmod()
 * proves nothing as root, which the mode does not stop: the coders'
 * containers run the suite as root, and there such tests failed or were
 * skipped (VENTURE #1133).  What lets root past a mode is a capability
 * and not the user id, so it is given up, and the same chmod() refuses
 * root as it refuses anybody.  Out of the bounding set too, or a program
 * run as root would get it back.
 *
 * Capabilities belong to a thread, and GLib's pool has one before main()
 * is reached, whose workers would keep them.  So the program runs itself
 * again without: call this first in main(), with what main() was given
 * and before it makes a directory, which would be made twice.
 */
static inline void
clawt_test_obey_file_modes(gchar **argv)
{
    static const guint32 past_modes[] = { CAP_DAC_OVERRIDE,
                                          CAP_DAC_READ_SEARCH };
    struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3,
                                               0 };
    struct __user_cap_data_struct held[_LINUX_CAPABILITY_U32S_3];
    guint32 mask = 0;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(past_modes); i++)
        mask |= CAP_TO_MASK(past_modes[i]);

    /* Both are in the first word. */
    memset(held, 0, sizeof held);
    g_assert_cmpint(syscall(SYS_capget, &header, held), ==, 0);
    if ((held[0].permitted & mask) == 0)
        return;

    for (i = 0; i < G_N_ELEMENTS(past_modes); i++) {
        if (prctl(PR_CAPBSET_READ, past_modes[i], 0, 0, 0) == 1)
            g_assert_cmpint(prctl(PR_CAPBSET_DROP, past_modes[i], 0, 0, 0),
                            ==, 0);
    }
    held[0].effective &= ~mask;
    held[0].permitted &= ~mask;
    held[0].inheritable &= ~mask;
    g_assert_cmpint(syscall(SYS_capset, &header, held), ==, 0);

    execv("/proc/self/exe", argv);
    g_error("could not run this test again without root's way past a "
            "file's mode: %s", g_strerror(errno));
}

/*
 * g_test_init() for a test that starts a daemon: the process gets a home
 * of its own, made under $TMPDIR, inherited by every child it starts and
 * removed at exit.
 *
 * A daemon reads ~/.agents/skills (skills.extra_dirs) and more under
 * $HOME, so a test run with the operator's home passed or failed on
 * their files.  G_TEST_OPTION_ISOLATE_DIRS is no substitute: it gives
 * children HOME=/dev/null and moves XDG_DATA_DIRS away from GIO's schemas.
 *
 * Session directories (VENTURE #213) are off: with them a room's first
 * delivery waits a worker's round trip for its directory, and the suites
 * that check a delivery straight after sending it are about something
 * else.  tests/test-session-dir.c turns them back on.
 */
static inline void
clawt_test_init(int *argc, char ***argv)
{
    gchar **home = clawt_test_home_slot();

    clawt_session_dir_set_off_for_tests(TRUE);

    *home = g_dir_make_tmp("clawt-home-XXXXXX", NULL);
    g_assert_nonnull(*home);
    g_setenv("HOME", *home, TRUE);
    atexit(clawt_test_remove_home);

    g_test_init(argc, argv, NULL);
}
