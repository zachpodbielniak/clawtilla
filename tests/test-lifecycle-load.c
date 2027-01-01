/*
 * test-lifecycle-load.c - Stops, starts and requests that overlap
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A stop used to wait for its process by iterating the daemon's loop from
 * inside the request that asked for it.  What that served could wait in
 * the same way, and nothing could end before what it had started: the
 * oldest request was answered last or not at all, a second stop killed
 * the process the first one's caller had just started, and a save made in
 * the inner request was counted as the outer's (VENTURE #1022, #1023,
 * #1024).  Each case here overlaps two or more of them on purpose.
 *
 * The agents are a script that takes its time to go on SIGTERM.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

/* How long the script takes to go, in whole tenths of a second. */
#define SLOW_EXIT "0.7"
#define SLOW_EXIT_US (700 * 1000)

/* ── A runtime that only counts ──────────────────────────────────── */

#define TEST_TYPE_COUNTER (test_counter_get_type())
G_DECLARE_FINAL_TYPE(TestCounter, test_counter, TEST, COUNTER,
                     ClawtAgentRuntime)

struct _TestCounter {
    ClawtAgentRuntime parent_instance;

    guint starts;
};

G_DEFINE_FINAL_TYPE(TestCounter, test_counter, CLAWT_TYPE_AGENT_RUNTIME)

static gboolean
counter_start(ClawtAgentRuntime *runtime, GError **error)
{
    (void)error;
    TEST_COUNTER(runtime)->starts++;
    return TRUE;
}

static void
counter_stop(ClawtAgentRuntime *runtime)
{
    (void)runtime;
}

static gboolean
counter_is_alive(ClawtAgentRuntime *runtime)
{
    (void)runtime;
    return FALSE;
}

static void
test_counter_class_init(TestCounterClass *klass)
{
    ClawtAgentRuntimeClass *runtime_class = CLAWT_AGENT_RUNTIME_CLASS(klass);

    runtime_class->start = counter_start;
    runtime_class->stop = counter_stop;
    runtime_class->is_alive = counter_is_alive;
}

static void
test_counter_init(TestCounter *self)
{
    (void)self;
}

static void
iterate_for(GMainContext *context, gint64 usec)
{
    gint64 until = g_get_monotonic_time() + usec;

    while (g_get_monotonic_time() < until) {
        g_main_context_iteration(context, FALSE);
        g_usleep(1000);
    }
}

/*
 * A start by hand while a restart waits out its backoff is that restart:
 * a timer left behind it fired after the runtime had been stopped, and
 * after it had been freed (VENTURE #1022).
 */
static void
test_a_start_ends_the_backoff(void)
{
    g_autoptr(TestCounter) counter = g_object_new(TEST_TYPE_COUNTER, NULL);
    ClawtAgentRuntime *runtime = CLAWT_AGENT_RUNTIME(counter);

    clawt_agent_runtime_set_restart_policy(runtime, CLAWT_RESTART_ON_FAILURE,
                                           1, 10);

    g_assert_true(clawt_agent_runtime_start(runtime, NULL));
    clawt_agent_runtime_record_exit(runtime, FALSE, "one");
    g_assert_true(clawt_agent_runtime_start(runtime, NULL));

    /* Up, and staying up: nothing starts it a second time. */
    iterate_for(NULL, 3 * G_USEC_PER_SEC);
    g_assert_cmpuint(counter->starts, ==, 2);

    clawt_agent_runtime_record_exit(runtime, FALSE, "again");
    g_assert_true(clawt_agent_runtime_start(runtime, NULL));
    clawt_agent_runtime_record_exit(runtime, FALSE, "two");
    g_assert_cmpuint(counter->starts, ==, 3);

    clawt_agent_runtime_stop(runtime);
    iterate_for(NULL, 5 * G_USEC_PER_SEC);
    g_assert_cmpuint(counter->starts, ==, 3);

}

/* ── The script, and a daemon of agents that are it ──────────────── */

typedef struct {
    gchar        *dir;
    gchar        *script;
    gchar        *config_path;
    GMainContext *context;
    ClawtDaemon  *daemon;
    ClawtClient  *client;
} Fixture;

