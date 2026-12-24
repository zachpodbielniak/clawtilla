/*
 * test-render-queue.c - Agents' rendered files are written off the main loop
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #358.  Rendering the fleet -- each agent's scaffold, .mcp.json,
 * config.yaml and the regions clawtilla owns in TOOLS.org -- used to read
 * and write every one of those files on the daemon's main context.  It is
 * planned there now and written by one serial worker.
 *
 * The disk is made slow by interposing rename(2), which every atomic
 * write ends in (clawt_write_file_atomic(): a temporary, then a rename):
 * each rename onto a real file name sleeps for as long as the test asks.
 * That is outside the code under test, so this same file builds against a
 * daemon that still writes on the main loop and shows it failing there.
 *
 * Checked:
 *
 *  - a fleet render of 50 agents with every write held 200 ms keeps a
 *    50 ms timer on the main context firing throughout, and the call that
 *    starts it returns at once;
 *  - an agent started in the background is spawned only after its own
 *    render has rewritten its TOOLS.org, with every write held;
 *  - two renders of one agent queued behind a slow one are written once,
 *    with the second's content;
 *  - a render's write that fails on the worker still reaches the reply's
 *    `refused` list, as a failure inline did;
 *  - a stopped daemon has written everything it queued, and writes
 *    nothing after;
 *  - a persona file written by somebody else while the worker is
 *    creating it is kept, not replaced by the default;
 *  - an edit to TOOLS.org landing while the worker rewrites one of its
 *    regions is kept, and the region is spliced into it.
 *
 * The last two land their write at the one moment that matters: when
 * the worker is making its temporary, after it has read the file and
 * before it replaces it.  The temporary's name says so, whether it comes
 * from a rename (g_file_set_contents() inside clawt_write_file_atomic())
 * or an openat (clawt_beneath_write()), so the test needs nothing from
 * the code under test and shows the old writer losing the edit.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <clawtilla.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

/* ── A slow disk ─────────────────────────────────────────────────── */

static gint rename_delay_ms;          /* atomic */
static GMutex rename_lock;
static GHashTable *renames;           /* target path -> count, under the lock */
static gchar *rename_scope;           /* only targets under here count */

/*
 * Somebody else's write, landed while the worker's temporary for @path
 * is put in place: armed for one path, fired once.
 */
static GMutex land_lock;
static gchar *land_path;              /* under the lock */
static gchar *land_text;              /* under the lock */
static gboolean land_append;          /* under the lock */
static gint land_fired;               /* atomic */

static void
land_meanwhile(const gchar *path, const gchar *text, gboolean append)
{
    g_mutex_lock(&land_lock);
    g_free(land_path);
    g_free(land_text);
    land_path = g_strdup(path);
    land_text = g_strdup(text);
    land_append = append;
    g_mutex_unlock(&land_lock);
    g_atomic_int_set(&land_fired, 0);
}

/*
 * Written with stdio, never through rename(2): it runs inside the
 * interposed rename, and a second rename from here would recurse.
 */
static void
maybe_land(const char *to)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *prefix = NULL;
    gboolean append = FALSE;
    FILE *file;

    g_mutex_lock(&land_lock);
    if (land_path != NULL) {
        prefix = g_strconcat(land_path, ".tmp-", NULL);
        if (g_str_has_prefix(to, prefix)) {
            path = g_steal_pointer(&land_path);
            text = g_steal_pointer(&land_text);
            append = land_append;
        }
    }
    g_mutex_unlock(&land_lock);

    if (path == NULL)
        return;

    file = fopen(path, append ? "a" : "w");
    g_assert_nonnull(file);
    g_assert_cmpint(fputs(text, file), >=, 0);
    g_assert_cmpint(fclose(file), ==, 0);
    g_atomic_int_inc(&land_fired);
}

/*
 * A rename onto @to, as every atomic write in the tree ends.  One whose
 * target is a temporary (g_file_set_contents() writing clawtilla's own
 * temporary) is passed straight through: only the rename that replaces
 * the real file is delayed and counted, so one write is one count.
 */
static void
note_rename(const char *to)
{
    gboolean counted = FALSE;
    gint delay;

    maybe_land(to);

    if (strstr(to, ".tmp-") != NULL)
        return;

    g_mutex_lock(&rename_lock);
    if (rename_scope != NULL && g_str_has_prefix(to, rename_scope)) {
        if (renames == NULL)
            renames = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, NULL);
        g_hash_table_insert(renames, g_strdup(to),
            GUINT_TO_POINTER(GPOINTER_TO_UINT(
                g_hash_table_lookup(renames, to)) + 1));
        counted = TRUE;
    }
    g_mutex_unlock(&rename_lock);

    delay = g_atomic_int_get(&rename_delay_ms);
    if (counted && delay > 0)
        g_usleep((gulong)delay * 1000);
}

/* @name in the directory open at @dir, as a path. */
static gchar *
path_at(int dir, const char *name)
{
    g_autofree gchar *link = NULL;
    g_autofree gchar *where = NULL;

    if (dir == AT_FDCWD || g_path_is_absolute(name))
        return g_strdup(name);

    link = g_strdup_printf("/proc/self/fd/%d", dir);
    where = g_file_read_link(link, NULL);

    return g_build_filename(where != NULL ? where : "/", name, NULL);
}

int
rename(const char *from, const char *to)
{
    static int (*real_rename)(const char *, const char *) = NULL;

    if (real_rename == NULL)
        real_rename = (int (*)(const char *, const char *))
            dlsym(RTLD_NEXT, "rename");

    if (to != NULL)
        note_rename(to);

    return real_rename(from, to);
}

/* clawt_beneath_write() ends in this one, beside its temporary. */
int
renameat(int from_dir, const char *from, int to_dir, const char *to)
{
    static int (*real_renameat)(int, const char *, int, const char *) = NULL;
    g_autofree gchar *path = path_at(to_dir, to);

    if (real_renameat == NULL)
        real_renameat = (int (*)(int, const char *, int, const char *))
            dlsym(RTLD_NEXT, "renameat");

    note_rename(path);

    return real_renameat(from_dir, from, to_dir, to);
}

