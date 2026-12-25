/*
 * test-agent-start-io.c - Starting and stopping an agent keeps the loop turning
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent start used to wait on five things on the daemon's main
 * context, and a stop on a sixth:
 *
 *  - its own IPC socket's bind (and the connect probe of a stale path);
 *  - the exchange's directories and the cap's walk of it;
 *  - the operator profile, read for the persona's USER.org region;
 *  - realpath() of its host computer's root, grants and mount sources;
 *  - the connect() that asks whether gowl is answering;
 *  - and a stop's 50 ms g_usleep() between polls for the child's exit.
 *
 * And then the process itself (VENTURE #599): libreclaw looked up on
 * PATH with access(2), and the fork, both on the main context -- for an
 * ordinary start and for the restart policy's, which runs from a timer
 * on the same loop.  access(2) and fork(2) are held the same way, and a
 * stop made while a start is still on its way must still leave nothing
 * running.
 *
 * And the daemon's own start (VENTURE #718): it read every agent's
 * mailbox and memory store, and every project's month from every
 * agent's ledger, on the main thread before it served anything -- on a
 * disk where each SQLite open waited seconds, longer than systemd's
 * start timeout.  The mailbox's open(2) and the ledger scan are held and
 * must not be on the main thread, and the fleet's files are opened side
 * by side.  So are tasks.db and revisions.db, which were left on the
 * main thread after that (VENTURE #726).
 *
 * Each is made slow here by interposing the call it ends in -- bind(2),
 * mkdir(2), open(2), realpath(3), connect(2) -- for the test's own paths
 * only, so the code under test is untouched.  Every case asserts two
 * things: that a 50 ms timer on the main context kept firing while the
 * slow call was held (no gap anywhere near the delay), and that the
 * slow call was never made on the main thread at all, which does not
 * depend on the clock.  The stop counts the main thread's nanosleep(2)s
 * instead: a wait that iterates the loop waits in poll(2), never there.
 *
 * The bounds on gaps are wall-clock, which a loaded machine breaks, so
 * the whole binary runs alone after the parallel run (VENTURE #426).
 *
 * clawt-test: serial
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <clawtilla.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"
#include "usage/clawt-usage-private.h"

/* ── Slow calls ──────────────────────────────────────────────────── */

typedef enum {
    SLOW_BIND,
    SLOW_MKDIR,
    SLOW_OPEN,
    SLOW_REALPATH,
    SLOW_CONNECT,
    SLOW_ACCESS,
    SLOW_FORK,
    SLOW_KINDS
} SlowKind;

/*
 * One kind of call held: those whose path starts with @match (for open,
 * ends with it) sleep @delay_ms and are counted, and the ones made on
 * the main thread counted again.
 */
typedef struct {
    gchar *match;      /* under slow_lock */
    gint   delay_ms;   /* under slow_lock */
    gint   calls;      /* atomic */
    gint   main_calls; /* atomic */
    gint   in_flight;  /* atomic: held right now */
    gint   most;       /* atomic: the most held at once */
} Slow;

static GMutex slow_lock;
static Slow slow[SLOW_KINDS];
static pid_t main_tid;
static gint main_sleeps;          /* atomic: nanosleep on the main thread */
static gint counting_sleeps;      /* atomic */

/*
 * Set in a forked child, which has this process's memory and none of its
 * other threads: one that held slow_lock at the fork will never let go of
 * it there.  GLib's child opens /dev/null before it execs, so it came
 * through here, waited for ever, and was found running after the last test
 * once in a few hundred runs.
 */
static volatile gboolean forked_child;

static gboolean
on_main_thread(void)
{
    return (pid_t)syscall(SYS_gettid) == main_tid;
}

static void
maybe_slow(SlowKind kind, const gchar *path)
{
    gboolean match = FALSE;
    gint delay = 0;

    if (path == NULL || forked_child)
        return;

    g_mutex_lock(&slow_lock);
    /* For open, @match may name several suffixes, split by '|'. */
    if (slow[kind].match != NULL && kind == SLOW_OPEN) {
        g_auto(GStrv) suffixes = g_strsplit(slow[kind].match, "|", -1);
        guint i;

        for (i = 0; suffixes[i] != NULL && !match; i++)
            match = g_str_has_suffix(path, suffixes[i]);
    } else if (slow[kind].match != NULL) {
        match = g_str_has_prefix(path, slow[kind].match);
    }
    delay = slow[kind].delay_ms;
    g_mutex_unlock(&slow_lock);

    if (!match)
        return;

    g_atomic_int_inc(&slow[kind].calls);
    if (on_main_thread())
        g_atomic_int_inc(&slow[kind].main_calls);

    if (delay > 0) {
        gint now = g_atomic_int_add(&slow[kind].in_flight, 1) + 1;
        gint most = g_atomic_int_get(&slow[kind].most);

        while (now > most &&
               !g_atomic_int_compare_and_exchange(&slow[kind].most, most, now))
            most = g_atomic_int_get(&slow[kind].most);

        g_usleep((gulong)delay * 1000);
        g_atomic_int_add(&slow[kind].in_flight, -1);
    }
}