/* In the foreground and short, so nothing of it outlives it. */
static gchar *
write_script(const gchar *dir)
{
    gchar *path = g_build_filename(dir, "slow-libreclaw", NULL);

    g_assert_true(g_file_set_contents(path,
        "#!/bin/bash\n"
        "[[ -e \"${0%/*}/crash\" ]] && exit 3\n"
        "trap 'sleep " SLOW_EXIT "; exit 0' TERM\n"
        "while :; do sleep 0.05; done\n", -1, NULL));
    g_assert_cmpint(g_chmod(path, 0700), ==, 0);
    return path;
}

static void
fixture_setup(Fixture *fixture, const gchar *agents)
{
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *socket = NULL;
    g_autoptr(GError) error = NULL;

    memset(fixture, 0, sizeof *fixture);
    fixture->dir = g_dir_make_tmp("clawt-load-XXXXXX", NULL);
    g_assert_nonnull(fixture->dir);
    fixture->script = write_script(fixture->dir);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);

    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "  exchange_dir: \"%s/exchange\"\n"
        "  libreclaw_binary: \"%s\"\n"
        "%s",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        fixture->dir, fixture->script, agents);
    g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1, NULL));

    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);
    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);
    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);
    clawt_daemon_render_flush(fixture->daemon);
    clawt_store_writer_flush_removals();

    socket = g_build_filename(fixture->dir, "daemon.sock", NULL);
    fixture->client = clawt_client_new(socket);
    g_assert_true(clawt_client_connect(fixture->client, &error));
    g_assert_no_error(error);
}

static void
fixture_teardown(Fixture *fixture)
{
    g_clear_object(&fixture->client);
    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);

    while (g_main_context_iteration(fixture->context, FALSE))
        ;
    g_main_context_pop_thread_default(fixture->context);
    g_main_context_unref(fixture->context);

    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
    g_free(fixture->script);
    g_free(fixture->config_path);
}

typedef struct {
    gboolean  done;
    JsonNode *reply;
    GError   *error;
} Ask;

static void
on_answered(GObject *source, GAsyncResult *result, gpointer data)
{
    Ask *ask = data;

    ask->reply = clawt_client_request_finish(CLAWT_CLIENT(source), result,
                                             &ask->error);
    ask->done = TRUE;
}

static void
ask_begin(Fixture *fixture, Ask *ask, const gchar *kind, const gchar *agent)
{
    g_autofree gchar *json = g_strdup_printf("{\"agent\":\"%s\"}", agent);

    memset(ask, 0, sizeof *ask);
    clawt_client_request_async(fixture->client, kind,
                               json_from_string(json, NULL), NULL,
                               on_answered, ask);
}

static void
ask_wait(Fixture *fixture, Ask *ask, gint seconds)
{
    gint64 deadline = g_get_monotonic_time() + seconds * G_USEC_PER_SEC;

    while (!ask->done) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        if (!g_main_context_iteration(fixture->context, FALSE))
            g_usleep(1000);
    }
}

static void
ask_clear(Ask *ask)
{
    g_clear_pointer(&ask->reply, json_node_unref);
    g_clear_error(&ask->error);
}

static void
ask_ok(Fixture *fixture, const gchar *kind, const gchar *agent)
{
    Ask ask;

    ask_begin(fixture, &ask, kind, agent);
    ask_wait(fixture, &ask, 30);
    g_assert_no_error(ask.error);
    ask_clear(&ask);
}

static ClawtAgent *
agent_of(Fixture *fixture, const gchar *id)
{
    return clawt_agent_manager_get(clawt_daemon_get_agents(fixture->daemon),
                                   id);
}

static gint
pid_of(Fixture *fixture, const gchar *id)
{
    return (gint)clawt_agent_runtime_get_pid(
        clawt_agent_get_runtime(agent_of(fixture, id)));
}

static void
assert_up(Fixture *fixture, const gchar *id)
{
    gint pid = pid_of(fixture, id);

    g_assert_cmpint(clawt_agent_get_state(agent_of(fixture, id)), ==,
                    CLAWT_AGENT_STATE_STARTING);
    g_assert_cmpint(pid, >, 0);
    g_assert_cmpint(kill(pid, 0), ==, 0);
}