/* And begins by making it. */
int
openat(int dir, const char *name, int flags, ...)
{
    static int (*real_openat)(int, const char *, int, ...) = NULL;
    mode_t mode = 0;

    if (real_openat == NULL)
        real_openat = (int (*)(int, const char *, int, ...))
            dlsym(RTLD_NEXT, "openat");

    if ((flags & O_CREAT) != 0) {
        va_list args;

        va_start(args, flags);
        mode = (mode_t)va_arg(args, int);
        va_end(args);
    }

    if (strstr(name, ".tmp-") != NULL) {
        g_autofree gchar *path = path_at(dir, name);

        maybe_land(path);
    }

    return real_openat(dir, name, flags, mode);
}

static void
slow_disk(const gchar *scope, gint delay_ms)
{
    g_mutex_lock(&rename_lock);
    g_clear_pointer(&renames, g_hash_table_unref);
    g_free(rename_scope);
    rename_scope = g_strdup(scope);
    g_mutex_unlock(&rename_lock);
    g_atomic_int_set(&rename_delay_ms, delay_ms);
}

static guint
renames_total(void)
{
    GHashTableIter iter;
    gpointer value;
    guint total = 0;

    g_mutex_lock(&rename_lock);
    if (renames != NULL) {
        g_hash_table_iter_init(&iter, renames);
        while (g_hash_table_iter_next(&iter, NULL, &value))
            total += GPOINTER_TO_UINT(value);
    }
    g_mutex_unlock(&rename_lock);

    return total;
}

static guint
renames_of(const gchar *path)
{
    guint count = 0;

    g_mutex_lock(&rename_lock);
    if (renames != NULL)
        count = GPOINTER_TO_UINT(g_hash_table_lookup(renames, path));
    g_mutex_unlock(&rename_lock);

    return count;
}

/* ── A daemon ────────────────────────────────────────────────────── */

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    ClawtDaemon  *daemon;
    GMainContext *context;
} Fixture;

static void
fixture_setup(Fixture *fixture, const gchar *agents_yaml)
{
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-render-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);

    /* Everything a daemon would otherwise find under $HOME, pinned here. */
    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "%s",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        fixture->dir, fixture->dir, agents_yaml);

    g_file_set_contents(fixture->config_path, yaml, -1, &error);
    g_assert_no_error(error);

    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);
    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);
}

static void
fixture_teardown(Fixture *fixture)
{
    slow_disk(NULL, 0);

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
}

/*
 * Waits for whatever the daemon has queued to be written.  A daemon that
 * writes on the main loop has nothing queued, so this is nothing there.
 */
static void
settle(Fixture *fixture)
{
#ifdef CLAWT_DAEMON_RENDER_QUEUE
    clawt_daemon_render_flush(fixture->daemon);
#else
    (void)fixture;
#endif
}

static gchar *
agent_file(Fixture *fixture, const gchar *agent_id, const gchar *name)
{
    return g_build_filename(fixture->dir, "agents", agent_id, name, NULL);
}

static gchar *
agent_state_file(Fixture *fixture, const gchar *agent_id, const gchar *name)
{
    g_autofree gchar *state_dir = clawt_config_agent_state_dir(
        clawt_daemon_get_config(fixture->daemon), agent_id);

    return g_build_filename(state_dir, name, NULL);
}

/* ── A main loop that keeps turning ──────────────────────────────── */

typedef struct {
    guint  ticks;
    gint64 last;
    gint64 longest_gap;
} Ticker;

static gboolean
on_tick(gpointer user_data)
{
    Ticker *ticker = user_data;
    gint64 now = g_get_monotonic_time();

    if (ticker->last != 0 && now - ticker->last > ticker->longest_gap)
        ticker->longest_gap = now - ticker->last;
    ticker->last = now;
    ticker->ticks++;

    return G_SOURCE_CONTINUE;
}

/*
 * The fleet re-rendered with every write held 200 ms: 50 agents' renders
 * take at least ten seconds of disk.  On the main loop that is ten
 * seconds in which nothing else is dispatched; on the worker, the 50 ms
 * timer never notices.
 *
 * clawt-test: serial /render-queue/fleet-render-keeps-the-loop-turning
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_fleet_render_keeps_the_loop_turning(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GString) agents = g_string_new("agents:\n");
    g_autoptr(GPtrArray) refusals = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *scope = NULL;
    GSource *timer;
    Ticker ticker = { 0 };
    gint64 started;
    gint64 returned;
    gint64 deadline;
    guint i;

    for (i = 0; i < 50; i++)
        g_string_append_printf(agents,
            "  - id: agent%02u\n"
            "    runtime:\n      autostart: false\n"
            "    computer:\n      type: none\n", i);

    fixture_setup(&fixture, agents->str);
    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    /* Each agent's config.yaml is where the change below lands. */
    scope = g_build_filename(fixture.dir, "state", NULL);
    slow_disk(scope, 200);

    /*
     * Something every agent's config.yaml says, changed for all 50: a
     * file that already says what the render would write is left alone.
     */
    for (i = 0; i < 50; i++) {
        g_autofree gchar *id = g_strdup_printf("agent%02u", i);

        clawt_agent_config_set_from_string(
            clawt_config_get_agent(clawt_daemon_get_config(fixture.daemon),
                                   id),
            "model.model", "re-rendered-model");
    }

    timer = g_timeout_source_new(50);
    g_source_set_callback(timer, on_tick, &ticker, NULL);
    g_source_attach(timer, fixture.context);

    refusals = clawt_daemon_render_refusals_new();
    started = g_get_monotonic_time();
    clawt_daemon_render_all_agents_into(fixture.daemon, refusals);
    returned = g_get_monotonic_time();
    g_assert_cmpuint(refusals->len, ==, 0);

    /* Planned, not written: the call itself is quick. */
    g_test_message("render-all returned after %" G_GINT64_FORMAT " ms",
                   (returned - started) / 1000);
    g_assert_cmpint(returned - started, <, 2 * G_USEC_PER_SEC);

    /* And the loop turns while the worker writes. */
    ticker.last = returned;
    deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;
    while (renames_total() < 50) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }
    settle(&fixture);

    g_test_message("%u writes in %" G_GINT64_FORMAT " ms, %u ticks, "
                   "longest gap %" G_GINT64_FORMAT " ms",
                   renames_total(), (g_get_monotonic_time() - started) / 1000,
                   ticker.ticks, ticker.longest_gap / 1000);

    /* 50 x 200 ms of disk, and the timer firing all the way through. */
    g_assert_cmpint(g_get_monotonic_time() - started, >=,
                    10 * G_USEC_PER_SEC - G_USEC_PER_SEC / 10);
    g_assert_cmpuint(ticker.ticks, >=, 100);
    g_assert_cmpint(ticker.longest_gap, <, G_USEC_PER_SEC);

    g_source_destroy(timer);
    g_source_unref(timer);
    fixture_teardown(&fixture);
}