static void
slow_arm(SlowKind kind, const gchar *match, gint delay_ms)
{
    g_mutex_lock(&slow_lock);
    g_free(slow[kind].match);
    slow[kind].match = g_strdup(match);
    slow[kind].delay_ms = delay_ms;
    g_mutex_unlock(&slow_lock);
    g_atomic_int_set(&slow[kind].calls, 0);
    g_atomic_int_set(&slow[kind].main_calls, 0);
    g_atomic_int_set(&slow[kind].most, 0);
}

static void
slow_disarm_all(void)
{
    guint i;

    for (i = 0; i < SLOW_KINDS; i++)
        slow_arm((SlowKind)i, NULL, 0);
}

static const gchar *
unix_path(const struct sockaddr *addr, socklen_t len)
{
    if (addr == NULL || addr->sa_family != AF_UNIX ||
        len <= (socklen_t)offsetof(struct sockaddr_un, sun_path))
        return NULL;

    return ((const struct sockaddr_un *)addr)->sun_path;
}

int
bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    static int (*real)(int, const struct sockaddr *, socklen_t) = NULL;

    if (real == NULL)
        real = (int (*)(int, const struct sockaddr *, socklen_t))
            dlsym(RTLD_NEXT, "bind");

    maybe_slow(SLOW_BIND, unix_path(addr, len));

    return real(fd, addr, len);
}

int
connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    static int (*real)(int, const struct sockaddr *, socklen_t) = NULL;

    if (real == NULL)
        real = (int (*)(int, const struct sockaddr *, socklen_t))
            dlsym(RTLD_NEXT, "connect");

    maybe_slow(SLOW_CONNECT, unix_path(addr, len));

    return real(fd, addr, len);
}

int
mkdir(const char *path, mode_t mode)
{
    static int (*real)(const char *, mode_t) = NULL;

    if (real == NULL)
        real = (int (*)(const char *, mode_t))dlsym(RTLD_NEXT, "mkdir");

    maybe_slow(SLOW_MKDIR, path);

    return real(path, mode);
}

char *
realpath(const char *path, char *resolved)
{
    static char *(*real)(const char *, char *) = NULL;

    if (real == NULL)
        real = (char *(*)(const char *, char *))dlsym(RTLD_NEXT, "realpath");

    maybe_slow(SLOW_REALPATH, path);

    return real(path, resolved);
}

/* open(2) and its 64-bit name: GLib and sqlite may reach for either. */
typedef int (*OpenFunc)(const char *, int, ...);

static OpenFunc real_open;
static OpenFunc real_open64;

/* Before main(), so that no forked child has to ask the loader. */
static void __attribute__((constructor))
find_real_open(void)
{
    real_open = (OpenFunc)dlsym(RTLD_NEXT, "open");
    real_open64 = (OpenFunc)dlsym(RTLD_NEXT, "open64");
}

static int
open_through(const char *name, const char *path, int flags, mode_t mode)
{
    gboolean wide = strcmp(name, "open64") == 0;
    OpenFunc real = wide ? real_open64 : real_open;

    /* Another constructor may open a file before ours has run. */
    if (real == NULL)
        real = (OpenFunc)dlsym(RTLD_NEXT, name);

    maybe_slow(SLOW_OPEN, path);

    return real(path, flags, mode);
}

static gboolean
open_takes_mode(int flags)
{
    return (flags & O_CREAT) != 0 || (flags & O_TMPFILE) == O_TMPFILE;
}

int
open(const char *path, int flags, ...)
{
    mode_t mode = 0;

    if (open_takes_mode(flags)) {
        va_list args;

        va_start(args, flags);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }

    return open_through("open", path, flags, mode);
}

int
open64(const char *path, int flags, ...)
{
    mode_t mode = 0;

    if (open_takes_mode(flags)) {
        va_list args;

        va_start(args, flags);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }

    return open_through("open64", path, flags, mode);
}

int
access(const char *path, int mode)
{
    static int (*real)(const char *, int) = NULL;

    if (real == NULL)
        real = (int (*)(const char *, int))dlsym(RTLD_NEXT, "access");

    maybe_slow(SLOW_ACCESS, path);

    return real(path, mode);
}

static pid_t
fork_unheld(void)
{
    static pid_t (*real)(void) = NULL;
    pid_t pid;

    if (real == NULL)
        real = (pid_t (*)(void))dlsym(RTLD_NEXT, "fork");

    pid = real();
    if (pid == 0)
        forked_child = TRUE;
    return pid;
}

/*
 * Every fork while armed: a fork has no path, so the match is "" and
 * anything matches it.  Held in the parent, before the child exists.
 */
pid_t
fork(void)
{
    maybe_slow(SLOW_FORK, "");

    return fork_unheld();
}

/* g_usleep() is nanosleep(2); a loop waiting in GLib is in poll(2). */
int
nanosleep(const struct timespec *request, struct timespec *remaining)
{
    static int (*real)(const struct timespec *, struct timespec *) = NULL;

    if (real == NULL)
        real = (int (*)(const struct timespec *, struct timespec *))
            dlsym(RTLD_NEXT, "nanosleep");

    if (g_atomic_int_get(&counting_sleeps) && on_main_thread())
        g_atomic_int_inc(&main_sleeps);

    return real(request, remaining);
}

/* ── A main loop that keeps turning ──────────────────────────────── */

typedef struct {
    guint    ticks;
    gint64   last;
    gint64   longest_gap;
    GSource *source;
} Ticker;

