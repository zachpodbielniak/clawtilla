/*
 * test-descriptors.c - What happens when there are no more open files
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Out of descriptors, the daemon span on a connection it could not
 * accept, and dropped transcript lines it had said were sent (VENTURE
 * #1023).  Each case lowers this process's own limit and puts it back.
 */

#include <clawtilla.h>

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include "clawt-descriptors.h"
#include "clawt-test-util.h"

static struct rlimit usual;

/* No more descriptors than are open now. */
static void
limit_to_now(void)
{
    struct rlimit limit = usual;
    int next = dup(0);

    g_assert_cmpint(next, >=, 0);
    close(next);
    limit.rlim_cur = (rlim_t)next;
    g_assert_cmpint(setrlimit(RLIMIT_NOFILE, &limit), ==, 0);
}

static void
limit_back(void)
{
    g_assert_cmpint(setrlimit(RLIMIT_NOFILE, &usual), ==, 0);
}

static gboolean
on_incoming(GSocketService *service, GSocketConnection *connection,
            GObject *source, gpointer data)
{
    (void)service;
    (void)connection;
    (void)source;

    (*(guint *)data)++;
    return TRUE;
}

/* How many times the loop turned in @usec, not sleeping in between. */
static guint
turns_in(gint64 usec, const guint *until)
{
    gint64 end = g_get_monotonic_time() + usec;
    guint turns = 0;

    while (g_get_monotonic_time() < end && (until == NULL || *until == 0)) {
        if (g_main_context_iteration(NULL, FALSE))
            turns++;
        else
            g_usleep(1000);
    }
    return turns;
}

/* The connection waits its turn, and the loop is not spent on it. */
static void
test_a_shortage_is_waited_out(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-fds-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "s.sock", NULL);
    g_autoptr(GSocketService) service = clawt_accept_service_new();
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    g_autoptr(GSocket) socket = NULL;
    GLogLevelFlags fatal;
    guint seen = 0;
    guint turns;

    g_assert_true(g_socket_listener_add_address(
        G_SOCKET_LISTENER(service), address, G_SOCKET_TYPE_STREAM,
        G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, NULL));
    g_signal_connect(service, "incoming", G_CALLBACK(on_incoming), &seen);
    clawt_accept_start(service, FALSE);

    /* Its own descriptor first: the one that is missing is the server's. */
    socket = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                          G_SOCKET_PROTOCOL_DEFAULT, NULL);
    g_assert_nonnull(socket);
    fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);
    limit_to_now();
    g_assert_true(g_socket_connect(socket, address, NULL, NULL));
    turns = turns_in(500 * 1000, NULL);
    limit_back();

    g_test_message("%u turns", turns);
    g_assert_cmpuint(turns, <, 20);
    g_assert_cmpuint(seen, ==, 0);

    turns_in(10 * G_USEC_PER_SEC, &seen);
    g_log_set_always_fatal(fatal);
    g_assert_cmpuint(seen, ==, 1);

    clawt_accept_stop(service);
    g_socket_listener_close(G_SOCKET_LISTENER(service));
    turns_in(20 * 1000, NULL);
    clawt_test_remove_tree(dir);
}

/* @path once it holds @lines, which nobody has to say anything for. */
static gchar *
lines_in(const gchar *path, guint lines)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    for (;;) {
        g_autofree gchar *text = NULL;

        if (g_file_get_contents(path, &text, NULL, NULL) &&
            clawt_test_count_substrings(text, "\n") >= lines)
            return g_steal_pointer(&text);
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(20 * 1000);
    }
}

static void
say(ClawtRoom *room, const gchar *text)
{
    g_autoptr(ClawtMessage) message = clawt_message_new("r", "user", text);

    clawt_room_append(room, message, NULL);
}

/*
 * What was said is in the transcript once there is room for it, in order;
 * and whoever waits for the writer meanwhile, which is often the daemon's
 * loop, does not wait for the shortage.
 *
 * clawt-test: serial /descriptors/a-transcript-line-waits
 */
static void
test_a_line_waits_for_room(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-fds-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "room.jsonl", NULL);
    g_autofree gchar *text = NULL;
    g_autoptr(ClawtRoom) room = clawt_room_new("r", path);
    static const gchar *const said[] = { "one", "two", "three" };
    GLogLevelFlags fatal;
    gint64 began;
    guint i;

    /* The writer is up, and the directory made, before the shortage. */
    clawt_store_writer_flush();
    fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);

    for (i = 0; i < G_N_ELEMENTS(said); i++) {
        if (i == 1)
            limit_to_now();
        say(room, said[i]);
        g_usleep(150 * 1000);
    }
    g_usleep(400 * 1000);
    began = g_get_monotonic_time();
    clawt_store_writer_flush();
    g_assert_cmpint(g_get_monotonic_time() - began, <, G_USEC_PER_SEC);
    limit_back();
    g_log_set_always_fatal(fatal);

    text = lines_in(path, 3);
    g_assert_cmpint(clawt_test_count_substrings(text, "\n"), ==, 3);
    g_assert_true(strstr(text, "\"one\"") < strstr(text, "\"two\""));
    g_assert_true(strstr(text, "\"two\"") < strstr(text, "\"three\""));

    g_clear_object(&room);
    clawt_test_remove_tree(dir);
}