/* ── The fleet planned a few agents at a time (VENTURE #370) ──────── */

typedef struct {
    guint  planned;
    gint   delay_ms;
} PlanProbe;

static void
on_plan(gpointer data)
{
    PlanProbe *probe = data;

    probe->planned++;
    if (probe->delay_ms > 0)
        g_usleep((gulong)probe->delay_ms * 1000);
}

static void
fleet_fixture(Fixture *fixture, guint count)
{
    g_autoptr(GString) agents = g_string_new("agents:\n");
    g_autoptr(GError) error = NULL;
    guint i;

    for (i = 0; i < count; i++)
        g_string_append_printf(agents,
            "  - id: agent%02u\n"
            "    runtime:\n      autostart: false\n"
            "    computer:\n      type: none\n", i);

    fixture_setup(fixture, agents->str);
    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);
    settle(fixture);
}

/*
 * Planning is string work, but it is the fleet's: about a millisecond an
 * agent held a 500-agent fleet's loop for most of a second on every
 * agent.set, team change or reload.  With each agent's planning slowed
 * to 20 ms, 50 agents are a second of it -- in one dispatch that is a
 * second with no timer fired; a pass that plans a few milliseconds at a
 * time lets the 50 ms timer through all the way.
 *
 * clawt-test: serial /render-queue/fleet-planning-keeps-the-loop-turning
 * Its bound is on wall-clock time, which a loaded machine breaks,
 * so it runs alone after the parallel run (VENTURE #426).
 */
static void
test_fleet_planning_keeps_the_loop_turning(void)
{
    Fixture fixture = { 0 };
    PlanProbe probe = { 0, 20 };
    Ticker ticker = { 0 };
    GSource *timer;
    gint64 started;
    gint64 returned;

    fleet_fixture(&fixture, 50);

    timer = g_timeout_source_new(50);
    g_source_set_callback(timer, on_tick, &ticker, NULL);
    g_source_attach(timer, fixture.context);
    clawt_daemon_render_set_plan_hook(on_plan, &probe);

    started = g_get_monotonic_time();
    clawt_daemon_render_fleet_queue(fixture.daemon);
    returned = g_get_monotonic_time();

    /* Queued, not planned: the call is quick, and planned nothing. */
    g_assert_cmpuint(probe.planned, ==, 0);

    ticker.last = returned;
    settle(&fixture);

    g_test_message("queue returned after %" G_GINT64_FORMAT " ms; "
                   "%u planned in %" G_GINT64_FORMAT " ms, %u ticks, "
                   "longest gap %" G_GINT64_FORMAT " ms",
                   (returned - started) / 1000, probe.planned,
                   (g_get_monotonic_time() - started) / 1000,
                   ticker.ticks, ticker.longest_gap / 1000);

    clawt_daemon_render_set_plan_hook(NULL, NULL);

    g_assert_cmpuint(probe.planned, ==, 50);
    g_assert_cmpint(returned - started, <, G_USEC_PER_SEC / 10);
    /* A second of planning: twenty ticks due, ten is plenty under load. */
    g_assert_cmpuint(ticker.ticks, >=, 10);
    g_assert_cmpint(ticker.longest_gap, <, G_USEC_PER_SEC / 2);

    g_source_destroy(timer);
    g_source_unref(timer);
    fixture_teardown(&fixture);
}

/*
 * Two changes before the pass begins are one pass, and the file says
 * the second; a change while a pass is under way gets exactly one more
 * pass, however many arrive, because agents already planned were
 * planned before it.
 */
static void
test_fleet_passes_coalesce(void)
{
    Fixture fixture = { 0 };
    PlanProbe probe = { 0, 0 };
    g_autofree gchar *config_yaml = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *scope = NULL;
    ClawtAgentConfig *first;
    gint64 deadline;

    fleet_fixture(&fixture, 10);
    first = clawt_config_get_agent(clawt_daemon_get_config(fixture.daemon),
                                   "agent00");
    config_yaml = agent_state_file(&fixture, "agent00", "config.yaml");
    scope = g_build_filename(fixture.dir, "state", NULL);
    slow_disk(scope, 0);
    clawt_daemon_render_set_plan_hook(on_plan, &probe);

    /* Not begun: both ride one pass, and one write says the second. */
    clawt_agent_config_set_from_string(first, "model.model", "first-model");
    clawt_daemon_render_fleet_queue(fixture.daemon);
    clawt_agent_config_set_from_string(first, "model.model", "second-model");
    clawt_daemon_render_fleet_queue(fixture.daemon);
    settle(&fixture);

    g_assert_cmpuint(probe.planned, ==, 10);
    g_assert_cmpuint(renames_of(config_yaml), ==, 1);
    g_assert_true(g_file_get_contents(config_yaml, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "second-model"));
    g_assert_null(strstr(text, "first-model"));

    /* Under way: three more calls are one more pass, not three. */
    probe.planned = 0;
    probe.delay_ms = 2;
    clawt_daemon_render_fleet_queue(fixture.daemon);
    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (probe.planned == 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, TRUE);
    }
    g_assert_cmpuint(probe.planned, <, 10);
    clawt_daemon_render_fleet_queue(fixture.daemon);
    clawt_daemon_render_fleet_queue(fixture.daemon);
    clawt_daemon_render_fleet_queue(fixture.daemon);
    settle(&fixture);

    g_assert_cmpuint(probe.planned, ==, 20);

    clawt_daemon_render_set_plan_hook(NULL, NULL);
    fixture_teardown(&fixture);
}

/*
 * A request that re-renders the fleet is answered once the pass has
 * planned and written it: agent.set's reply, in-process here, finds the
 * fleet's files already saying the change -- the last agent's too, with
 * planning slowed so the pass spans many turns of the loop.
 */