static gboolean
on_tick(gpointer user_data)
{
    Ticker *ticker = user_data;
    gint64 now = g_get_monotonic_time();

    if (now - ticker->last > ticker->longest_gap)
        ticker->longest_gap = now - ticker->last;
    ticker->last = now;
    ticker->ticks++;

    return G_SOURCE_CONTINUE;
}

static void
ticker_start(Ticker *ticker, GMainContext *context)
{
    memset(ticker, 0, sizeof(*ticker));
    ticker->last = g_get_monotonic_time();
    ticker->source = g_timeout_source_new(50);
    g_source_set_callback(ticker->source, on_tick, ticker, NULL);
    g_source_attach(ticker->source, context);
}

static void
ticker_stop(Ticker *ticker)
{
    g_source_destroy(ticker->source);
    g_clear_pointer(&ticker->source, g_source_unref);
}

/* ── A daemon ────────────────────────────────────────────────────── */

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    ClawtDaemon  *daemon;
    GMainContext *context;
    gboolean      started;
    gboolean      failed;

    /*
     * Set before fixture_setup(): libreclaw is found on PATH rather than
     * named in the config, and the runtime block gets @runtime's lines
     * (indented six spaces) instead of `restart: never`.
     */
    gboolean      on_path;
    const gchar  *runtime;
    gchar        *old_path;
} Fixture;

/*
 * A daemon with one stopped agent, `worker`, on the fake libreclaw.
 * @computer is its `computer:` block's contents and @env extra `env:`
 * entries, both indented six spaces.
 */
static void
fixture_setup(Fixture *fixture, const gchar *computer, const gchar *env)
{
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *binary = g_build_filename(CLAWT_TEST_FIXTURES,
                                                "fake-libreclaw", NULL);
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-startio-XXXXXX", NULL);
    g_assert_nonnull(fixture->dir);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);

    /*
     * A directory of its own at the front of PATH, holding the fake as
     * `libreclaw`: the lookup's access(2) calls are then the test's to
     * hold.  Nothing beside the test binary or in its build tree is
     * called libreclaw, so PATH is where the lookup ends up.
     */
    if (fixture->on_path) {
        g_autofree gchar *bin = g_build_filename(fixture->dir, "bin", NULL);
        g_autofree gchar *link = g_build_filename(bin, "libreclaw", NULL);
        g_autofree gchar *path = NULL;

        g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);
        g_assert_cmpint(symlink(binary, link), ==, 0);
        fixture->old_path = g_strdup(g_getenv("PATH"));
        path = g_strdup_printf("%s:%s", bin,
                               fixture->old_path != NULL
                                   ? fixture->old_path : "/usr/bin:/bin");
        g_setenv("PATH", path, TRUE);
    }

    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "  exchange_dir: \"%s/exchange\"\n"
        "%s%s%s"
        "memories:\n"
        "  operator_profile: true\n"
        "agents:\n"
        "  - id: worker\n"
        "    env:\n"
        "      FAKE_LIBRECLAW_SLEEP: \"60\"\n"
        "%s"
        "    runtime:\n"
        "      autostart: false\n"
        "%s"
        "    computer:\n"
        "%s",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        fixture->dir, fixture->dir, fixture->dir,
        fixture->on_path ? "" : "  libreclaw_binary: \"",
        fixture->on_path ? "" : binary,
        fixture->on_path ? "" : "\"\n",
        env != NULL ? env : "",
        fixture->runtime != NULL ? fixture->runtime
                                 : "      restart: never\n",
        computer);

    g_file_set_contents(fixture->config_path, yaml, -1, &error);
    g_assert_no_error(error);

    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);
    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);
    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);
    clawt_daemon_render_flush(fixture->daemon);
}

static void
fixture_teardown(Fixture *fixture)
{
    slow_disarm_all();
    g_atomic_int_set(&counting_sleeps, 0);

    if (fixture->daemon != NULL) {
        clawt_daemon_stop(fixture->daemon);
        clawt_test_daemon_stopped();
        g_clear_object(&fixture->daemon);
    }

    while (g_main_context_iteration(fixture->context, FALSE))
        ;
    g_main_context_pop_thread_default(fixture->context);
    g_main_context_unref(fixture->context);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
    g_free(fixture->config_path);

    if (fixture->on_path) {
        if (fixture->old_path != NULL)
            g_setenv("PATH", fixture->old_path, TRUE);
        else
            g_unsetenv("PATH");
        g_clear_pointer(&fixture->old_path, g_free);
    }
}

static void
on_started(ClawtDaemon  *daemon,
           const gchar  *agent_id,
           const GError *error,
           gpointer      user_data)
{
    Fixture *fixture = user_data;

    (void)daemon;
    (void)agent_id;

    if (error != NULL)
        g_test_message("the start failed: %s", error->message);
    fixture->failed = error != NULL;
    fixture->started = TRUE;
}

/*
 * The agent started the way an `agent start` frame starts it, with the
 * 50 ms ticker running throughout; waited for inside GLib.
 */
static void
start_worker(Fixture *fixture, Ticker *ticker)
{
    gint64 deadline;

    fixture->started = FALSE;
    fixture->failed = FALSE;

    ticker_start(ticker, fixture->context);
    clawt_daemon_start_agent_then(fixture->daemon, "worker", on_started,
                                  fixture, NULL);

    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (!fixture->started) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture->context, TRUE);
    }
    ticker_stop(ticker);

    g_assert_false(fixture->failed);
    g_test_message("started: %u ticks, longest gap %" G_GINT64_FORMAT " ms",
                   ticker->ticks, ticker->longest_gap / 1000);
}

