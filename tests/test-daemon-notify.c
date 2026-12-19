/*
 * test-daemon-notify.c - READY=1, the watchdog and STOPPING=1
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The test plays systemd: it binds a datagram socket, names it in
 * $NOTIFY_SOCKET and runs the real daemon with clawt_daemon_run().  The
 * receiving source sits on the daemon's own context, so everything is
 * one thread and the order of the datagrams is the order of events.
 *
 * Every wait ends on a count, with a generous deadline behind it: gates
 * run on a loaded machine, where a 100 ms timer is only roughly that.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"

#include <glib-unix.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define DEADLINE_SECONDS (30)
#define BLOCK_USEC       (700 * 1000)

typedef struct {
    gchar        *dir;
    GMainContext *context;
    ClawtDaemon  *daemon;
    gint          fd;

    guint         ready;
    guint         pings;
    guint         stopping;
    guint         pings_before_ready;
    guint         pings_after_stopping;
    guint         agents_up_at_ready;
    guint         agents_up_most;
    guint         want_up;    /* agents to see running before quitting */
    guint         extends_before_ready;
    gint64        ready_at;
    gint64        last_ping_at;

    /* The blocking case. */
    gboolean      block;
    gboolean      blocked;
    guint         pings_during_block;
    guint         pings_at_unblock;

    gboolean      timed_out;
} Fixture;

static guint
started_count(ClawtDaemon *daemon)
{
    GPtrArray *agents = clawt_agent_manager_list(
        clawt_daemon_get_agents(daemon));
    guint started = 0;
    guint i;

    for (i = 0; agents != NULL && i < agents->len; i++)
        if (clawt_agent_get_state(g_ptr_array_index(agents, i)) !=
            CLAWT_AGENT_STATE_STOPPED)
            started++;

    return started;
}

/* Reads one waiting datagram and counts it.  FALSE when there is none. */
static gboolean
receive_one(Fixture *f)
{
    gchar buffer[256];
    gssize n = recv(f->fd, buffer, sizeof buffer - 1, MSG_DONTWAIT);

    if (n < 0)
        return FALSE;

    buffer[n] = '\0';

    if (g_str_equal(buffer, "READY=1")) {
        f->ready++;
        f->ready_at = g_get_monotonic_time();
        f->agents_up_at_ready = started_count(f->daemon);
    } else if (g_str_has_prefix(buffer, "EXTEND_TIMEOUT_USEC=")) {
        if (f->ready == 0)
            f->extends_before_ready++;
    } else if (g_str_equal(buffer, "WATCHDOG=1")) {
        f->pings++;
        f->agents_up_most = MAX(f->agents_up_most,
                                started_count(f->daemon));
        f->last_ping_at = g_get_monotonic_time();

        if (f->ready == 0)
            f->pings_before_ready++;
        if (f->stopping > 0)
            f->pings_after_stopping++;
    } else if (g_str_equal(buffer, "STOPPING=1")) {
        f->stopping++;
    }

    return TRUE;
}

/*
 * Holds the loop for several watchdog intervals.  Whatever is queued is
 * read first, so anything found afterwards was sent while it was held.
 */
static void
block_the_loop(Fixture *f)
{
    guint before;

    while (receive_one(f))
        ;

    before = f->pings;
    g_usleep(BLOCK_USEC);

    while (receive_one(f))
        ;

    f->pings_during_block = f->pings - before;
    f->pings_at_unblock = f->pings;
    f->blocked = TRUE;
}

static gboolean
on_datagram(gint fd, GIOCondition condition, gpointer user_data)
{
    Fixture *f = user_data;

    (void)fd;
    (void)condition;

    while (receive_one(f))
        ;

    if (f->block && !f->blocked && f->pings >= 2)
        block_the_loop(f);

    if ((!f->block && f->pings >= 5 && f->agents_up_most >= f->want_up) ||
        (f->blocked && f->pings >= f->pings_at_unblock + 3))
        clawt_daemon_quit(f->daemon);

    return G_SOURCE_CONTINUE;
}

static gboolean
on_deadline(gpointer user_data)
{
    Fixture *f = user_data;

    f->timed_out = TRUE;
    clawt_daemon_quit(f->daemon);

    return G_SOURCE_REMOVE;
}

/* Runs a daemon, with @agents appended to its configuration, to the end. */
static void
run_daemon(Fixture *f, const gchar *agents)
{
    g_autofree gchar *config = NULL;
    g_autofree gchar *socket_path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autoptr(GSource) receiver = NULL;
    g_autoptr(GSource) deadline = NULL;
    g_autoptr(GError) error = NULL;
    struct sockaddr_un address = { 0 };

    f->dir = g_dir_make_tmp("clawt-notify-XXXXXX", &error);
    g_assert_no_error(error);

    socket_path = g_build_filename(f->dir, "notify.sock", NULL);
    address.sun_family = AF_UNIX;
    g_strlcpy(address.sun_path, socket_path, sizeof address.sun_path);
    f->fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    g_assert_cmpint(f->fd, >=, 0);
    g_assert_cmpint(bind(f->fd, (struct sockaddr *)&address,
                         sizeof address), ==, 0);

    config = g_build_filename(f->dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
        "  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n%s",
        f->dir, f->dir, f->dir, f->dir, agents);
    g_assert_true(g_file_set_contents(config, yaml, -1, &error));

    g_setenv("NOTIFY_SOCKET", socket_path, TRUE);
    g_setenv("WATCHDOG_USEC", "200000", TRUE);
    g_unsetenv("WATCHDOG_PID");

    f->context = g_main_context_new();
    f->daemon = clawt_daemon_new(config, f->context);

    receiver = g_unix_fd_source_new(f->fd, G_IO_IN);
    g_source_set_callback(receiver, G_SOURCE_FUNC(on_datagram), f, NULL);
    g_source_attach(receiver, f->context);

    deadline = g_timeout_source_new_seconds(DEADLINE_SECONDS);
    g_source_set_callback(deadline, on_deadline, f, NULL);
    g_source_attach(deadline, f->context);

    g_assert_cmpint(clawt_daemon_run(f->daemon), ==, 0);

    /* STOPPING=1 was sent after the loop's last iteration. */
    while (receive_one(f))
        ;

    g_source_destroy(receiver);
    g_source_destroy(deadline);
}