static void
test_fleet_reply_waits_for_the_pass(void)
{
    Fixture fixture = { 0 };
    PlanProbe probe = { 0, 10 };
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *config_yaml = NULL;
    g_autofree gchar *text = NULL;
    JsonObject *payload;

    fleet_fixture(&fixture, 20);
    config_yaml = agent_state_file(&fixture, "agent19", "config.yaml");
    clawt_daemon_render_set_plan_hook(on_plan, &probe);

    request = clawt_ipc_request_new("agent.set", "t1");
    clawt_ipc_frame_set_payload(request,
        json_from_string("{\"agent\":\"agent19\",\"key\":\"model.model\","
                         "\"value\":\"answered-model\"}", NULL));
    reply = clawt_daemon_handle_request(fixture.daemon, request);
    clawt_daemon_render_set_plan_hook(NULL, NULL);
    g_assert_nonnull(reply);
    g_assert_false(clawt_ipc_frame_is_error(reply));

    payload = json_object_get_object_member(json_node_get_object(reply),
                                            "payload");
    g_assert_true(json_object_has_member(payload, "refused"));
    g_assert_cmpuint(json_array_get_length(
        json_object_get_array_member(payload, "refused")), ==, 0);

    /* No settle: the reply was the wait. */
    g_assert_cmpuint(probe.planned, ==, 20);
    g_assert_true(g_file_get_contents(config_yaml, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "answered-model"));

    fixture_teardown(&fixture);
}

/*
 * What a request queued can land before its reply reaches the gate.
 * agent.set waits for its config save, and turns the loop while it
 * does, so the fleet pass it queued can plan, refuse an agent and land
 * in that time; the settle that followed then found nothing pending and
 * added nothing, and the reply said nobody was refused -- one run in
 * seven under load.  A slow save makes it every run.
 */
static void
count_refused_warnings(const gchar    *domain,
                       GLogLevelFlags  level,
                       const gchar    *message,
                       gpointer        data)
{
    (void)domain;
    (void)level;
    (void)message;
    (*(guint *)data)++;
}

static void
test_fleet_refusal_outlives_the_pass(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(JsonNode) direct = NULL;
    JsonObject *payload;
    JsonArray *refused;
    GLogLevelFlags was_fatal;
    guint handler;
    guint warned = 0;
    guint64 stamp;

    fixture_setup(&fixture,
        "agents:\n"
        "  - id: healthy\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n"
        "  - id: broken\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n"
        "    libreclaw:\n"
        "      session:\n"
        "        persist_dir: /tmp/somewhere-else\n");

    was_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    handler = g_log_set_handler("Clawtilla",
                                G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL |
                                G_LOG_FLAG_RECURSION,
                                count_refused_warnings, &warned);

    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    /* The save outlasts the pass: the loop turns all the while. */
    clawt_config_set_save_delay_for_testing(
        clawt_daemon_get_config(fixture.daemon), 500);

    request = clawt_ipc_request_new("agent.set", "t1");
    clawt_ipc_frame_set_payload(request,
        json_from_string("{\"agent\":\"healthy\",\"key\":\"model.model\","
                         "\"value\":\"a-particular-model\"}", NULL));
    reply = clawt_daemon_handle_request(fixture.daemon, request);
    g_assert_nonnull(reply);
    g_assert_false(clawt_ipc_frame_is_error(reply));

    payload = clawt_ipc_frame_get_payload(reply);
    refused = json_object_get_array_member(payload, "refused");
    g_assert_cmpuint(json_array_get_length(refused), ==, 1);
    g_assert_cmpstr(json_object_get_string_member(
                        json_array_get_object_element(refused, 0), "agent"),
                    ==, "broken");

    /*
     * The IPC server's door: a reply whose renders have all landed is
     * sent at once, with the refusals they left.
     */
    clawt_config_set_save_delay_for_testing(
        clawt_daemon_get_config(fixture.daemon), 0);
    stamp = clawt_daemon_render_stamp(fixture.daemon);
    clawt_daemon_render_fleet_queue(fixture.daemon);
    settle(&fixture);
    g_assert_false(clawt_daemon_render_pending_since(fixture.daemon, stamp));

    direct = clawt_ipc_response_new(request,
        json_from_string("{\"refused\":[]}", NULL));
    g_assert_false(clawt_daemon_render_reply_gate(NULL, stamp, direct,
                                                  fixture.daemon));
    payload = clawt_ipc_frame_get_payload(direct);
    refused = json_object_get_array_member(payload, "refused");
    g_assert_cmpuint(json_array_get_length(refused), ==, 1);

    g_log_remove_handler("Clawtilla", handler);
    g_log_set_always_fatal(was_fatal);
    g_assert_cmpuint(warned, >=, 1);

    fixture_teardown(&fixture);
}

/* ── An agent starts from the files its start wrote ──────────────── */

#define STALE_REGION "STALE-INTEGRATIONS-REGION"

typedef struct {
    gchar    *tools_org;
    gboolean  started;
    gboolean  saw_stale;
    gboolean  saw_region;
} StartProbe;

/* agent.started: what TOOLS.org says at the moment the process exists. */
static void
on_started(ClawtEventBus *bus, ClawtEvent *event, gpointer user_data)
{
    StartProbe *probe = user_data;
    g_autofree gchar *text = NULL;

    (void)bus;

    if (g_strcmp0(clawt_event_get_kind(event), "agent.started") != 0 ||
        g_strcmp0(clawt_event_get_subject(event), "worker") != 0)
        return;

    probe->started = TRUE;
    g_assert_true(g_file_get_contents(probe->tools_org, &text, NULL, NULL));
    probe->saw_stale = strstr(text, STALE_REGION) != NULL;
    probe->saw_region =
        strstr(text, "# BEGIN clawtilla integrations") != NULL;
}