static gchar *
workspace_file(Fixture *fixture, const gchar *name)
{
    return g_build_filename(fixture->dir, "agents", "worker", name, NULL);
}

/* How long each slow call is held. */
#define HELD_MS (500)

/*
 * The longest gap a loop that never waited on a held call can show: a
 * held call on the loop is a gap of at least HELD_MS.
 */
#define LOOP_GAP_MAX_USEC (G_USEC_PER_SEC / 4)

#define HOST_COMPUTER \
    "      type: host\n" \
    "      host:\n" \
    "        confirm_host_control: true\n"

/* ── 1. The agent's own socket ───────────────────────────────────── */

static void
test_socket_bind(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    g_autofree gchar *scope = NULL;
    const gchar *served;

    fixture_setup(&fixture, "      type: none\n", NULL);

    scope = g_build_filename(fixture.dir, "agent-sockets", NULL);
    slow_arm(SLOW_BIND, scope, HELD_MS);

    start_worker(&fixture, &ticker);

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_BIND].calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_BIND].main_calls), ==, 0);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    /* And served: the socket bound on the worker was adopted. */
    served = clawt_ipc_server_get_agent_socket(
        clawt_daemon_get_ipc_server(fixture.daemon), "worker");
    g_assert_nonnull(served);
    g_assert_true(g_str_has_prefix(served, scope));
    g_assert_true(g_file_test(served, G_FILE_TEST_EXISTS));

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    g_assert_false(g_file_test(served, G_FILE_TEST_EXISTS));
    fixture_teardown(&fixture);
}

/* ── 2. The exchange ─────────────────────────────────────────────── */

static void
test_exchange_prepare(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    g_autofree gchar *scope = NULL;
    g_autofree gchar *own = NULL;

    fixture_setup(&fixture, HOST_COMPUTER, NULL);

    /* the root, shared/ and the agent's own: each mkdir held */
    scope = g_build_filename(fixture.dir, "exchange", NULL);
    slow_arm(SLOW_MKDIR, scope, HELD_MS);

    start_worker(&fixture, &ticker);

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_MKDIR].calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_MKDIR].main_calls), ==, 0);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    own = g_build_filename(scope, "worker", NULL);
    g_assert_true(g_file_test(own, G_FILE_TEST_IS_DIR));

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    fixture_teardown(&fixture);
}

/* ── 3. The operator profile ─────────────────────────────────────── */

static void
test_operator_profile(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    g_autofree gchar *profile = NULL;
    g_autofree gchar *user_org = NULL;
    g_autofree gchar *text = NULL;

    fixture_setup(&fixture, "      type: none\n", NULL);

    profile = g_build_filename(fixture.dir, "state", "OPERATOR.org", NULL);
    g_assert_true(g_file_set_contents(profile,
                                      "Prefers YAML to everything.\n", -1,
                                      NULL));

    slow_arm(SLOW_OPEN, "/OPERATOR.org", HELD_MS);

    start_worker(&fixture, &ticker);

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_OPEN].calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_OPEN].main_calls), ==, 0);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    /* Read on the worker, and still written into the persona. */
    user_org = workspace_file(&fixture, "USER.org");
    g_assert_true(g_file_get_contents(user_org, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "Prefers YAML to everything."));

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    fixture_teardown(&fixture);
}

/* ── 4. The computer's paths ─────────────────────────────────────── */

static void
test_path_probes(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    g_autofree gchar *outside = g_dir_make_tmp("clawt-startio-XXXXXX", NULL);
    g_autofree gchar *scope = NULL;
    g_autofree gchar *source = NULL;
    g_autofree gchar *computer = NULL;
    ClawtAgent *agent;
    ClawtComputer *built;

    /*
     * A mount source of its own, outside the fixture: under it would
     * expose the daemon's sockets, which a mount is refused for.
     */
    scope = g_build_filename(outside, "slow", NULL);
    source = g_build_filename(scope, "data", NULL);
    g_assert_cmpint(g_mkdir_with_parents(source, 0700), ==, 0);
    computer = g_strdup_printf(
        HOST_COMPUTER
        "      mounts:\n"
        "        - source: \"%s\"\n"
        "          target: /data\n", source);

    fixture_setup(&fixture, computer, NULL);
    slow_arm(SLOW_REALPATH, scope, HELD_MS);

    start_worker(&fixture, &ticker);

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_REALPATH].calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_REALPATH].main_calls), ==,
                    0);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    /* Resolved, so nothing that reads it later pays for it on the loop. */
    agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
                                    "worker");
    built = clawt_agent_get_computer(agent);
    g_assert_true(CLAWT_IS_HOST_COMPUTER(built));
    g_assert_true(clawt_sandbox_is_resolved(
        clawt_host_computer_get_sandbox(CLAWT_HOST_COMPUTER(built))));
    g_assert_true(clawt_sandbox_path_is_allowed(
        clawt_host_computer_get_sandbox(CLAWT_HOST_COMPUTER(built)),
        source));

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    fixture_teardown(&fixture);
    clawt_test_remove_tree(outside);
}

/* ── 5. The gowl probe ───────────────────────────────────────────── */