/* ── One process, whichever stop is waiting ──────────────────────── */

typedef struct {
    gboolean restarted;
    guint    exits;
} Again;

static void
start_again(ClawtAgentRuntime *runtime, gboolean clean, const gchar *detail,
            gpointer data)
{
    Again *again = data;

    (void)clean;
    (void)detail;

    again->exits++;
    if (!again->restarted) {
        again->restarted = TRUE;
        g_assert_true(clawt_agent_runtime_start(runtime, NULL));
    }
}

/*
 * Started again from inside the wait of its own stop: the stop is over
 * then, and the new process is not the one it was asked to end.
 */
static void
test_a_stop_spares_what_came_after(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-load-XXXXXX", NULL);
    g_autofree gchar *script = write_script(dir);
    g_autofree gchar *yaml = g_build_filename(dir, "config.yaml", NULL);
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtProcessRuntime) process = NULL;
    ClawtAgentRuntime *runtime;
    Again again = { FALSE, 0 };
    gint64 began;
    gint pid;

    g_assert_true(g_file_set_contents(yaml, "agents:\n  - id: a\n", -1,
                                      NULL));
    config = clawt_config_load(yaml, NULL);
    g_assert_nonnull(config);
    process = clawt_process_runtime_new(clawt_config_get_agent(config, "a"),
                                        "/dev/null");
    runtime = CLAWT_AGENT_RUNTIME(process);
    clawt_process_runtime_set_binary(process, script);
    clawt_agent_runtime_set_restart_policy(runtime, CLAWT_RESTART_NEVER, 1,
                                           1);
    g_assert_true(clawt_agent_runtime_start(runtime, NULL));
    iterate_for(NULL, 200 * 1000);

    g_signal_connect(runtime, "exited", G_CALLBACK(start_again), &again);
    began = g_get_monotonic_time();
    clawt_agent_runtime_stop(runtime);

    /* The grace is five seconds, and none of it was spent on the new one. */
    g_assert_cmpint(g_get_monotonic_time() - began, <, 4 * G_USEC_PER_SEC);
    g_assert_true(again.restarted);
    iterate_for(NULL, 200 * 1000);
    g_assert_cmpuint(again.exits, ==, 1);
    g_assert_true(clawt_agent_runtime_is_alive(runtime));
    pid = (gint)clawt_agent_runtime_get_pid(runtime);
    g_assert_cmpint(kill(pid, 0), ==, 0);

    clawt_agent_runtime_stop(runtime);
    g_assert_cmpint(kill(pid, 0), !=, 0);
    g_clear_object(&process);
    iterate_for(NULL, 50 * 1000);
    clawt_test_remove_tree(dir);
}

/* ── Requests ────────────────────────────────────────────────────── */

/*
 * Restarts, resets, a stop and a removal, all at once and of agents that
 * take their time: every one is answered, and soon.  Nested waits had
 * the first of these wait for all the rest, and those that met an agent
 * still stopping were refused with it.
 */
static void
test_every_request_is_answered(void)
{
    static const gchar *const kinds[] = {
        "agent.restart", "agent.reset", "agent.restart", "agent.restart",
        "agent.reset"
    };
    static const gchar *const agents[] = { "a", "b", "c" };
    Fixture fixture;
    Ask asks[G_N_ELEMENTS(agents)][G_N_ELEMENTS(kinds)];
    Ask removal;
    Ask stop;
    guint i;
    guint j;

    fixture_setup(&fixture, "agents:\n  - id: a\n  - id: b\n  - id: c\n"
                            "  - id: d\n  - id: e\n");
    for (i = 0; i < 5; i++) {
        gchar id[2] = { (gchar)('a' + i), '\0' };

        ask_ok(&fixture, "agent.start", id);
    }

    for (j = 0; j < G_N_ELEMENTS(kinds); j++) {
        for (i = 0; i < G_N_ELEMENTS(agents); i++) {
            ask_begin(&fixture, &asks[i][j], kinds[j], agents[i]);
            iterate_for(fixture.context, 30 * 1000);
        }
    }
    ask_begin(&fixture, &removal, "agent.remove", "d");
    ask_begin(&fixture, &stop, "agent.stop", "e");

    for (i = 0; i < G_N_ELEMENTS(agents); i++) {
        for (j = 0; j < G_N_ELEMENTS(kinds); j++) {
            ask_wait(&fixture, &asks[i][j], 25);
            g_assert_no_error(asks[i][j].error);
            ask_clear(&asks[i][j]);
        }
        assert_up(&fixture, agents[i]);
    }
    ask_wait(&fixture, &removal, 25);
    g_assert_no_error(removal.error);
    ask_clear(&removal);
    ask_wait(&fixture, &stop, 25);
    g_assert_no_error(stop.error);
    ask_clear(&stop);

    g_assert_null(agent_of(&fixture, "d"));
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "e")), ==,
                    CLAWT_AGENT_STATE_STOPPED);
    g_assert_cmpuint(g_hash_table_size(fixture.daemon->relaunches), ==, 0);
    g_assert_cmpuint(g_hash_table_size(fixture.daemon->stopping), ==, 0);

    fixture_teardown(&fixture);
}