static void
test_start_waits_for_its_render(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *binary = g_build_filename(CLAWT_TEST_FIXTURES,
                                                "fake-libreclaw", NULL);
    g_autofree gchar *agents = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *stale = NULL;
    g_autoptr(GError) error = NULL;
    StartProbe probe = { 0 };
    const gchar *begin;
    const gchar *end;
    gint64 deadline;

    agents = g_strdup_printf(
        "  libreclaw_binary: \"%s\"\n"
        "agents:\n"
        "  - id: worker\n"
        "    enabled: true\n"
        "    env:\n"
        "      FAKE_LIBRECLAW_SLEEP: \"60\"\n"
        "    runtime:\n"
        "      autostart: false\n"
        "      restart: never\n"
        "    computer:\n"
        "      type: none\n",
        binary);

    /* libreclaw_binary continues the fixture's `defaults:` block. */
    fixture_setup(&fixture, agents);
    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    /*
     * TOOLS.org's integrations region made stale behind the daemon's
     * back.  The start rewrites it -- and the process must not exist
     * until it has.
     */
    probe.tools_org = agent_file(&fixture, "worker", "TOOLS.org");
    g_assert_true(g_file_get_contents(probe.tools_org, &text, NULL, NULL));
    begin = strstr(text, "# BEGIN clawtilla integrations");
    g_assert_nonnull(begin);
    end = strstr(begin, "# END clawtilla integrations");
    g_assert_nonnull(end);
    {
        /* The markers kept, what is between them replaced. */
        const gchar *line_end = strchr(begin, '\n');
        g_autofree gchar *head = NULL;

        g_assert_nonnull(line_end);
        head = g_strndup(text, (gsize)(line_end + 1 - text));
        stale = g_strconcat(head, "\n", STALE_REGION, "\n\n", end, NULL);
    }
    g_assert_true(g_file_set_contents(probe.tools_org, stale, -1, NULL));

    {
        g_autofree gchar *scope = g_build_filename(fixture.dir, NULL);

        slow_disk(scope, 300);
    }

    g_signal_connect(clawt_daemon_get_event_bus(fixture.daemon), "event",
                     G_CALLBACK(on_started), &probe);

    clawt_daemon_start_agent_background(fixture.daemon, "worker");

    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (!probe.started) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, FALSE);
        g_usleep(5000);
    }

    g_signal_handlers_disconnect_by_data(
        clawt_daemon_get_event_bus(fixture.daemon), &probe);

    g_assert_true(probe.saw_region);
    g_assert_false(probe.saw_stale);

    clawt_daemon_stop_agent(fixture.daemon, "worker", FALSE);
    g_free(probe.tools_org);
    fixture_teardown(&fixture);
}

/*
 * A start whose render was skipped -- the agent is being renamed -- is
 * refused, not launched against files that were never written (VENTURE
 * #906).  start_agent_on_rendered() refused for a purge and nothing
 * else, and a skipped render runs @done with no failure in it.  Both
 * start paths: the blocking one and the background one.
 */
typedef struct {
    gboolean  done;
    GError   *error;
} StartThen;

static void
on_start_then(ClawtDaemon *daemon, const gchar *agent_id,
              const GError *error, gpointer data)
{
    StartThen *then = data;

    (void)daemon;
    (void)agent_id;
    then->done = TRUE;
    then->error = (error != NULL) ? g_error_copy(error) : NULL;
}

static void
test_a_start_on_a_renaming_agent_is_refused(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *binary = g_build_filename(CLAWT_TEST_FIXTURES,
                                                "fake-libreclaw", NULL);
    g_autofree gchar *agents = NULL;
    g_autoptr(GError) error = NULL;
    StartThen then = { FALSE, NULL };
    ClawtAgent *agent;
    gint64 deadline;

    agents = g_strdup_printf(
        "  libreclaw_binary: \"%s\"\n"
        "agents:\n"
        "  - id: worker\n"
        "    enabled: true\n"
        "    runtime:\n"
        "      autostart: false\n"
        "      restart: never\n"
        "    computer:\n"
        "      type: none\n",
        binary);

    fixture_setup(&fixture, agents);
    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    if (fixture.daemon->renaming == NULL)
        fixture.daemon->renaming = g_hash_table_new_full(g_str_hash,
                                                         g_str_equal,
                                                         g_free, NULL);
    g_hash_table_add(fixture.daemon->renaming, g_strdup("worker"));

    g_assert_false(clawt_daemon_start_agent(fixture.daemon, "worker",
                                            &error));
    g_assert_nonnull(error);
    g_clear_error(&error);

    clawt_daemon_start_agent_then(fixture.daemon, "worker", on_start_then,
                                  &then, NULL);
    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (!then.done) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, FALSE);
        g_usleep(5000);
    }
    g_assert_nonnull(then.error);
    g_clear_error(&then.error);

    agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
                                    "worker");
    g_assert_cmpint(clawt_agent_get_state(agent), !=,
                    CLAWT_AGENT_STATE_RUNNING);
    g_assert_cmpint(clawt_agent_get_state(agent), !=,
                    CLAWT_AGENT_STATE_STARTING);

    g_hash_table_remove(fixture.daemon->renaming, "worker");
    fixture_teardown(&fixture);
}

/* ── Two quick changes, one write ────────────────────────────────── */

static void
test_two_changes_one_write(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) refusals = NULL;
    g_autofree gchar *config_yaml = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *scope = NULL;
    ClawtAgentConfig *target;
    ClawtAgentConfig *blocker;

    /* blocker renders first, and holds the worker while target waits. */
    fixture_setup(&fixture,
        "agents:\n"
        "  - id: blocker\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n"
        "  - id: target\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n");
    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    target = clawt_config_get_agent(clawt_daemon_get_config(fixture.daemon),
                                    "target");
    blocker = clawt_config_get_agent(clawt_daemon_get_config(fixture.daemon),
                                     "blocker");
    g_assert_nonnull(target);
    g_assert_nonnull(blocker);
    config_yaml = agent_state_file(&fixture, "target", "config.yaml");

    scope = g_build_filename(fixture.dir, "state", NULL);
    slow_disk(scope, 300);

    refusals = clawt_daemon_render_refusals_new();

    /*
     * blocker changes too, each time: a config.yaml that already says
     * what a render would write is left alone, and blocker's slow write
     * is what keeps target's first plan queued when the second arrives.
     */
    clawt_agent_config_set_from_string(blocker, "model.model", "blocker-1");
    clawt_agent_config_set_from_string(target, "model.model", "first-model");
    clawt_daemon_render_all_agents_into(fixture.daemon, refusals);
    clawt_agent_config_set_from_string(blocker, "model.model", "blocker-2");
    clawt_agent_config_set_from_string(target, "model.model", "second-model");
    clawt_daemon_render_all_agents_into(fixture.daemon, refusals);
    g_assert_cmpuint(refusals->len, ==, 0);

    settle(&fixture);

    g_test_message("target's config.yaml written %u times",
                   renames_of(config_yaml));
    g_assert_cmpuint(renames_of(config_yaml), ==, 1);
    g_assert_true(g_file_get_contents(config_yaml, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "second-model"));
    g_assert_null(strstr(text, "first-model"));

    fixture_teardown(&fixture);
}

/* ── A failed write is still a refusal ───────────────────────────── */

typedef struct {
    guint named;
    guint other;
} Warnings;

static void
count_warnings(const gchar *domain, GLogLevelFlags level,
               const gchar *message, gpointer user_data)
{
    Warnings *warnings = user_data;

    (void)domain;
    (void)level;

    if (strstr(message, "agent keyed: credentials.api_key") != NULL)
        warnings->named++;
    else
        warnings->other++;
}