static void
test_gowl_probe(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    g_autofree gchar *outside = g_dir_make_tmp("clawt-gowl-XXXXXX", NULL);
    g_autofree gchar *gowl = NULL;
    g_autofree gchar *computer = NULL;
    g_autofree gchar *tools_org = NULL;
    g_autofree gchar *text = NULL;
    g_autoptr(GSocket) listener = NULL;
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GError) error = NULL;

    /* Something listening where gowl's MCP socket would be. */
    gowl = g_build_filename(outside, "gowl-mcp.sock", NULL);
    listener = g_socket_new(G_SOCKET_FAMILY_UNIX, G_SOCKET_TYPE_STREAM,
                            G_SOCKET_PROTOCOL_DEFAULT, &error);
    g_assert_no_error(error);
    address = g_unix_socket_address_new(gowl);
    g_assert_true(g_socket_bind(listener, address, TRUE, &error));
    g_assert_no_error(error);
    g_assert_true(g_socket_listen(listener, &error));
    g_assert_no_error(error);

    computer = g_strdup_printf(
        HOST_COMPUTER
        "      desktop:\n"
        "        enabled: true\n"
        "        socket: \"%s\"\n", gowl);
    fixture_setup(&fixture, computer, NULL);

    slow_arm(SLOW_CONNECT, gowl, HELD_MS);

    start_worker(&fixture, &ticker);

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_CONNECT].calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_CONNECT].main_calls), ==, 0);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    /* The probe's answer is the one the agent is told. */
    tools_org = workspace_file(&fixture, "TOOLS.org");
    g_assert_true(g_file_get_contents(tools_org, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "gowl compositor"));

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    g_socket_close(listener, NULL);
    fixture_teardown(&fixture);
    clawt_test_remove_tree(outside);
}

/* ── 6. The stop's wait ──────────────────────────────────────────── */

static void
test_stop_wait(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    ClawtAgent *agent;
    gint64 began;
    gint64 took;

    /* The child takes a second to go after SIGTERM, as libreclaw might. */
    fixture_setup(&fixture, "      type: none\n",
                  "      FAKE_LIBRECLAW_STOP_DELAY: \"1\"\n");
    start_worker(&fixture, &ticker);

    agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
                                    "worker");
    g_assert_true(clawt_agent_runtime_is_alive(
        clawt_agent_get_runtime(agent)));

    /*
     * Its first line says its SIGTERM trap is in place (the fixture sets
     * the trap before it speaks); stopped before then, the shell's
     * default handling ends it at once and there is no wait to measure.
     */
    {
        gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
        gboolean spoke = FALSE;

        while (!spoke) {
            g_auto(GStrv) tail = clawt_agent_runtime_get_log_tail(
                clawt_agent_get_runtime(agent), 50);
            guint i;

            for (i = 0; tail != NULL && tail[i] != NULL; i++)
                if (strstr(tail[i], "fake-libreclaw") != NULL)
                    spoke = TRUE;
            if (spoke)
                break;

            g_assert_cmpint(g_get_monotonic_time(), <, deadline);
            ticker_start(&ticker, fixture.context);
            g_main_context_iteration(fixture.context, TRUE);
            ticker_stop(&ticker);
        }
    }

    ticker_start(&ticker, fixture.context);
    g_atomic_int_set(&main_sleeps, 0);
    g_atomic_int_set(&counting_sleeps, 1);

    began = g_get_monotonic_time();
    g_assert_true(clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE));
    took = g_get_monotonic_time() - began;

    g_atomic_int_set(&counting_sleeps, 0);
    ticker_stop(&ticker);

    g_test_message("stop took %" G_GINT64_FORMAT " ms: %u ticks, longest "
                   "gap %" G_GINT64_FORMAT " ms, %d sleeps on the main "
                   "thread", took / 1000, ticker.ticks,
                   ticker.longest_gap / 1000,
                   g_atomic_int_get(&main_sleeps));

    /* It waited for the child, which went on its own... */
    g_assert_cmpint(took, >=, G_USEC_PER_SEC - G_USEC_PER_SEC / 10);
    g_assert_cmpint(took, <, 4 * G_USEC_PER_SEC);
    g_assert_false(clawt_agent_runtime_is_alive(
        clawt_agent_get_runtime(agent)));

    /* ...without a sleep on the main thread, and the timer kept time. */
    g_assert_cmpint(g_atomic_int_get(&main_sleeps), ==, 0);
    g_assert_cmpuint(ticker.ticks, >=, 15);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    fixture_teardown(&fixture);
}

/* ── 7. Finding libreclaw ────────────────────────────────────────── */

static void
test_libreclaw_lookup(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    g_autofree gchar *bin = NULL;
    ClawtAgent *agent;

    fixture.on_path = TRUE;
    fixture_setup(&fixture, "      type: none\n", NULL);

    bin = g_build_filename(fixture.dir, "bin", NULL);
    slow_arm(SLOW_ACCESS, bin, HELD_MS);

    start_worker(&fixture, &ticker);

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_ACCESS].calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_ACCESS].main_calls), ==, 0);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    /* Found there, and running. */
    agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
                                    "worker");
    g_assert_true(clawt_agent_runtime_is_alive(
        clawt_agent_get_runtime(agent)));

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    fixture_teardown(&fixture);
}

/* ── 8. The fork ─────────────────────────────────────────────────── */