/* A stop is the last word: what was bringing the agent up again gives in. */
static void
test_a_stop_ends_a_restart(void)
{
    Fixture fixture;
    Ask restart;
    Ask reset;
    Ask waiting;
    Ask stop;
    Ask stop_b;

    fixture_setup(&fixture, "agents:\n  - id: a\n  - id: b\n");
    /* on a loaded machine too, b's reset is not over when its stop comes */
    fixture.daemon->reset_delay_ms = 1500;
    ask_ok(&fixture, "agent.start", "a");
    ask_ok(&fixture, "agent.start", "b");

    ask_begin(&fixture, &restart, "agent.restart", "a");
    ask_begin(&fixture, &waiting, "agent.reset", "a");
    ask_begin(&fixture, &reset, "agent.reset", "b");
    iterate_for(fixture.context, 100 * 1000);
    ask_begin(&fixture, &stop, "agent.stop", "a");
    ask_begin(&fixture, &stop_b, "agent.stop", "b");
    ask_wait(&fixture, &stop, 20);
    g_assert_no_error(stop.error);
    ask_clear(&stop);
    ask_wait(&fixture, &stop_b, 20);
    g_assert_no_error(stop_b.error);
    ask_clear(&stop_b);

    ask_wait(&fixture, &restart, 20);
    g_assert_error(restart.error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE);
    g_assert_nonnull(strstr(restart.error->message, "stopped"));
    ask_clear(&restart);
    ask_wait(&fixture, &waiting, 20);
    g_assert_error(waiting.error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE);
    ask_clear(&waiting);

    /* A reset did what it was asked, and says the agent stayed down. */
    ask_wait(&fixture, &reset, 20);
    g_assert_no_error(reset.error);
    g_assert_false(json_object_get_boolean_member(
        json_node_get_object(reset.reply), "restarted"));
    ask_clear(&reset);

    iterate_for(fixture.context, 300 * 1000);
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "a")), ==,
                    CLAWT_AGENT_STATE_STOPPED);
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "b")), ==,
                    CLAWT_AGENT_STATE_STOPPED);

    fixture_teardown(&fixture);
}

/*
 * A session that is to be dropped finds its agent on the way down: it is
 * not started again by that, once the operator's stop is over.
 */
static void
test_a_fresh_session_leaves_a_stop_alone(void)
{
    Fixture fixture;
    gint64 deadline;
    Ask stop;

    fixture_setup(&fixture, "agents:\n  - id: a\n");
    ask_ok(&fixture, "agent.start", "a");
    iterate_for(fixture.context, 200 * 1000);

    ask_begin(&fixture, &stop, "agent.stop", "a");
    iterate_for(fixture.context, 100 * 1000);
    g_assert_true(g_hash_table_contains(fixture.daemon->stopping, "a"));
    clawt_daemon_fresh_session(fixture.daemon, "a");

    ask_wait(&fixture, &stop, 20);
    g_assert_no_error(stop.error);
    ask_clear(&stop);

    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (fixture.daemon->session_jobs > 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, FALSE);
    }
    iterate_for(fixture.context, 200 * 1000);
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "a")), ==,
                    CLAWT_AGENT_STATE_STOPPED);

    /* And one that is running comes back, as it always did. */
    ask_ok(&fixture, "agent.start", "a");
    clawt_daemon_fresh_session(fixture.daemon, "a");
    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (fixture.daemon->session_jobs > 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, FALSE);
    }
    /* Asked to start by then, and its socket and files are a worker's. */
    deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (clawt_daemon_start_pending(fixture.daemon, "a")) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, FALSE);
    }
    assert_up(&fixture, "a");

    fixture_teardown(&fixture);
}