/*
 * A credential whose secret cannot be resolved: resolving it is the
 * worker's job now (a reference may run a command), and its failure has
 * to reach the reply of the request that rendered -- and the log, once
 * -- as it did when it failed inline.
 */
static void
test_a_failed_write_is_refused(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) frame = NULL;
    g_autoptr(JsonNode) reply = NULL;
    Warnings warnings = { 0, 0 };
    GLogLevelFlags was_fatal;
    JsonObject *payload;
    JsonArray *refused;
    guint handler;
    guint i;
    gboolean named = FALSE;

    g_setenv("CLAWT_RENDER_TEST_KEY", "sekrit", TRUE);

    fixture_setup(&fixture,
        "agents:\n"
        "  - id: keyed\n"
        "    credentials:\n"
        "      api_key: {env: CLAWT_RENDER_TEST_KEY}\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n");
    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    /* Gone by the next render. */
    g_unsetenv("CLAWT_RENDER_TEST_KEY");

    was_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    handler = g_log_set_handler("Clawtilla",
                                G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL |
                                G_LOG_FLAG_RECURSION,
                                count_warnings, &warnings);

    frame = clawt_ipc_request_new("control.reload", "t1");
    reply = clawt_daemon_handle_request(fixture.daemon, frame);

    g_log_remove_handler("Clawtilla", handler);
    g_log_set_always_fatal(was_fatal);

    g_assert_nonnull(reply);
    g_assert_false(clawt_ipc_frame_is_error(reply));
    g_assert_cmpuint(warnings.named, ==, 1);

    payload = json_object_get_object_member(json_node_get_object(reply),
                                            "payload");
    refused = json_object_get_array_member(payload, "refused");

    for (i = 0; i < json_array_get_length(refused); i++) {
        JsonObject *entry = json_array_get_object_element(refused, i);

        if (g_strcmp0(json_object_get_string_member(entry, "agent"),
                      "keyed") == 0 &&
            strstr(json_object_get_string_member(entry, "message"),
                   "credentials.api_key") != NULL)
            named = TRUE;
    }
    g_assert_true(named);

    fixture_teardown(&fixture);
}

/* ── Stopping drains ─────────────────────────────────────────────── */

static void
test_stop_drains(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) refusals = NULL;
    g_autofree gchar *config_yaml = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *scope = NULL;
    guint written;

    fixture_setup(&fixture,
        "agents:\n"
        "  - id: one\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n"
        "  - id: two\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n");
    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    config_yaml = agent_state_file(&fixture, "two", "config.yaml");
    scope = g_build_filename(fixture.dir, "state", NULL);
    slow_disk(scope, 200);

    clawt_agent_config_set_from_string(
        clawt_config_get_agent(clawt_daemon_get_config(fixture.daemon), "two"),
        "model.model", "decided-before-stop");
    refusals = clawt_daemon_render_refusals_new();
    clawt_daemon_render_all_agents_into(fixture.daemon, refusals);

    /* Stopped at once, with both renders still queued or in flight. */
    clawt_daemon_stop(fixture.daemon);
    clawt_test_daemon_stopped();

    /* Written before stop returned: what the daemon last decided. */
    written = renames_total();
    g_assert_cmpuint(renames_of(config_yaml), ==, 1);
    g_assert_true(g_file_get_contents(config_yaml, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "decided-before-stop"));

    /* And nothing after it. */
    while (g_main_context_iteration(fixture.context, FALSE))
        ;
    g_usleep(G_USEC_PER_SEC / 2);
    g_assert_cmpuint(renames_total(), ==, written);

    fixture_teardown(&fixture);
}

/* ── Somebody else's write is kept ───────────────────────────────── */

#define USERS_SOUL "The user's own SOUL.org, written while the default was.\n"

/*
 * SOUL.org is created only when missing.  The worker decides it is
 * missing, and the user writes it before the worker's file lands: the
 * user's must survive.  Before the fix, the worker's rename replaced it
 * with the 1283-byte default -- the race behind test-daemon's
 * /daemon/agent-show-carries-the-identity-size flake (VENTURE #358 follow-up).
 */
static void
test_scaffold_keeps_a_file_written_meanwhile(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *soul = NULL;
    g_autofree gchar *text = NULL;

    fixture_setup(&fixture,
        "agents:\n"
        "  - id: worker\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n");

    soul = agent_file(&fixture, "worker", "SOUL.org");
    land_meanwhile(soul, USERS_SOUL, FALSE);

    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    /* The user's write did land, in the window. */
    g_assert_cmpint(g_atomic_int_get(&land_fired), ==, 1);

    g_assert_true(g_file_get_contents(soul, &text, NULL, NULL));
    g_assert_cmpstr(text, ==, USERS_SOUL);

    land_meanwhile(NULL, NULL, FALSE);
    fixture_teardown(&fixture);
}

#define USERS_LINE "* A note the user added while the region was written\n"

/*
 * A region is spliced into the file as it is, and written only over that
 * file: a line the user added between the worker's read and its write is
 * read back and kept, and the region is still rewritten.
 */
static void
test_region_keeps_an_edit_made_meanwhile(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) refusals = NULL;
    g_autofree gchar *tools_org = NULL;
    g_autofree gchar *text = NULL;

    fixture_setup(&fixture,
        "agents:\n"
        "  - id: worker\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n");
    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    /* No regions at all: the next render has every one to put back. */
    tools_org = agent_file(&fixture, "worker", "TOOLS.org");
    g_assert_true(g_file_set_contents(tools_org, "#+title: mine\n", -1,
                                      NULL));

    land_meanwhile(tools_org, USERS_LINE, TRUE);

    refusals = clawt_daemon_render_refusals_new();
    clawt_daemon_render_all_agents_into(fixture.daemon, refusals);
    settle(&fixture);
    g_assert_cmpuint(refusals->len, ==, 0);

    g_assert_cmpint(g_atomic_int_get(&land_fired), ==, 1);

    g_assert_true(g_file_get_contents(tools_org, &text, NULL, NULL));
    g_assert_true(g_str_has_prefix(text, "#+title: mine\n"));
    g_assert_nonnull(strstr(text, USERS_LINE));
    g_assert_nonnull(strstr(text, "# BEGIN clawtilla integrations"));

    land_meanwhile(NULL, NULL, FALSE);
    fixture_teardown(&fixture);
}

/* ── A flush runs the daemon's context as the daemon would ────────── */