static void
test_spawn(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    ClawtAgent *agent;

    fixture_setup(&fixture, "      type: none\n", NULL);
    slow_arm(SLOW_FORK, "", HELD_MS);

    start_worker(&fixture, &ticker);

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_FORK].calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_FORK].main_calls), ==, 0);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
                                    "worker");
    g_assert_true(clawt_agent_runtime_is_alive(
        clawt_agent_get_runtime(agent)));

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    fixture_teardown(&fixture);
}

/* ── 9. The restart policy's start ───────────────────────────────── */

static void
test_restart(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    ClawtAgent *agent;
    ClawtAgentRuntime *runtime;
    gint64 deadline;

    /*
     * Told to go once up, which under `always` is a restart a second
     * later, from a timer on the daemon's loop.  SIGTERM rather than
     * SIGKILL, so the fake takes its own sleep with it.
     */
    fixture.runtime = "      restart: always\n"
                      "      backoff_seconds: 1\n"
                      "      max_restarts: 3\n";
    fixture_setup(&fixture, "      type: none\n", NULL);
    agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
                                    "worker");
    start_worker(&fixture, &ticker);
    runtime = clawt_agent_get_runtime(agent);
    g_assert_cmpint(clawt_agent_runtime_get_pid(runtime), >, 0);
    g_assert_cmpint(kill(clawt_agent_runtime_get_pid(runtime), SIGTERM), ==,
                    0);

    slow_arm(SLOW_FORK, "", HELD_MS);
    ticker_start(&ticker, fixture.context);

    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (clawt_agent_runtime_get_restarts(runtime) < 1) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }
    ticker_stop(&ticker);

    g_test_message("restarted: %u ticks, longest gap %" G_GINT64_FORMAT
                   " ms", ticker.ticks, ticker.longest_gap / 1000);

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_FORK].calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_FORK].main_calls), ==, 0);
    g_assert_cmpint(ticker.longest_gap, <, LOOP_GAP_MAX_USEC);

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    fixture_teardown(&fixture);
}

/*
 * A child forked while another thread is inside one of the calls above
 * goes on to its exec: held here by holding the lock across the fork.
 */
static void
test_fork_beside_a_held_call(void)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    gint status = 0;
    pid_t child;
    pid_t gone = 0;

    g_mutex_lock(&slow_lock);
    /* the hook on fork() would want the lock itself */
    child = fork_unheld();
    if (child == 0) {
        gint fd = open("/dev/null", O_RDONLY);

        _exit(fd >= 0 && access("/dev/null", R_OK) == 0 ? 0 : 1);
    }
    g_mutex_unlock(&slow_lock);
    g_assert_cmpint(child, >, 0);

    while (gone == 0 && g_get_monotonic_time() < deadline) {
        gone = waitpid(child, &status, WNOHANG);
        if (gone == 0)
            g_usleep(10 * 1000);
    }
    if (gone == 0) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        g_error("a forked child is held by a lock no thread of it has");
    }
    g_assert_cmpint(status, ==, 0);
}

/* A SIGKILL leaves nothing of the fake agent, which runs no trap then. */
static void
test_fixture_dies_whole(void)
{
    g_autofree gchar *fake = g_build_filename(CLAWT_TEST_FIXTURES,
                                              "fake-libreclaw", NULL);
    const gchar *argv[] = { fake, NULL };
    g_autoptr(GSubprocessLauncher) launcher = NULL;
    g_autoptr(GSubprocess) process = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *children = NULL;
    g_autofree gchar *setpriv = NULL;
    g_autofree gchar *path = NULL;
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
    glong job = 0;

    setpriv = g_find_program_in_path("setpriv");
    if (setpriv == NULL) {
        g_test_skip("no setpriv");
        return;
    }

    launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE);
    g_subprocess_launcher_setenv(launcher, "FAKE_LIBRECLAW_SLEEP", "600", TRUE);
    process = g_subprocess_launcher_spawnv(launcher, argv, &error);
    g_assert_no_error(error);
    path = g_strdup_printf("/proc/%s/task/%s/children",
                           g_subprocess_get_identifier(process),
                           g_subprocess_get_identifier(process));

    /* Its one child, once that is the sleep and not setpriv on the way. */
    while (job == 0 && g_get_monotonic_time() < deadline) {
        g_autofree gchar *comm_path = NULL;
        g_autofree gchar *comm = NULL;

        g_clear_pointer(&children, g_free);
        if (g_file_get_contents(path, &children, NULL, NULL) &&
            *children != '\0') {
            glong pid = strtol(children, NULL, 10);

            comm_path = g_strdup_printf("/proc/%ld/comm", pid);
            if (g_file_get_contents(comm_path, &comm, NULL, NULL) &&
                g_strcmp0(g_strstrip(comm), "sleep") == 0)
                job = pid;
        }
        g_usleep(10 * 1000);
    }
    g_assert_cmpint(job, >, 0);

    g_subprocess_force_exit(process);
    g_assert_true(g_subprocess_wait(process, NULL, NULL));
    while (kill((pid_t)job, 0) == 0 && g_get_monotonic_time() < deadline)
        g_usleep(10 * 1000);
    if (kill((pid_t)job, 0) == 0) {
        kill((pid_t)job, SIGKILL);
        g_error("the fake agent's sleep outlived it");
    }
}