static void
fixture_clear(Fixture *f)
{
    g_clear_object(&f->daemon);

    while (g_main_context_iteration(f->context, FALSE))
        ;

    g_clear_pointer(&f->context, g_main_context_unref);
    close(f->fd);
    clawt_test_remove_tree(f->dir);
    g_free(f->dir);
    g_unsetenv("NOTIFY_SOCKET");
    g_unsetenv("WATCHDOG_USEC");
}

static void
test_ready_once_then_pings_then_stopping(void)
{
    Fixture f = { 0 };

    run_daemon(&f, "");

    g_assert_false(f.timed_out);
    g_assert_cmpuint(f.ready, ==, 1);
    g_assert_cmpuint(f.pings_before_ready, ==, 0);
    g_assert_cmpuint(f.pings, >=, 5);
    /* Five pings 100 ms apart cannot have arrived much sooner. */
    g_assert_cmpint(f.last_ping_at - f.ready_at, >=, 350 * 1000);
    g_assert_cmpuint(f.stopping, ==, 1);
    g_assert_cmpuint(f.pings_after_stopping, ==, 0);

    /* Taken out of the environment, so no child inherits it. */
    g_assert_null(g_getenv("NOTIFY_SOCKET"));

    fixture_clear(&f);
}

/*
 * READY=1 says the daemon serves, and the fleet comes up after it
 * (VENTURE #718).  It used to wait for the last autostart agent, so a
 * fleet's start held the unit in `activating` -- 37 minutes on one --
 * with no watchdog armed.  And systemd was told the start was moving
 * while the fleet's files were read, before READY.
 */
static void
test_ready_before_agents_started(void)
{
    Fixture f = { 0 };
    g_autofree gchar *fake =
        g_build_filename(CLAWT_TEST_FIXTURES, "fake-libreclaw", NULL);
    g_autofree gchar *agents = g_strdup_printf(
        "  libreclaw_binary: \"%s\"\n"
        "agents:\n"
        "  - id: one\n    env:\n      FAKE_LIBRECLAW_SLEEP: \"30\"\n"
        "    runtime:\n      autostart: true\n"
        "  - id: two\n    env:\n      FAKE_LIBRECLAW_SLEEP: \"30\"\n"
        "    runtime:\n      autostart: true\n",
        fake);

    f.want_up = 2;
    run_daemon(&f, agents);

    g_assert_false(f.timed_out);
    g_assert_cmpuint(f.ready, ==, 1);
    g_assert_cmpuint(f.agents_up_at_ready, ==, 0);
    g_assert_cmpuint(f.agents_up_most, ==, 2);
    g_assert_cmpuint(f.extends_before_ready, >=, 1);

    fixture_clear(&f);
}

static void
test_no_ping_while_the_loop_is_blocked(void)
{
    Fixture f = { 0 };

    f.block = TRUE;
    run_daemon(&f, "");

    g_assert_false(f.timed_out);
    g_assert_true(f.blocked);
    g_assert_cmpuint(f.pings_during_block, ==, 0);
    g_assert_cmpuint(f.pings, >=, f.pings_at_unblock + 3);

    fixture_clear(&f);
}

/* The unit the CLI prints for a configuration containing @daemon_keys. */
static gchar *
generate_unit(const gchar *daemon_keys)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-unit-XXXXXX", &error);
    g_autofree gchar *config = g_build_filename(dir, "config.yaml", NULL);
    g_autofree gchar *yaml = g_strdup_printf("daemon:\n  tailscale: false\n%s",
                                             daemon_keys);
    g_autoptr(GSubprocess) process = NULL;
    gchar *out = NULL;

    g_assert_true(g_file_set_contents(config, yaml, -1, &error));
    process = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, &error,
                               BUILD_OUTDIR "/clawtilla", "--config", config,
                               "--generate-systemd-service", NULL);
    g_assert_no_error(error);
    g_assert_true(g_subprocess_communicate_utf8(process, NULL, NULL, &out,
                                                NULL, &error));
    g_assert_true(g_subprocess_get_successful(process));
    clawt_test_remove_tree(dir);

    return out;
}

static void
test_generated_unit(void)
{
    g_autofree gchar *by_default = generate_unit("");
    g_autofree gchar *changed = generate_unit("  watchdog_seconds: 90\n");

    g_assert_nonnull(strstr(by_default, "\nType=notify\n"));
    g_assert_nonnull(strstr(by_default, "\nNotifyAccess=main\n"));
    g_assert_nonnull(strstr(by_default, "\nWatchdogSec=60\n"));
    g_assert_nonnull(strstr(changed, "\nWatchdogSec=90\n"));
}

int
main(int argc, char **argv)
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/daemon-notify/ready-pings-stopping",
                    test_ready_once_then_pings_then_stopping);
    g_test_add_func("/daemon-notify/ready-before-agents",
                    test_ready_before_agents_started);
    g_test_add_func("/daemon-notify/blocked-loop",
                    test_no_ping_while_the_loop_is_blocked);
    g_test_add_func("/daemon-notify/generated-unit", test_generated_unit);

    return g_test_run();
}