static void
on_rendered_note_context(ClawtDaemon                *self,
                         const gchar                *agent_id,
                         const ClawtFilePlanOutcome *outcome,
                         gpointer                    data)
{
    GMainContext **seen = data;

    (void)self;
    (void)agent_id;
    (void)outcome;
    *seen = g_main_context_get_thread_default();
}

/*
 * clawt_daemon_render_flush() turns the daemon's context until the
 * queue settles, and what it dispatches must find that context as the
 * thread-default -- as it is when the daemon's own loop runs it -- or a
 * source attached from inside a callback (libsoup does this; so does
 * g_task_new()) lands on a loop nobody runs.  The caller here has not
 * pushed the daemon's context, as an embedder need not.
 */
static void
test_flush_pushes_the_context(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    GMainContext *seen = NULL;
    ClawtFilePlan *plan;

    fixture_setup(&fixture,
        "agents:\n"
        "  - id: plain\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n");
    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    path = g_build_filename(fixture.dir, "flush-probe.txt", NULL);
    plan = clawt_file_plan_new("plain");
    clawt_file_plan_write(plan, path, "probe", 0600, FALSE, 0);
    clawt_daemon_render_enqueue(fixture.daemon, plan,
                                on_rendered_note_context, &seen, NULL);

    g_main_context_pop_thread_default(fixture.context);
    clawt_daemon_render_flush(fixture.daemon);
    g_main_context_push_thread_default(fixture.context);

    g_assert_true(seen == fixture.context);
    g_assert_true(g_file_test(path, G_FILE_TEST_IS_REGULAR));

    fixture_teardown(&fixture);
}

/* ── A plan that is skipped still finishes ───────────────────────── */

static void
on_after(ClawtDaemon *daemon, gpointer data)
{
    (void)daemon;
    *(gboolean *)data = TRUE;
}

static gboolean
wait_for_flag(Fixture *fixture, gboolean *flag)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    while (!*flag && g_get_monotonic_time() < deadline)
        g_main_context_iteration(fixture->context, FALSE);

    return *flag;
}

/*
 * A fleet pass planning an agent whose files are being removed: the
 * enqueue released the pass's reference and never ran @done, so the pass
 * waited for that landing for ever, its holds were never let go, and
 * every reply the gate held from then on waited with it (VENTURE #760).
 */
static void
test_a_purging_agent_lets_the_pass_settle(void)
{
    Fixture fixture = { 0 };
    gboolean settled = FALSE;

    fleet_fixture(&fixture, 4);

    clawt_daemon_render_skip_agent(fixture.daemon, "agent02");
    clawt_daemon_render_fleet_queue(fixture.daemon);
    clawt_daemon_render_after(fixture.daemon,
                              clawt_daemon_render_stamp(fixture.daemon),
                              on_after, &settled, NULL);

    g_assert_true(wait_for_flag(&fixture, &settled));

    clawt_daemon_render_unskip_agent(fixture.daemon, "agent02");
    fixture_teardown(&fixture);
}

/*
 * The same pass planning an agent agent.rename is moving: plan_agent
 * released the reference and said FALSE, and the pass -- reading FALSE
 * as not taken -- released it again, so the pass was freed while the
 * queue and the other agents' plans still used it (VENTURE #759; ASan
 * reports the use after free).
 */
static void
test_a_renaming_agent_is_released_once(void)
{
    Fixture fixture = { 0 };
    gboolean settled = FALSE;

    fleet_fixture(&fixture, 4);

    if (fixture.daemon->renaming == NULL)
        fixture.daemon->renaming = g_hash_table_new_full(g_str_hash,
                                                         g_str_equal,
                                                         g_free, NULL);
    g_hash_table_add(fixture.daemon->renaming, g_strdup("agent01"));
    g_hash_table_add(fixture.daemon->renaming, g_strdup("agent03"));

    clawt_daemon_render_fleet_queue(fixture.daemon);
    clawt_daemon_render_after(fixture.daemon,
                              clawt_daemon_render_stamp(fixture.daemon),
                              on_after, &settled, NULL);
    g_assert_true(wait_for_flag(&fixture, &settled));

    g_hash_table_remove(fixture.daemon->renaming, "agent01");
    g_hash_table_remove(fixture.daemon->renaming, "agent03");
    fixture_teardown(&fixture);
}

/*
 * A plan applied inline (run_now) for an agent being purged runs its
 * @done with nothing written, as a skipped queued one does: an
 * in-process agent.files reads its answer from there.
 */
static void
on_inline_done(ClawtDaemon *daemon, const gchar *agent_id,
               const ClawtFilePlanOutcome *outcome, gpointer data)
{
    (void)daemon;
    (void)agent_id;
    g_assert_true(outcome->failures == NULL || outcome->failures->len == 0);
    /* And it says it was skipped, which "no failures" alone does not. */
    g_assert_true(outcome->skipped);
    (*(guint *)data)++;
}

static void
test_a_skipped_inline_plan_still_answers(void)
{
    Fixture fixture = { 0 };
    guint ran = 0;

    fleet_fixture(&fixture, 1);

    clawt_daemon_render_skip_agent(fixture.daemon, "agent00");
    g_assert_false(clawt_daemon_render_run_now(fixture.daemon,
        clawt_file_plan_new("agent00"), on_inline_done, &ran, NULL));
    g_assert_cmpuint(ran, ==, 1);

    clawt_daemon_render_enqueue(fixture.daemon,
        clawt_file_plan_new("agent00"), on_inline_done, &ran, NULL);
    settle(&fixture);
    g_assert_cmpuint(ran, ==, 2);

    clawt_daemon_render_unskip_agent(fixture.daemon, "agent00");
    fixture_teardown(&fixture);
}

/* ── A reply carries its own refusals, and only those ────────────── */

static guint
refused_count(JsonNode *reply)
{
    JsonObject *payload = clawt_ipc_frame_get_payload(reply);

    return json_array_get_length(json_object_get_array_member(payload,
                                                              "refused"));
}

typedef struct {
    ClawtDaemon *daemon;
    gboolean     queued;
} LaterRequest;

/* The first plan of the pass: another request re-renders the fleet. */
static void
on_plan_queue_another(gpointer data)
{
    LaterRequest *later = data;

    if (later->queued)
        return;
    later->queued = TRUE;
    clawt_daemon_render_fleet_queue(later->daemon);
}

