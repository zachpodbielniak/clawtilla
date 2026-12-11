/*
 * test-sd-notify.c - The sd_notify helper on its own
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Where the datagrams go: nowhere without $NOTIFY_SOCKET, and to the
 * abstract namespace when it starts with "@".  The daemon's use of it is
 * test-daemon-notify.c.
 */

#include "core/clawt-sd-notify.h"

#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* Runs @context for @usec. */
static void
pump(GMainContext *context, gint64 usec)
{
    gint64 until = g_get_monotonic_time() + usec;

    while (g_get_monotonic_time() < until) {
        g_main_context_iteration(context, FALSE);
        g_usleep(1000);
    }
}

/* GTest makes any warning fatal, so reaching the end is the assertion. */
static void
test_unset_is_silent(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    ClawtSdNotify *notify;

    g_unsetenv("NOTIFY_SOCKET");
    g_setenv("WATCHDOG_USEC", "2000", TRUE);

    notify = clawt_sd_notify_new();
    g_assert_nonnull(notify);
    clawt_sd_notify_extend_start(notify);
    clawt_sd_notify_ready(notify, context);
    /* No watchdog source was attached: nothing is ever pending. */
    g_usleep(10 * 1000);
    g_assert_false(g_main_context_pending(context));
    clawt_sd_notify_stopping(notify);
    clawt_sd_notify_free(notify);

    /* And a daemon that never made one. */
    clawt_sd_notify_ready(NULL, context);
    clawt_sd_notify_extend_start(NULL);
    clawt_sd_notify_stopping(NULL);
    clawt_sd_notify_free(NULL);
}

/* A bound abstract socket and the "@..." name that reaches it. */
static gint
bind_abstract(gchar **name_out)
{
    g_autofree gchar *name = g_strdup_printf("@clawt-test-notify-%d-%u",
                                             (gint)getpid(), g_random_int());
    struct sockaddr_un address = { 0 };
    gsize len = strlen(name);
    gint fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    g_assert_cmpint(fd, >=, 0);
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path + 1, name + 1, len - 1);
    g_assert_cmpint(bind(fd, (struct sockaddr *)&address,
                         (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                     len)), ==, 0);
    *name_out = g_steal_pointer(&name);

    return fd;
}

static void
assert_receives(gint fd, const gchar *expected)
{
    gchar buffer[128];
    gssize n = recv(fd, buffer, sizeof buffer - 1, MSG_DONTWAIT);

    g_assert_cmpint(n, >=, 0);
    buffer[n] = '\0';
    g_assert_cmpstr(buffer, ==, expected);
}

static void
test_abstract_address(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtSdNotify) notify = NULL;
    g_autofree gchar *name = NULL;
    gint fd = bind_abstract(&name);

    g_setenv("NOTIFY_SOCKET", name, TRUE);
    g_unsetenv("WATCHDOG_USEC");
    notify = clawt_sd_notify_new();

    clawt_sd_notify_extend_start(notify);
    assert_receives(fd, "EXTEND_TIMEOUT_USEC=300000000");
    clawt_sd_notify_ready(notify, context);
    assert_receives(fd, "READY=1");
    /* Once only, and no more extensions after it. */
    clawt_sd_notify_ready(notify, context);
    clawt_sd_notify_extend_start(notify);
    clawt_sd_notify_stopping(notify);
    assert_receives(fd, "STOPPING=1");

    close(fd);
}

/* A watchdog meant for another process is not ours to feed. */
static void
test_watchdog_for_another_pid(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtSdNotify) notify = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *other = g_strdup_printf("%d", (gint)getpid() + 1);
    gchar buffer[16];
    gint fd = bind_abstract(&name);

    g_setenv("NOTIFY_SOCKET", name, TRUE);
    g_setenv("WATCHDOG_USEC", "2000", TRUE);
    g_setenv("WATCHDOG_PID", other, TRUE);
    notify = clawt_sd_notify_new();
    g_assert_null(g_getenv("WATCHDOG_PID"));

    clawt_sd_notify_ready(notify, context);
    assert_receives(fd, "READY=1");
    pump(context, 20 * 1000);
    g_assert_cmpint(recv(fd, buffer, sizeof buffer, MSG_DONTWAIT), <, 0);

    close(fd);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/sd-notify/unset-is-silent", test_unset_is_silent);
    g_test_add_func("/sd-notify/abstract-address", test_abstract_address);
    g_test_add_func("/sd-notify/watchdog-other-pid",
                    test_watchdog_for_another_pid);

    return g_test_run();
}