/* ── 10. A stop while the start is on its way ────────────────────── */

static void
test_stop_while_starting(void)
{
    Fixture fixture = { 0 };
    Ticker ticker;
    ClawtAgent *agent;
    ClawtAgentRuntime *runtime;
    gint64 deadline;

    fixture_setup(&fixture, "      type: none\n", NULL);
    agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
                                    "worker");

    /* Held at the fork, which is the last step before a child exists. */
    slow_arm(SLOW_FORK, "", HELD_MS);
    clawt_daemon_start_agent_then(fixture.daemon, "worker", on_started,
                                  &fixture, NULL);

    /* the ticker wakes the iteration; the fork is on another thread */
    ticker_start(&ticker, fixture.context);
    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (g_atomic_int_get(&slow[SLOW_FORK].calls) < 1) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }
    ticker_stop(&ticker);

    runtime = clawt_agent_get_runtime(agent);
    g_assert_nonnull(runtime);
    g_assert_true(clawt_agent_runtime_is_starting(runtime));

    /* The stop waits the start out, then stops what it made. */
    g_assert_true(clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE));
    slow_disarm_all();

    g_assert_false(clawt_agent_runtime_is_starting(runtime));
    g_assert_false(clawt_agent_runtime_is_alive(runtime));
    g_assert_cmpint(clawt_agent_get_state(agent), ==,
                    CLAWT_AGENT_STATE_STOPPED);

    /* And whoever asked for the start was answered. */
    while (!fixture.started) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }

    fixture_teardown(&fixture);
}

/* ── 11. The daemon's own start (VENTURE #718) ──────────────────── */

#define FLEET_SIZE (4)

static gint scan_calls;       /* atomic */
static gint scan_main_calls;  /* atomic */

/* The ledger scan's seam: counted, held, and where it ran noted. */
static void
on_scan(const gchar *state_dir, gpointer user_data)
{
    (void)state_dir;
    (void)user_data;

    g_atomic_int_inc(&scan_calls);
    if (on_main_thread())
        g_atomic_int_inc(&scan_main_calls);
    g_usleep(HELD_MS * 1000);
}

/* A fleet of FLEET_SIZE agents with memories, and a project. */
static gchar *
fleet_config(const gchar *dir)
{
    GString *yaml = g_string_new(NULL);
    guint i;

    g_string_append_printf(
        yaml,
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "projects:\n"
        "  - id: alpha\n"
        "    monthly_budget_usd: 10\n"
        "agents:\n",
        dir, dir, dir, dir, dir, dir);

    for (i = 0; i < FLEET_SIZE; i++)
        g_string_append_printf(yaml,
                               "  - id: a%u\n"
                               "    memories:\n"
                               "      enabled: true\n"
                               "    runtime:\n"
                               "      autostart: false\n", i);

    return g_string_free(yaml, FALSE);
}

static void
test_daemon_start_opens(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-startio-XXXXXX", NULL);
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;
    GMainContext *context;
    ClawtDaemon *daemon;
    gint64 began;
    gint64 took;
    gint64 deadline;

    g_assert_nonnull(dir);
    config_path = g_build_filename(dir, "config.yaml", NULL);
    yaml = fleet_config(dir);
    g_assert_true(g_file_set_contents(config_path, yaml, -1, &error));

    context = g_main_context_new();
    g_main_context_push_thread_default(context);

    /*
     * A first start makes the files and a task in the project, so the
     * second has mailboxes to read and a month whose spend it must
     * read from each agent's ledger.
     */
    daemon = clawt_daemon_new(config_path, context);
    g_assert_true(clawt_daemon_start(daemon, &error));
    g_assert_no_error(error);
    {
        ClawtTaskManager *tasks = clawt_daemon_get_tasks(daemon);
        ClawtTask *task = clawt_task_manager_create(tasks, NULL, "a0",
                                                    "count the beans",
                                                    NULL, &error);

        g_assert_no_error(error);
        clawt_task_set_project(task, "alpha", "beans");
        clawt_task_manager_save(tasks, task, NULL);
    }
    clawt_daemon_stop(daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&daemon);
    while (g_main_context_iteration(context, FALSE))
        ;

    /* The second start, with each mailbox's open and each scan held. */
    slow_arm(SLOW_OPEN, "/mailbox.db", HELD_MS);
    g_atomic_int_set(&scan_calls, 0);
    g_atomic_int_set(&scan_main_calls, 0);
    clawt_usage_set_scan_hook(on_scan, NULL);

    daemon = clawt_daemon_new(config_path, context);
    began = g_get_monotonic_time();
    g_assert_true(clawt_daemon_start(daemon, &error));
    took = g_get_monotonic_time() - began;
    g_assert_no_error(error);

    g_test_message("started in %" G_GINT64_FORMAT " ms: %d mailbox opens "
                   "(%d on the main thread)", took / 1000,
                   g_atomic_int_get(&slow[SLOW_OPEN].calls),
                   g_atomic_int_get(&slow[SLOW_OPEN].main_calls));

    /* Every mailbox read, none on the main thread, side by side. */
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_OPEN].calls), >=,
                    FLEET_SIZE);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_OPEN].main_calls), ==, 0);
    g_assert_cmpint(took, <, (gint64)FLEET_SIZE * HELD_MS * 1000);
    g_assert_cmpuint(clawt_agent_manager_list(
                         clawt_daemon_get_agents(daemon))->len, ==,
                     FLEET_SIZE);

    /* The project's month lands later, read off the main thread. */
    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (daemon->spend_prime_pending) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(context, TRUE);
    }
    g_assert_cmpint(g_atomic_int_get(&scan_calls), >=, 1);
    g_assert_cmpint(g_atomic_int_get(&scan_main_calls), ==, 0);

    clawt_usage_set_scan_hook(NULL, NULL);
    slow_disarm_all();
    clawt_daemon_stop(daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&daemon);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
    clawt_test_remove_tree(dir);
}