/* Whoever waits when the daemon stops is told, not left. */
static void
test_a_stopping_daemon_answers(void)
{
    Fixture fixture;
    Ask restart;
    Ask behind;
    Ask reset;
    Ask slow;

    fixture_setup(&fixture, "agents:\n  - id: a\n  - id: b\n  - id: c\n");
    ask_ok(&fixture, "agent.start", "a");
    ask_ok(&fixture, "agent.start", "b");

    ask_begin(&fixture, &restart, "agent.restart", "a");
    ask_begin(&fixture, &behind, "agent.reset", "a");
    /* Not running, so it is with its worker, on a slow disk, by then. */
    fixture.daemon->reset_delay_ms = 3000;
    ask_begin(&fixture, &slow, "agent.reset", "c");
    ask_begin(&fixture, &reset, "agent.reset", "b");
    iterate_for(fixture.context, 100 * 1000);
    clawt_daemon_stop(fixture.daemon);

    ask_wait(&fixture, &restart, 10);
    ask_wait(&fixture, &reset, 10);
    g_assert_nonnull(restart.error);
    g_assert_nonnull(reset.error);
    /* The daemon's own words, not the connection going away. */
    g_assert_nonnull(strstr(restart.error->message, "the daemon is stopping"));
    g_assert_nonnull(strstr(reset.error->message, "the daemon is stopping"));
    ask_wait(&fixture, &behind, 10);
    g_assert_nonnull(behind.error);
    g_assert_nonnull(strstr(behind.error->message, "the daemon is stopping"));
    ask_clear(&behind);
    ask_wait(&fixture, &slow, 10);
    g_assert_nonnull(slow.error);
    g_assert_nonnull(strstr(slow.error->message, "the daemon is stopping"));
    ask_clear(&slow);
    ask_clear(&restart);
    ask_clear(&reset);
    g_assert_cmpuint(fixture.daemon->stops_waiting, ==, 0);

    fixture_teardown(&fixture);
}

/*
 * One that crashed has no process left to exit, so nothing else says the
 * stop is over: it stayed "stopping", and every verb refused it.
 */
static void
test_a_crashed_agent_can_be_stopped(void)
{
    Fixture fixture;
    g_autofree gchar *crash = NULL;
    gint64 deadline;

    fixture_setup(&fixture, "agents:\n  - id: a\n");
    crash = g_build_filename(fixture.dir, "crash", NULL);
    ask_ok(&fixture, "agent.start", "a");
    iterate_for(fixture.context, 200 * 1000);
    g_assert_true(g_file_set_contents(crash, "", -1, NULL));
    kill(pid_of(&fixture, "a"), SIGKILL);

    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (clawt_agent_get_state(agent_of(&fixture, "a")) !=
               CLAWT_AGENT_STATE_ERROR) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_main_context_iteration(fixture.context, FALSE);
    }

    ask_ok(&fixture, "agent.stop", "a");
    g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, "a")), ==,
                    CLAWT_AGENT_STATE_STOPPED);

    fixture_teardown(&fixture);
}

/*
 * clawt-test: serial /lifecycle-load/daemon/stops-them-together
 *
 * Six agents that each take SLOW_EXIT go in about that, not in six of it.
 */