/* A full disk opens the file, and refuses what is written to it. */
static void
test_a_line_waits_for_the_disk(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-fds-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "room.jsonl", NULL);
    g_autofree gchar *text = NULL;
    g_autoptr(ClawtRoom) room = clawt_room_new("r", path);
    GLogLevelFlags fatal;

    if (!g_file_test("/dev/full", G_FILE_TEST_EXISTS)) {
        g_test_skip("no /dev/full");
        clawt_test_remove_tree(dir);
        return;
    }

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);
    g_assert_cmpint(symlink("/dev/full", path), ==, 0);
    say(room, "one");
    say(room, "two");
    clawt_store_writer_flush();
    g_assert_cmpint(g_unlink(path), ==, 0);
    g_log_set_always_fatal(fatal);

    text = lines_in(path, 2);
    g_assert_true(strstr(text, "\"one\"") < strstr(text, "\"two\""));

    g_clear_object(&room);
    clawt_test_remove_tree(dir);
}

/* A deleted conversation is not brought back by a line that waited. */
static void
test_a_deleted_room_stays_deleted(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-fds-XXXXXX", NULL);
    g_autoptr(ClawtRoomManager) rooms = clawt_room_manager_new(dir);
    g_autofree gchar *path = NULL;
    ClawtRoom *room;
    GLogLevelFlags fatal;

    room = clawt_room_manager_get_direct(rooms, "user", "a");
    path = clawt_room_manager_get_transcript_path(rooms,
                                                  clawt_room_get_id(room));
    fatal = g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);
    say(room, "one");
    clawt_store_writer_flush();
    limit_to_now();
    say(room, "two");
    clawt_store_writer_flush();
    g_assert_true(clawt_room_manager_forget(rooms, clawt_room_get_id(room)));
    clawt_store_writer_flush();
    limit_back();
    g_log_set_always_fatal(fatal);

    /* The next try, and one more behind it. */
    clawt_room_manager_flush(rooms);
    g_usleep(400 * 1000);
    clawt_room_manager_flush(rooms);
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

    g_clear_object(&rooms);
    clawt_test_remove_tree(dir);
}

static void
child_setup(gpointer data)
{
    (void)data;
    clawt_descriptors_restore();
}

/* Raised for this process, and not for what it starts. */
static void
test_raised_for_the_daemon_alone(void)
{
    struct rlimit low = usual;
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    g_autoptr(GSubprocess) child = NULL;
    g_autofree gchar *out = NULL;
    guint now;

    if (usual.rlim_max < 1024) {
        g_test_skip("the hard limit leaves nothing to raise");
        return;
    }

    low.rlim_cur = 512;
    g_assert_cmpint(setrlimit(RLIMIT_NOFILE, &low), ==, 0);
    g_assert_true(clawt_descriptors_scarce(512 - 10));
    g_assert_false(clawt_descriptors_scarce(100));

    now = clawt_descriptors_raise();
    g_assert_cmpuint(now, ==, MIN(usual.rlim_max,
                                  (rlim_t)CLAWT_DESCRIPTORS_WANTED));
    g_assert_false(clawt_descriptors_scarce(512 - 10));

    launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE);
    g_subprocess_launcher_set_child_setup(launcher, child_setup, NULL, NULL);
    child = g_subprocess_launcher_spawn(launcher, NULL, "sh", "-c",
                                        "ulimit -Sn", NULL);
    g_assert_nonnull(child);
    g_assert_true(g_subprocess_communicate_utf8(child, NULL, NULL, &out,
                                                NULL, NULL));
    g_assert_cmpstr(g_strstrip(out), ==, "512");
    limit_back();
}

int
main(int argc, char **argv)
{
    clawt_test_init(&argc, &argv);
    g_assert_cmpint(getrlimit(RLIMIT_NOFILE, &usual), ==, 0);

    g_test_add_func("/descriptors/accept-waits-out-a-shortage",
                    test_a_shortage_is_waited_out);
    g_test_add_func("/descriptors/a-transcript-line-waits",
                    test_a_line_waits_for_room);
    g_test_add_func("/descriptors/a-transcript-line-waits-for-the-disk",
                    test_a_line_waits_for_the_disk);
    g_test_add_func("/descriptors/a-deleted-room-stays-deleted",
                    test_a_deleted_room_stays_deleted);
    g_test_add_func("/descriptors/raised-for-the-daemon-alone",
                    test_raised_for_the_daemon_alone);

    return g_test_run();
}