/* ── 12. tasks.db and revisions.db at daemon start (VENTURE #726) ── */

/*
 * After #718 the fleet's own files were read off the main thread, and
 * the daemon's two stores were not: tasks.db was opened and its live
 * set read, then revisions.db opened, one after the other on the main
 * thread.  Both opens are held here: neither may be on the main thread,
 * they must be held at the same time, and the task the first start left
 * must still be in the manager when start returns.
 */
static void
test_daemon_start_stores(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-startio-XXXXXX", NULL);
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *task_id = NULL;
    g_autoptr(GError) error = NULL;
    GMainContext *context;
    ClawtDaemon *daemon;

    g_assert_nonnull(dir);
    config_path = g_build_filename(dir, "config.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "agents:\n"
        "  - id: a0\n"
        "    runtime:\n"
        "      autostart: false\n",
        dir, dir, dir, dir, dir, dir);
    g_assert_true(g_file_set_contents(config_path, yaml, -1, &error));

    context = g_main_context_new();
    g_main_context_push_thread_default(context);

    /* A first start leaves a live task in tasks.db. */
    daemon = clawt_daemon_new(config_path, context);
    g_assert_true(clawt_daemon_start(daemon, &error));
    g_assert_no_error(error);
    {
        ClawtTaskManager *tasks = clawt_daemon_get_tasks(daemon);
        ClawtTask *task = clawt_task_manager_create(tasks, NULL, "a0",
                                                    "count the beans",
                                                    NULL, &error);

        g_assert_no_error(error);
        task_id = g_strdup(clawt_task_get_id(task));
        clawt_task_manager_save(tasks, task, NULL);
    }
    clawt_daemon_stop(daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&daemon);
    while (g_main_context_iteration(context, FALSE))
        ;

    /* The second, with both stores' open(2) held. */
    slow_arm(SLOW_OPEN, "/tasks.db|/revisions.db", HELD_MS);

    daemon = clawt_daemon_new(config_path, context);
    g_assert_true(clawt_daemon_start(daemon, &error));
    g_assert_no_error(error);

    g_test_message("%d store opens (%d on the main thread, %d at once)",
                   g_atomic_int_get(&slow[SLOW_OPEN].calls),
                   g_atomic_int_get(&slow[SLOW_OPEN].main_calls),
                   g_atomic_int_get(&slow[SLOW_OPEN].most));

    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_OPEN].calls), >=, 2);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_OPEN].main_calls), ==, 0);
    g_assert_cmpint(g_atomic_int_get(&slow[SLOW_OPEN].most), >=, 2);

    /* Restored, and the revisions store is open. */
    g_assert_nonnull(clawt_task_manager_get(clawt_daemon_get_tasks(daemon),
                                            task_id));
    g_assert_nonnull(daemon->revisions);

    slow_disarm_all();
    clawt_daemon_stop(daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&daemon);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
    clawt_test_remove_tree(dir);
}

int
main(int argc, char **argv)
{
    main_tid = (pid_t)syscall(SYS_gettid);

    clawt_test_init(&argc, &argv);

    g_test_add_func("/agent-start-io/socket-bind-keeps-the-loop-turning",
                    test_socket_bind);
    g_test_add_func("/agent-start-io/exchange-prepare-keeps-the-loop-turning",
                    test_exchange_prepare);
    g_test_add_func("/agent-start-io/operator-profile-keeps-the-loop-turning",
                    test_operator_profile);
    g_test_add_func("/agent-start-io/path-probes-keep-the-loop-turning",
                    test_path_probes);
    g_test_add_func("/agent-start-io/gowl-probe-keeps-the-loop-turning",
                    test_gowl_probe);
    g_test_add_func("/agent-start-io/stop-wait-keeps-the-loop-turning",
                    test_stop_wait);
    g_test_add_func("/agent-start-io/libreclaw-lookup-keeps-the-loop-turning",
                    test_libreclaw_lookup);
    g_test_add_func("/agent-start-io/spawn-keeps-the-loop-turning",
                    test_spawn);
    g_test_add_func("/agent-start-io/restart-keeps-the-loop-turning",
                    test_restart);
    g_test_add_func("/agent-start-io/a-forked-child-waits-for-no-thread",
                    test_fork_beside_a_held_call);
    g_test_add_func("/agent-start-io/the-fake-agent-dies-whole",
                    test_fixture_dies_whole);
    g_test_add_func("/agent-start-io/stop-while-starting-leaves-nothing",
                    test_stop_while_starting);
    g_test_add_func("/agent-start-io/daemon-start-reads-the-fleet-off-the-main-thread",
                    test_daemon_start_opens);
    g_test_add_func("/agent-start-io/daemon-start-opens-its-stores-off-the-main-thread",
                    test_daemon_start_stores);

    return g_test_run();
}