/*
 * A reply waiting for its renders carried every refusal that landed
 * while it waited: a fleet pass another request queued meanwhile
 * refused the same agent again, and both refusals went into the first
 * reply (VENTURE #828 item 12).  The first pass's writes are slowed so
 * the second pass plans, and refuses, before the first lands.
 */
static void
test_a_reply_carries_only_its_own_refusals(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) request = NULL;
    JsonNode *reply;
    g_autofree gchar *scope = NULL;
    LaterRequest later = { 0 };
    GLogLevelFlags was_fatal;
    guint handler;
    guint warned = 0;
    guint64 stamp;

    fixture_setup(&fixture,
        "agents:\n"
        "  - id: healthy\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n"
        "  - id: broken\n"
        "    runtime:\n      autostart: false\n"
        "    computer:\n      type: none\n"
        "    libreclaw:\n"
        "      session:\n"
        "        persist_dir: /tmp/somewhere-else\n");

    was_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    handler = g_log_set_handler("Clawtilla",
                                G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL |
                                G_LOG_FLAG_RECURSION,
                                count_refused_warnings, &warned);

    g_assert_true(clawt_daemon_start(fixture.daemon, &error));
    g_assert_no_error(error);
    settle(&fixture);

    scope = g_build_filename(fixture.dir, "state", NULL);
    slow_disk(scope, 300);
    later.daemon = fixture.daemon;
    clawt_daemon_render_set_plan_hook(on_plan_queue_another, &later);

    request = clawt_ipc_request_new("control.reload", "t1");
    reply = clawt_ipc_response_new(request,
        json_from_string("{\"refused\":[]}", NULL));
    stamp = clawt_daemon_render_stamp(fixture.daemon);
    clawt_daemon_render_fleet_queue(fixture.daemon);
    reply = clawt_daemon_render_settle_in_process(fixture.daemon, stamp,
                                                  reply);
    clawt_daemon_render_set_plan_hook(NULL, NULL);
    slow_disk(NULL, 0);

    g_assert_true(later.queued);
    g_assert_cmpuint(refused_count(reply), ==, 1);
    json_node_unref(reply);

    settle(&fixture);
    g_log_remove_handler("Clawtilla", handler);
    g_log_set_always_fatal(was_fatal);
    fixture_teardown(&fixture);
}

/*
 * A plan applied inline numbered its failures 0, below every stamp, so
 * no reply could carry them (VENTURE #828 item 11).
 */
static void
test_an_inline_failure_reaches_the_reply(void)
{
    Fixture fixture = { 0 };
    g_autoptr(JsonNode) request = NULL;
    JsonNode *reply;
    g_autofree gchar *blocker = NULL;
    g_autofree gchar *target = NULL;
    ClawtFilePlan *plan;
    GLogLevelFlags was_fatal;
    guint handler;
    guint warned = 0;
    guint64 stamp;

    fleet_fixture(&fixture, 1);

    /* A file where a directory must be: the write cannot happen. */
    blocker = g_build_filename(fixture.dir, "blocker", NULL);
    g_assert_true(g_file_set_contents(blocker, "x", -1, NULL));
    target = g_build_filename(blocker, "inside", "file.txt", NULL);

    plan = clawt_file_plan_new("agent00");
    clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_REFUSE, NULL);
    clawt_file_plan_write(plan, target, "text", 0600, FALSE, 0700);

    was_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    handler = g_log_set_handler("Clawtilla",
                                G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL |
                                G_LOG_FLAG_RECURSION,
                                count_refused_warnings, &warned);

    stamp = clawt_daemon_render_stamp(fixture.daemon);
    g_assert_false(clawt_daemon_render_run_now(fixture.daemon, plan, NULL,
                                               NULL, NULL));

    request = clawt_ipc_request_new("control.reload", "t1");
    reply = clawt_ipc_response_new(request,
        json_from_string("{\"refused\":[]}", NULL));
    reply = clawt_daemon_render_settle_in_process(fixture.daemon, stamp,
                                                  reply);

    g_log_remove_handler("Clawtilla", handler);
    g_log_set_always_fatal(was_fatal);

    g_assert_cmpuint(warned, >=, 1);
    g_assert_cmpuint(refused_count(reply), ==, 1);
    json_node_unref(reply);

    fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/render-queue/reply-carries-only-its-own-refusals",
                    test_a_reply_carries_only_its_own_refusals);
    g_test_add_func("/render-queue/inline-failure-reaches-the-reply",
                    test_an_inline_failure_reaches_the_reply);
    g_test_add_func("/render-queue/purging-agent-lets-the-pass-settle",
                    test_a_purging_agent_lets_the_pass_settle);
    g_test_add_func("/render-queue/renaming-agent-released-once",
                    test_a_renaming_agent_is_released_once);
    g_test_add_func("/render-queue/start-on-a-renaming-agent-is-refused",
                    test_a_start_on_a_renaming_agent_is_refused);
    g_test_add_func("/render-queue/skipped-inline-plan-answers",
                    test_a_skipped_inline_plan_still_answers);
    g_test_add_func("/render-queue/fleet-render-keeps-the-loop-turning",
                    test_fleet_render_keeps_the_loop_turning);
    g_test_add_func("/render-queue/fleet-planning-keeps-the-loop-turning",
                    test_fleet_planning_keeps_the_loop_turning);
    g_test_add_func("/render-queue/fleet-passes-coalesce",
                    test_fleet_passes_coalesce);
    g_test_add_func("/render-queue/fleet-reply-waits-for-the-pass",
                    test_fleet_reply_waits_for_the_pass);
    g_test_add_func("/render-queue/fleet-refusal-outlives-the-pass",
                    test_fleet_refusal_outlives_the_pass);
    g_test_add_func("/render-queue/start-waits-for-its-render",
                    test_start_waits_for_its_render);
    g_test_add_func("/render-queue/two-changes-one-write",
                    test_two_changes_one_write);
    g_test_add_func("/render-queue/failed-write-is-refused",
                    test_a_failed_write_is_refused);
    g_test_add_func("/render-queue/stop-drains",
                    test_stop_drains);
    g_test_add_func("/render-queue/scaffold-keeps-a-meanwhile-write",
                    test_scaffold_keeps_a_file_written_meanwhile);
    g_test_add_func("/render-queue/flush-pushes-the-context",
                    test_flush_pushes_the_context);
    g_test_add_func("/render-queue/region-keeps-a-meanwhile-edit",
                    test_region_keeps_an_edit_made_meanwhile);

    return g_test_run();
}