static void
test_a_fleet_stops_together(void)
{
    Fixture fixture;
    gint64 began;
    guint i;

    fixture_setup(&fixture, "agents:\n  - id: a\n  - id: b\n  - id: c\n"
                            "  - id: d\n  - id: e\n  - id: f\n");
    for (i = 0; i < 6; i++) {
        gchar id[2] = { (gchar)('a' + i), '\0' };

        ask_ok(&fixture, "agent.start", id);
    }
    iterate_for(fixture.context, 300 * 1000);

    began = g_get_monotonic_time();
    clawt_agent_manager_stop_all(clawt_daemon_get_agents(fixture.daemon));
    g_assert_cmpint(g_get_monotonic_time() - began, <, 4 * SLOW_EXIT_US);

    for (i = 0; i < 6; i++) {
        gchar id[2] = { (gchar)('a' + i), '\0' };

        g_assert_cmpint(clawt_agent_get_state(agent_of(&fixture, id)), ==,
                        CLAWT_AGENT_STATE_STOPPED);
    }

    fixture_teardown(&fixture);
}

/*
 * A request served from inside another collects its own saves, and the
 * outer one goes on collecting: the inner answered before its save had
 * landed, and the outer waited for one it had not made.
 */
static void
test_saves_belong_to_who_made_them(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-load-XXXXXX", NULL);
    g_autofree gchar *yaml = g_build_filename(dir, "config.yaml", NULL);
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GPtrArray) outer = NULL;
    g_autoptr(GPtrArray) inner = NULL;

    g_assert_true(g_file_set_contents(yaml, "agents:\n  - id: a\n", -1,
                                      NULL));
    config = clawt_config_load(yaml, NULL);
    clawt_config_set_save_context(config, g_main_context_default());

    g_assert_false(clawt_config_is_capturing_saves(config));
    g_assert_true(clawt_config_capture_saves(config));
    g_assert_true(clawt_config_save(config, NULL));

    g_assert_true(clawt_config_capture_saves(config));
    g_assert_true(clawt_config_save(config, NULL));
    inner = clawt_config_take_captured_saves(config);
    g_assert_cmpuint(inner->len, ==, 1);

    g_assert_true(clawt_config_is_capturing_saves(config));
    g_assert_true(clawt_config_save(config, NULL));
    outer = clawt_config_take_captured_saves(config);
    g_assert_cmpuint(outer->len, ==, 2);
    g_assert_true(g_ptr_array_index(outer, 0) != g_ptr_array_index(inner, 0));
    g_assert_false(clawt_config_is_capturing_saves(config));

    clawt_config_wait_for_saves(config);
    g_clear_object(&config);
    clawt_test_remove_tree(dir);
}

int
main(int argc, char **argv)
{
    g_autofree gchar *data = g_dir_make_tmp("clawt-load-data-XXXXXX", NULL);
    g_autofree gchar *runtime = g_build_filename(data, "run", NULL);
    gint status;

    g_setenv("XDG_DATA_HOME", data, TRUE);
    g_assert_cmpint(g_mkdir(runtime, 0700), ==, 0);
    g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
    clawt_test_init(&argc, &argv);
    /* a crash warns, and so does an agent told to go twice */
    g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR);

    g_test_add_func("/lifecycle-load/runtime/a-start-ends-the-backoff",
                    test_a_start_ends_the_backoff);
    g_test_add_func("/lifecycle-load/runtime/a-stop-spares-the-next",
                    test_a_stop_spares_what_came_after);
    g_test_add_func("/lifecycle-load/requests/every-one-is-answered",
                    test_every_request_is_answered);
    g_test_add_func("/lifecycle-load/requests/a-stop-ends-a-restart",
                    test_a_stop_ends_a_restart);
    g_test_add_func("/lifecycle-load/requests/a-fresh-session-and-a-stop",
                    test_a_fresh_session_leaves_a_stop_alone);
    g_test_add_func("/lifecycle-load/requests/a-stopping-daemon-answers",
                    test_a_stopping_daemon_answers);
    g_test_add_func("/lifecycle-load/stop/one-that-crashed",
                    test_a_crashed_agent_can_be_stopped);
    g_test_add_func("/lifecycle-load/requests/saves-are-their-own",
                    test_saves_belong_to_who_made_them);
    g_test_add_func("/lifecycle-load/daemon/stops-them-together",
                    test_a_fleet_stops_together);

    status = g_test_run();
    clawt_test_remove_tree(data);
    return status;
}
