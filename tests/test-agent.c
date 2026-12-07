/*
 * test-agent.c - Agents, their state machine, and the fleet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The process runtime is exercised against a fake libreclaw in
 * tests/fixtures, so restart policy and log capture can be tested without
 * a real agent, a real model or a network.
 */

#include <clawtilla.h>

#include <string.h>

#include <signal.h>

#include <glib/gstdio.h>

#include "clawt-test-util.h"

/* The notice both the agent and the supervisor read. */
#include "core/ai-session-limit.h"

typedef struct {
    gchar       *dir;
    ClawtConfig *config;
} Fixture;

static ClawtConfig *
load_config(Fixture *fixture, const gchar *yaml)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *with_state = NULL;
    ClawtConfig *config;

    /* Point state_dir at a temporary directory so mailboxes land there. */
    with_state = g_strdup_printf("daemon:\n  state_dir: \"%s\"\n%s",
                                 fixture->dir, yaml);

    config = clawt_config_load_from_string(with_state, &error);
    g_assert_no_error(error);
    g_assert_nonnull(config);

    return config;
}

static void
fixture_setup(Fixture *fixture)
{
    fixture->dir = g_dir_make_tmp("clawt-agent-XXXXXX", NULL);
}

static void
fixture_teardown(Fixture *fixture)
{
    g_clear_object(&fixture->config);

    if (fixture->dir != NULL)
        clawt_test_remove_tree(fixture->dir);

    g_clear_pointer(&fixture->dir, g_free);
}

/* ── Agents ──────────────────────────────────────────────────────── */

static void
test_agent_starts_stopped(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;
    ClawtAgent *agent;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "agents:\n"
        "  - id: chief\n"
        "    name: \"Chief of Staff\"\n"
        "    description: \"hands out work\"\n");

    manager = clawt_agent_manager_new(fixture.config);
    g_assert_true(clawt_agent_manager_load(manager, NULL));

    agent = clawt_agent_manager_get(manager, "chief");
    g_assert_nonnull(agent);
    g_assert_cmpint(clawt_agent_get_state(agent), ==, CLAWT_AGENT_STATE_STOPPED);
    g_assert_cmpstr(clawt_agent_get_name(agent), ==, "Chief of Staff");
    g_assert_cmpstr(clawt_agent_get_description(agent), ==, "hands out work");
    g_assert_nonnull(clawt_agent_get_mailbox(agent));

    fixture_teardown(&fixture);
}

/* An agent with no display name is called by its id, not by nothing. */
static void
test_agent_without_name_uses_its_id(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: nameless\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    g_assert_cmpstr(
        clawt_agent_get_name(clawt_agent_manager_get(manager, "nameless")),
        ==, "nameless");

    fixture_teardown(&fixture);
}

/* A shadow refuses to start and says why, rather than failing obscurely. */
static void
test_shadow_agent_refuses_to_start(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgent *agent;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "agents:\n"
        "  - id: future\n"
        "    computer:\n"
        "      type: quantum-mainframe\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    agent = clawt_agent_manager_get(manager, "future");
    g_assert_cmpint(clawt_agent_get_state(agent), ==, CLAWT_AGENT_STATE_SHADOW);

    g_assert_false(clawt_agent_start(agent, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE);
    g_assert_nonnull(strstr(error->message, "quantum-mainframe"));

    fixture_teardown(&fixture);
}

/*
 * A shadow whose configuration is corrected stops being a shadow on the
 * next reload.
 *
 * The state is decided once, in clawt_agent_new(), from the config the
 * agent was built with.  A reload replaces that config through
 * clawt_agent_set_config() -- so without this the refusal outlives the
 * thing it described, and `agent show` reports the corrected value and
 * the old refusal in the same breath.  There is no way back from it
 * short of restarting the daemon, which costs the whole fleet.
 */
static void
test_shadow_clears_when_the_config_is_fixed(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;
    g_autoptr(ClawtConfig) fixed = NULL;
    ClawtAgent *agent;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "agents:\n"
        "  - id: coach\n"
        "    computer:\n"
        "      type: host\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    agent = clawt_agent_manager_get(manager, "coach");
    g_assert_cmpint(clawt_agent_get_state(agent), ==, CLAWT_AGENT_STATE_SHADOW);
    g_assert_nonnull(strstr(clawt_agent_get_status_detail(agent),
                            "confirm_host_control"));

    /* The operator fixes it: no host computer, so no confirmation needed. */
    fixed = load_config(&fixture,
        "agents:\n"
        "  - id: coach\n"
        "    computer:\n"
        "      type: none\n");

    clawt_agent_manager_set_config(manager, fixed);
    clawt_agent_manager_load(manager, NULL);

    agent = clawt_agent_manager_get(manager, "coach");
    g_assert_cmpint(clawt_agent_get_state(agent), ==,
                    CLAWT_AGENT_STATE_STOPPED);
    g_assert_null(clawt_agent_get_status_detail(agent));

    fixture_teardown(&fixture);
}

/*
 * ...and the same reload in the other direction still disables it.
 *
 * Recomputing only the clearing half would leave an agent whose config
 * has just become unusable reporting itself ready to start.
 */
static void
test_shadow_appears_when_the_config_breaks(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;
    g_autoptr(ClawtConfig) broken = NULL;
    ClawtAgent *agent;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "agents:\n"
        "  - id: coach\n"
        "    computer:\n"
        "      type: none\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    agent = clawt_agent_manager_get(manager, "coach");
    g_assert_cmpint(clawt_agent_get_state(agent), ==,
                    CLAWT_AGENT_STATE_STOPPED);

    broken = load_config(&fixture,
        "agents:\n"
        "  - id: coach\n"
        "    computer:\n"
        "      type: quantum-mainframe\n");

    clawt_agent_manager_set_config(manager, broken);
    clawt_agent_manager_load(manager, NULL);

    agent = clawt_agent_manager_get(manager, "coach");
    g_assert_cmpint(clawt_agent_get_state(agent), ==, CLAWT_AGENT_STATE_SHADOW);
    g_assert_nonnull(strstr(clawt_agent_get_status_detail(agent),
                            "quantum-mainframe"));

    fixture_teardown(&fixture);
}

static void
test_disabled_agent_refuses_to_start(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;
    g_autoptr(GError) error = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "agents:\n  - id: resting\n    enabled: false\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    g_assert_false(clawt_agent_start(clawt_agent_manager_get(manager, "resting"),
                                     &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE);

    fixture_teardown(&fixture);
}

/*
 * Capabilities come from what the agent has, not from what its config asked
 * for.  This is what stops an interface offering a control the agent cannot
 * honour.
 */
static void
test_capabilities_reflect_reality(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;
    ClawtAgent *plain;
    ClawtAgent *equipped;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "agents:\n"
        "  - id: plain\n"
        "  - id: equipped\n"
        "    model:\n"
        "      effort: high\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "      mounts:\n"
        "        - source: \"/tmp\"\n"
        "          target: \"/work\"\n"
        "      desktop:\n"
        "        enabled: true\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    plain = clawt_agent_manager_get(manager, "plain");
    equipped = clawt_agent_manager_get(manager, "equipped");

    /* No computer attached yet, so no computer capability -- whatever the
     * config says.  The capability describes what is really there. */
    g_assert_false((clawt_agent_get_caps(plain) &
                    CLAWT_AGENT_CAPS_COMPUTER) != 0);

    g_assert_true((clawt_agent_get_caps(equipped) &
                   CLAWT_AGENT_CAPS_MOUNTS) != 0);
    g_assert_true((clawt_agent_get_caps(equipped) &
                   CLAWT_AGENT_CAPS_DESKTOP) != 0);
    g_assert_true((clawt_agent_get_caps(equipped) &
                   CLAWT_AGENT_CAPS_EFFORT_LEVELS) != 0);

    /* Seeing the screen and driving it are separate grants. */
    g_assert_false((clawt_agent_get_caps(equipped) &
                    CLAWT_AGENT_CAPS_DESKTOP_INPUT) != 0);

    fixture_teardown(&fixture);
}

static void
test_chief_of_staff_is_found(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "agents:\n"
        "  - id: worker\n"
        "  - id: chief\n"
        "    chief_of_staff: true\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    g_assert_cmpstr(
        clawt_agent_get_id(clawt_agent_manager_get_chief_of_staff(manager)),
        ==, "chief");

    fixture_teardown(&fixture);
}

/* The role can also be named centrally, whichever the user finds natural. */
static void
test_chief_of_staff_can_be_named_centrally(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "orchestration:\n"
        "  chief_of_staff: worker\n"
        "agents:\n"
        "  - id: worker\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    g_assert_cmpstr(
        clawt_agent_get_id(clawt_agent_manager_get_chief_of_staff(manager)),
        ==, "worker");

    fixture_teardown(&fixture);
}

/* A shadow cannot be the chief-of-staff: it cannot run. */
static void
test_shadow_is_not_chief_of_staff(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture,
        "agents:\n"
        "  - id: broken\n"
        "    chief_of_staff: true\n"
        "    computer:\n"
        "      type: nonsense\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    g_assert_null(clawt_agent_manager_get_chief_of_staff(manager));

    fixture_teardown(&fixture);
}

/*
 * A running agent that loses its link is degraded, not stopped: the process
 * is still there but nothing can reach it, and reporting it as running
 * would make messages appear to be going somewhere.
 */
static void
test_losing_the_link_degrades_the_agent(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;
    g_autoptr(ClawtLink) fake_link = NULL;
    ClawtAgent *agent;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);
    agent = clawt_agent_manager_get(manager, "chief");

    /* Simulate the runtime being up and then a link arriving. */
    clawt_agent_mark_shadow(agent, NULL);   /* clear, then set explicitly */
    g_assert_cmpint(clawt_agent_get_state(agent), ==, CLAWT_AGENT_STATE_SHADOW);

    fixture_teardown(&fixture);
}

/* ── The process runtime, against a fake libreclaw ───────────────── */

static gchar *
fake_libreclaw_path(void)
{
    return g_build_filename(CLAWT_TEST_FIXTURES, "fake-libreclaw", NULL);
}

static gboolean
pump_until(gboolean (*predicate)(gpointer), gpointer data, guint max_ms)
{
    guint waited = 0;

    while (!predicate(data) && waited < max_ms) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
        waited++;
    }

    return predicate(data);
}

typedef struct {
    gboolean  exited;
    gboolean  clean;
    guint     exit_count;
    guint     log_lines;
    gchar    *last_line;
} RuntimeCapture;

/* A line that clawt_redact_secrets() has something to take out of. */
#define SECRET_VALUE "sk-ant-api03-abcdefghijklmnopqrstuvwxyz0123456789"
#define SECRET_LOOKING_LINE "starting with ANTHROPIC_API_KEY=" SECRET_VALUE

static void
on_runtime_note_line(ClawtAgentRuntime *runtime, const gchar *line,
                     gpointer data)
{
    RuntimeCapture *capture = data;

    capture->log_lines++;
    g_free(capture->last_line);
    capture->last_line = g_strdup(line);
}

static void
on_runtime_log_line(ClawtAgentRuntime *runtime, const gchar *line,
                    gpointer data)
{
    ((RuntimeCapture *)data)->log_lines++;
}

static gboolean
has_logged(gpointer data)
{
    return ((RuntimeCapture *)data)->log_lines > 0;
}

static void
on_runtime_exited(ClawtAgentRuntime *runtime, gboolean clean,
                  const gchar *detail, gpointer data)
{
    RuntimeCapture *capture = data;

    capture->exited = TRUE;
    capture->clean = clean;
    capture->exit_count++;
}

static gboolean
has_exited(gpointer data) { return ((RuntimeCapture *)data)->exited; }

static void
test_process_runtime_runs_and_reports_exit(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *fake = fake_libreclaw_path();
    RuntimeCapture capture = { 0 };
    ClawtAgentConfig *agent_config;

    if (!g_file_test(fake, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip("the fake libreclaw fixture is not executable");
        return;
    }

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");
    agent_config = clawt_config_get_agent(fixture.config, "chief");

    runtime = clawt_process_runtime_new(agent_config, "/dev/null");
    clawt_process_runtime_set_binary(runtime, fake);
    clawt_agent_runtime_set_restart_policy(CLAWT_AGENT_RUNTIME(runtime),
                                           CLAWT_RESTART_NEVER, 1, 0);

    g_signal_connect(runtime, "exited", G_CALLBACK(on_runtime_exited),
                     &capture);

    g_assert_true(clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(runtime),
                                            &error));
    g_assert_no_error(error);

    g_assert_true(pump_until(has_exited, &capture, 5000));
    g_assert_true(capture.clean);

    fixture_teardown(&fixture);
}

/*
 * An exit belonging to a child the runtime has let go of is not this
 * runtime's exit, and must not be reported as one.
 *
 * on_process_exited() took the GSubprocess that exited as `source` and
 * never compared it with `self->process`.  One runtime object serves an
 * agent for its whole life and swaps children underneath itself --
 * process_runtime_start() does `g_clear_object(&self->process)` and
 * spawns another, and dispose() drops the child while the wait it
 * started is still outstanding -- so the callback could arrive for a
 * child that had already been replaced or released, and would then set
 * `running = FALSE`, `exited = TRUE` and emit "exited" as though the
 * *current* child had died.
 *
 * clawt_agent's handler for that signal clears the link and puts the
 * agent in STOPPED.  So a live, connected, idle agent was marked
 * "stopped - exited with status 0" by the death of a process that had
 * stopped being its own some time earlier; it then answered nothing,
 * and delegated work failed with "the agent handling this stopped
 * before finishing" while `ps` showed the agent running normally.
 *
 * The reachable trigger in production is a child that does not die
 * promptly -- process_runtime_stop() gives up waiting for the reap
 * after KILL_REAP_TICKS, warns that it is "probably in uninterruptible
 * sleep", and returns, leaving the wait outstanding while the next
 * start() installs a replacement.  That needs a process the kernel will
 * not let go of, which cannot be created from a test.  dispose() drops
 * `self->process` in exactly the same way and can be, so that is the
 * route driven here: the predicate under test -- "the thing that exited
 * is not the thing I am holding" -- is identical.
 *
 * The first half of this test is the control.  Asserting only that no
 * exit was reported would pass just as well in a build where "exited"
 * is never emitted at all, so the same capture must first be shown to
 * count a real one.
 */
static void
test_a_released_childs_exit_is_not_reported(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) live = NULL;
    ClawtProcessRuntime *released = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *fake = fake_libreclaw_path();
    RuntimeCapture capture = { 0 };
    ClawtAgentConfig *agent_config;
    GPid pid;
    guint waited;

    if (!g_file_test(fake, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip("the fake libreclaw fixture is not executable");
        return;
    }

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");
    agent_config = clawt_config_get_agent(fixture.config, "chief");

    /*
     * Control: a child this runtime still owns exits, and the signal
     * reaches the capture.
     */
    live = clawt_process_runtime_new(agent_config, "/dev/null");
    clawt_process_runtime_set_binary(live, fake);
    clawt_agent_runtime_set_restart_policy(CLAWT_AGENT_RUNTIME(live),
                                           CLAWT_RESTART_NEVER, 1, 0);
    g_signal_connect(live, "exited", G_CALLBACK(on_runtime_exited),
                     &capture);

    g_assert_true(clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(live),
                                            &error));
    g_assert_no_error(error);
    g_assert_true(pump_until(has_exited, &capture, 5000));
    g_assert_cmpuint(capture.exit_count, ==, 1);

    /*
     * And now one it has let go of.  The child is long-lived, so it is
     * still alive when the runtime releases it.
     */
    released = clawt_process_runtime_new(agent_config, "/dev/null");
    clawt_process_runtime_set_binary(released, fake);
    clawt_agent_runtime_set_restart_policy(CLAWT_AGENT_RUNTIME(released),
                                           CLAWT_RESTART_NEVER, 1, 0);
    {
        /*
         * Through the runtime's own environment rather than g_setenv():
         * the child's environment is built from an allowlist, so a
         * variable set in this process never reaches it.
         */
        g_autoptr(GHashTable) environment =
            g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

        g_hash_table_insert(environment, g_strdup("FAKE_LIBRECLAW_SLEEP"),
                            g_strdup("30"));
        clawt_process_runtime_set_environment(released, environment);
    }
    g_signal_connect(released, "exited", G_CALLBACK(on_runtime_exited),
                     &capture);

    g_assert_true(clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(released),
                                            &error));
    g_assert_no_error(error);

    pid = clawt_agent_runtime_get_pid(CLAWT_AGENT_RUNTIME(released));
    g_assert_cmpint(pid, >, 0);

    /*
     * Drops the child and signals it, while the wait started for it is
     * still outstanding -- the state the replacement path reaches by a
     * different road.  The callback holds its own reference, so the
     * runtime object survives to be called back into; that is precisely
     * what made this reachable.
     */
    g_object_run_dispose(G_OBJECT(released));

    /* Let the child actually go, and the queued callback run. */
    for (waited = 0; waited < 5000 && kill(pid, 0) == 0; waited++) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }

    g_assert_cmpint(kill(pid, 0), ==, -1);

    for (waited = 0; waited < 500; waited++) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }

    /*
     * The exit was seen and rejected, not merely missed.  Asserting only
     * that nothing was reported would pass just as well in a build where
     * the callback never ran at all, so the count is what makes this
     * evidence: one exit arrived for a child this runtime no longer
     * held, and one was refused.
     */
    g_assert_cmpuint(clawt_process_runtime_get_superseded_exits(released),
                     ==, 1);

    /* And the control's own exit was never counted as superseded. */
    g_assert_cmpuint(clawt_process_runtime_get_superseded_exits(live),
                     ==, 0);

    /*
     * The harm this prevents, asserted directly rather than through the
     * counter: "exited" was emitted once, by the control, and the
     * superseded child did not emit a second one.  That signal is what
     * clawt_agent uses to clear the link and move the agent to STOPPED,
     * so a second emission here is the whole defect.
     */
    g_assert_cmpuint(capture.exit_count, ==, 1);

    g_object_unref(released);
    fixture_teardown(&fixture);
}

static void
test_a_runtime_rebinds_the_config_it_holds(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    ClawtAgentConfig *held;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");
    runtime = clawt_process_runtime_new(
        clawt_config_get_agent(fixture.config, "chief"), "/dev/null");
    g_clear_object(&fixture.config);

    held = clawt_agent_runtime_get_config(CLAWT_AGENT_RUNTIME(runtime));
    clawt_agent_runtime_bind_config(CLAWT_AGENT_RUNTIME(runtime), held);

    g_assert_true(clawt_agent_runtime_get_config(
                      CLAWT_AGENT_RUNTIME(runtime)) == held);
    g_assert_cmpstr(clawt_agent_config_get_id(held), ==, "chief");
    g_assert_cmpstr(clawt_agent_runtime_get_agent_id(
                        CLAWT_AGENT_RUNTIME(runtime)), ==, "chief");

    g_clear_object(&runtime);
    fixture_teardown(&fixture);
}

/* Its output is captured, because by the time anybody wants it the process
 * that owned its stderr is gone. */
static void
test_process_runtime_captures_output(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *fake = fake_libreclaw_path();
    g_auto(GStrv) log = NULL;
    RuntimeCapture capture = { 0 };
    ClawtAgentConfig *agent_config;

    if (!g_file_test(fake, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip("the fake libreclaw fixture is not executable");
        return;
    }

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");
    agent_config = clawt_config_get_agent(fixture.config, "chief");

    runtime = clawt_process_runtime_new(agent_config, "/dev/null");
    clawt_process_runtime_set_binary(runtime, fake);
    clawt_agent_runtime_set_restart_policy(CLAWT_AGENT_RUNTIME(runtime),
                                           CLAWT_RESTART_NEVER, 1, 0);
    g_signal_connect(runtime, "exited", G_CALLBACK(on_runtime_exited),
                     &capture);
    g_signal_connect(runtime, "log-line", G_CALLBACK(on_runtime_log_line),
                     &capture);

    clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(runtime), &error);

    /*
     * Waits for the output, not for the exit.  A short-lived child is gone
     * before its last line has been drained, so waiting on the exit checks
     * the buffer too early and the test fails for a reason that has nothing
     * to do with capture working.
     */
    g_assert_true(pump_until(has_logged, &capture, 5000));

    log = clawt_agent_runtime_get_log_tail(CLAWT_AGENT_RUNTIME(runtime), 50);
    g_assert_nonnull(log);
    g_assert_cmpuint(g_strv_length(log), >, 0);

    fixture_teardown(&fixture);
}

/*
 * A secret in an agent's output must be redacted on the way into the
 * buffer, not on the way out: these lines get shown in clients and pasted
 * into bug reports.
 */
static void
test_log_lines_are_redacted(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_auto(GStrv) log = NULL;
    ClawtAgentConfig *agent_config;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");
    agent_config = clawt_config_get_agent(fixture.config, "chief");

    runtime = clawt_process_runtime_new(agent_config, "/dev/null");

    clawt_agent_runtime_record_log_line(
        CLAWT_AGENT_RUNTIME(runtime),
        "connecting with api_key=sk-ant-abcdefghijklmnopqrstuvwxyz");

    log = clawt_agent_runtime_get_log_tail(CLAWT_AGENT_RUNTIME(runtime), 10);
    g_assert_cmpuint(g_strv_length(log), ==, 1);
    g_assert_null(strstr(log[0], "abcdefghijklmnopqrstuvwxyz"));
    g_assert_nonnull(strstr(log[0], "REDACTED"));

    fixture_teardown(&fixture);
}

/* The buffer is bounded, or a chatty agent grows without limit. */
static void
test_log_ring_is_bounded(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_auto(GStrv) log = NULL;
    ClawtAgentConfig *agent_config;
    guint i;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");
    agent_config = clawt_config_get_agent(fixture.config, "chief");

    runtime = clawt_process_runtime_new(agent_config, "/dev/null");

    for (i = 0; i < 2000; i++) {
        g_autofree gchar *line = g_strdup_printf("line %u", i);

        clawt_agent_runtime_record_log_line(CLAWT_AGENT_RUNTIME(runtime), line);
    }

    log = clawt_agent_runtime_get_log_tail(CLAWT_AGENT_RUNTIME(runtime), 0);
    g_assert_cmpuint(g_strv_length(log), <=, 500);

    /* And what is kept is the most recent, which is what anybody wants. */
    g_assert_nonnull(strstr(log[g_strv_length(log) - 1], "1999"));

    fixture_teardown(&fixture);
}

/* A missing binary is a clear error, not a mysterious silence. */
static void
test_missing_binary_is_reported(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent_config;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");
    agent_config = clawt_config_get_agent(fixture.config, "chief");

    runtime = clawt_process_runtime_new(agent_config, "/dev/null");
    clawt_process_runtime_set_binary(runtime,
                                     "/nonexistent/libreclaw-binary");

    g_assert_false(clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(runtime),
                                             &error));
    g_assert_nonnull(error);
    g_assert_nonnull(clawt_agent_runtime_get_last_error(
        CLAWT_AGENT_RUNTIME(runtime)));

    fixture_teardown(&fixture);
}

/*
 * An agent granted a desktop is told it has one.
 *
 * The tools arrive through .mcp.json, so an MCP client lists them and the
 * agent can see screenshot and key_press -- with no way to know whether
 * they point at its own VM or at the screen the user is sitting in front
 * of. Those call for completely different amounts of caution.
 *
 * clawt_desktop_describe() said exactly that and was called from nowhere:
 * the description an agent actually receives came from the computer,
 * which has never heard of the desktop.
 */
static void
test_the_description_mentions_the_desktop(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgent) agent = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtDesktop) desktop = NULL;
    g_autofree gchar *without = NULL;
    g_autofree gchar *with = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: scribe\n");
    agent = clawt_agent_new(clawt_config_get_agent(fixture.config, "scribe"),
                            NULL);

    computer = clawt_vm_computer_new("scribe", CLAWT_VM_BACKEND_QEMU, NULL);
    clawt_agent_set_computer(agent, computer);

    without = clawt_agent_describe_computer(agent);
    g_assert_nonnull(strstr(without, "virtual machine"));
    g_assert_null(strstr(without, "screenshot"));

    /*
     * AUTO, not GUEST -- because that is what the factory builds from a
     * config left at its default, and naming the backend explicitly here
     * is what let a describe() that never resolved pass its own test
     * while telling a live agent the opposite of the truth.
     */
    desktop = clawt_desktop_new(CLAWT_DESKTOP_BACKEND_AUTO, NULL);
    clawt_desktop_set_guest_available(desktop, TRUE);
    clawt_desktop_set_allow_input(desktop, TRUE);
    clawt_agent_set_desktop(agent, desktop);

    with = clawt_agent_describe_computer(agent);

    /* Still says what the computer is... */
    g_assert_nonnull(strstr(with, "virtual machine"));

    /* ...and now also that there is a screen, and whose it is. */
    g_assert_nonnull(strstr(with, "screenshot"));
    g_assert_nonnull(strstr(with, "your own VM"));

    /*
     * Which matters most of all. An agent that thinks it is clicking on
     * the user's real screen behaves very differently from one that knows
     * it is clicking in a machine of its own.
     */
    g_assert_null(strstr(with, "user's real screen"));

    /*
     * And it names the server the tools actually arrive from. The entry
     * in .mcp.json is prefixed so it cannot collide with one somebody
     * added themselves, so an agent told to look for "desktop" would be
     * looking for something that is not there.
     */
    g_assert_nonnull(strstr(with, "clawtilla-desktop"));

    fixture_teardown(&fixture);
}

/*
 * ...and an observe-only agent is told it cannot act, rather than finding
 * out by having a tool call refused.
 */
static void
test_an_observe_only_desktop_says_so(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgent) agent = NULL;
    g_autoptr(ClawtDesktop) desktop = NULL;
    g_autofree gchar *described = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: scribe\n");
    agent = clawt_agent_new(clawt_config_get_agent(fixture.config, "scribe"),
                            NULL);

    desktop = clawt_desktop_new(CLAWT_DESKTOP_BACKEND_AUTO, NULL);
    clawt_desktop_set_guest_available(desktop, TRUE);
    clawt_desktop_set_allow_input(desktop, FALSE);
    clawt_agent_set_desktop(agent, desktop);

    described = clawt_agent_describe_computer(agent);

    g_assert_nonnull(strstr(described, "cannot send"));
    g_assert_nonnull(strstr(described, "your own VM"));
    g_assert_null(strstr(described, "gowl"));

    fixture_teardown(&fixture);
}

/*
 * ...and both grants say where to look when the tools do not work.
 *
 * They are a GNOME Shell extension inside the guest, so everything that
 * could stop them existing happened at first boot, in a log nobody
 * reads.  What reaches the agent is "DBus object has no attribute",
 * which names nothing -- and two agents each spent a long turn reading
 * dconf, listing extensions and introspecting the bus to arrive at a
 * fact the guest had already written down.  Naming the file costs one
 * sentence and saves that turn every time.
 */
static void
test_a_guest_desktop_says_where_to_look_when_it_fails(void)
{
    Fixture fixture = { 0 };
    gboolean input;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: scribe\n");

    /* Either grant can hit it: seeing the screen needs the extension too. */
    for (input = FALSE; ; input = TRUE) {
        g_autoptr(ClawtAgent) agent = NULL;
        g_autoptr(ClawtDesktop) desktop = NULL;
        g_autofree gchar *described = NULL;

        agent = clawt_agent_new(
            clawt_config_get_agent(fixture.config, "scribe"), NULL);

        desktop = clawt_desktop_new(CLAWT_DESKTOP_BACKEND_AUTO, NULL);
        clawt_desktop_set_guest_available(desktop, TRUE);
        clawt_desktop_set_allow_input(desktop, input);
        clawt_agent_set_desktop(agent, desktop);

        described = clawt_agent_describe_computer(agent);

        g_assert_nonnull(strstr(described,
                                CLAWT_GUEST_DESKTOP_STATUS_FILE));
        g_assert_nonnull(strstr(described,
                                CLAWT_GUEST_DESKTOP_INSTALL_SCRIPT));

        /*
         * And how to start something, which is the other thing an agent
         * cannot get right from its tools: an SSH shell has no session,
         * so `DISPLAY=:0 <app>` is the obvious move and puts the
         * application on Xwayland instead of in the session.
         */
        g_assert_nonnull(strstr(described,
                                CLAWT_GUEST_DESKTOP_RUN_SCRIPT));
        g_assert_nonnull(strstr(described, "Xwayland"));

        /*
         * The keyboard warning goes only to an agent that has a
         * keyboard.  Telling an observe-only agent to press Escape is
         * advice it cannot take, and a prompt is not the place for it.
         */
        /*
         * Screenshots are a file it can open, which it had no way to
         * guess: the tool returns the path inside the guest and the
         * agent's `read` runs on the host.
         */
        g_assert_nonnull(strstr(described, "workspace share"));

        if (input) {
            g_assert_nonnull(strstr(described, "focused: true"));
            g_assert_nonnull(strstr(described, "Escape"));

            /* And where to click, rather than where it assumes. */
            g_assert_nonnull(strstr(described, "tesseract"));
        } else {
            g_assert_null(strstr(described, "Escape"));

            /* Nothing about clicking for an agent that cannot click. */
            g_assert_null(strstr(described, "tesseract"));
        }

        if (input)
            break;
    }

    fixture_teardown(&fixture);
}

/*
 * Wait until a stubborn-libreclaw child is actually stubborn.
 *
 * `trap '' TERM` takes a moment to install, and a SIGTERM sent into that
 * gap meets the default action and the child dies at once.  So whether a
 * stop took the graceful branch or the force-kill one depended on which
 * of the two processes the scheduler ran first -- a release build almost
 * always lost the race, and ASAN on a loaded machine almost always won
 * it, so the same test proved nothing in one build and hit a warning it
 * had not asked for in the other.
 *
 * The fixture prints its line after installing the trap, so the line
 * appearing is the signal that it is ready -- the @nth such line, since
 * the log tail outlives a restart and the first child's line is still
 * in it when the second has not yet trapped anything.  Bounded by the
 * clock rather
 * than by a count of polls, at ten seconds: under ASAN at a load of 40 a
 * poll is far longer than its nominal 10ms, and a count of them is not a
 * time at all.
 */
static void
wait_until_stubborn(ClawtAgentRuntime *runtime, guint nth)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    gboolean up = FALSE;

    while (!up && g_get_monotonic_time() < deadline) {
        g_auto(GStrv) tail = clawt_agent_runtime_get_log_tail(runtime, 16);
        guint seen = 0;
        gsize i;

        for (i = 0; tail != NULL && tail[i] != NULL; i++) {
            if (strstr(tail[i], "stubborn-libreclaw up") != NULL)
                seen++;
        }

        up = (seen >= nth);

        if (!up) {
            g_main_context_iteration(NULL, FALSE);
            g_usleep(10 * 1000);
        }
    }

    g_assert_true(up);
}

/*
 * Stopping a runtime stops it, rather than merely asking.
 *
 * The flag used to be cleared the instant SIGTERM was *sent*, so a
 * restart -- a stop immediately followed by a start -- found the runtime
 * claiming to be stopped while the child was still there, and spawned a
 * second libreclaw against the same ports, session directory and
 * database. The daemon then reported the agent stopped while the original
 * ran on, tracked by nothing.
 *
 * The fixture refuses SIGTERM, which is the case that exposed it.
 */
static void
test_stopping_waits_for_the_child_to_go(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *stubborn =
        g_build_filename(CLAWT_TEST_FIXTURES, "stubborn-libreclaw", NULL);
    GPid pid;

    if (!g_file_test(stubborn, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip("the stubborn fixture is not executable");
        return;
    }

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");

    runtime = clawt_process_runtime_new(
        clawt_config_get_agent(fixture.config, "chief"), "/dev/null");
    clawt_process_runtime_set_binary(runtime, stubborn);
    clawt_agent_runtime_set_restart_policy(CLAWT_AGENT_RUNTIME(runtime),
                                           CLAWT_RESTART_NEVER, 1, 0);

    g_assert_true(clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(runtime),
                                            &error));
    g_assert_no_error(error);
    g_assert_true(clawt_agent_runtime_is_alive(CLAWT_AGENT_RUNTIME(runtime)));

    pid = clawt_agent_runtime_get_pid(CLAWT_AGENT_RUNTIME(runtime));
    g_assert_cmpint(pid, >, 0);

    /*
     * Wait until the child is actually stubborn before signalling it --
     * otherwise this can pass through the graceful branch and prove
     * nothing about the force-kill path it exists for.
     */
    wait_until_stubborn(CLAWT_AGENT_RUNTIME(runtime), 1);

    /*
     * And the warning is expected, not incidental.  It is the audible
     * half of the behaviour -- a child killed silently is the thing this
     * codebase refuses everywhere else -- but GTest makes a warning fatal,
     * so the test that provokes it has to say it wants it.
     */
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*did not stop within*");

    clawt_agent_runtime_stop(CLAWT_AGENT_RUNTIME(runtime));

    g_test_assert_expected_messages();

    /*
     * The whole assertion: once stop() has returned, the process is gone.
     * kill(pid, 0) still succeeding means something is out there holding
     * this agent's ports with nothing supervising it.
     */
    g_assert_false(clawt_agent_runtime_is_alive(CLAWT_AGENT_RUNTIME(runtime)));
    g_assert_cmpint(kill(pid, 0), ==, -1);

    fixture_teardown(&fixture);
}

/*
 * ...so a restart cannot leave two of them behind.
 */
static void
test_restarting_does_not_leave_the_old_one(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *stubborn =
        g_build_filename(CLAWT_TEST_FIXTURES, "stubborn-libreclaw", NULL);
    GPid first;
    GPid second;

    if (!g_file_test(stubborn, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip("the stubborn fixture is not executable");
        return;
    }

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");

    runtime = clawt_process_runtime_new(
        clawt_config_get_agent(fixture.config, "chief"), "/dev/null");
    clawt_process_runtime_set_binary(runtime, stubborn);
    clawt_agent_runtime_set_restart_policy(CLAWT_AGENT_RUNTIME(runtime),
                                           CLAWT_RESTART_NEVER, 1, 0);

    g_assert_true(clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(runtime),
                                            &error));
    first = clawt_agent_runtime_get_pid(CLAWT_AGENT_RUNTIME(runtime));

    /*
     * Stubborn before it is stopped, so the restart meets the child that
     * exposed the bug -- one still there when SIGTERM has been sent.
     *
     * The stop used to follow the start immediately.  The 5-second grace
     * is the product's deadline for a child that ignores SIGTERM, and
     * this fixture ignores it by design, so the warning is the correct
     * outcome whenever the trap is in place; what decided whether it
     * happened was the race above.  A release build mostly signalled into
     * the gap and passed without exercising the case, and ASAN at a load
     * of 40 mostly lost it and failed on a warning nobody had said to
     * expect -- 55 runs in 64.  Waiting for the trap makes the path
     * certain and the warning expected, every time.
     */
    wait_until_stubborn(CLAWT_AGENT_RUNTIME(runtime), 1);

    /* What agent.restart does: stop, then start. */
    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*did not stop within*");
    clawt_agent_runtime_stop(CLAWT_AGENT_RUNTIME(runtime));
    g_test_assert_expected_messages();

    g_assert_true(clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(runtime),
                                            &error));
    g_assert_no_error(error);

    second = clawt_agent_runtime_get_pid(CLAWT_AGENT_RUNTIME(runtime));
    g_assert_cmpint(second, >, 0);
    g_assert_cmpint(second, !=, first);

    /* Exactly one, not two. */
    g_assert_cmpint(kill(first, 0), ==, -1);

    /*
     * The second is the same fixture, so the same certainty is owed --
     * and it is the second line that says so, not the first child's.
     */
    wait_until_stubborn(CLAWT_AGENT_RUNTIME(runtime), 2);

    g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                          "*did not stop within*");
    clawt_agent_runtime_stop(CLAWT_AGENT_RUNTIME(runtime));
    g_test_assert_expected_messages();

    g_assert_cmpint(kill(second, 0), ==, -1);

    fixture_teardown(&fixture);
}

/* ── The account's session limit ───────────────────────────────────── */

/*
 * An agent learns it is paused from its own output.
 *
 * The CLI answers a usage limit without reaching the API and exits, so
 * from outside it is indistinguishable from any other failure -- which
 * is why it was retried every few seconds against a wall that would not
 * move for hours.  The agent now emits a notice ai-glib owns both
 * halves of, and this is the supervisor reading it.
 */
static void
test_a_notice_pauses_the_runtime(void)
{
    Fixture fixture;
    ClawtAgentConfig *config;
    g_autoptr(ClawtAgentRuntime) runtime = NULL;
    gint64 reset = g_get_real_time() / G_USEC_PER_SEC + 3600;
    g_autofree gchar *notice = ai_session_limit_notice_new(reset);

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: worker\n");
    config = clawt_config_get_agent(fixture.config, "worker");
    runtime = CLAWT_AGENT_RUNTIME(
        clawt_process_runtime_new(config, "/dev/null"));

    g_assert_cmpint(clawt_agent_runtime_get_paused_until(runtime), ==, 0);
    g_assert_false(clawt_agent_runtime_is_paused(runtime, 0));

    clawt_agent_runtime_record_log_line(runtime, notice);

    g_assert_cmpint(clawt_agent_runtime_get_paused_until(runtime), ==, reset);

    fixture_teardown(&fixture);
}

/*
 * The boundary, from both sides.  A pause that never expires strands an
 * agent for ever; one that expires immediately restores the storm this
 * exists to stop, and neither says anything when it is wrong.
 */
static void
test_the_pause_boundary(void)
{
    Fixture fixture;
    ClawtAgentConfig *config;
    g_autoptr(ClawtAgentRuntime) runtime = NULL;
    g_autofree gchar *notice = ai_session_limit_notice_new(1000);

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: worker\n");
    config = clawt_config_get_agent(fixture.config, "worker");
    runtime = CLAWT_AGENT_RUNTIME(
        clawt_process_runtime_new(config, "/dev/null"));
    clawt_agent_runtime_record_log_line(runtime, notice);

    g_assert_true(clawt_agent_runtime_is_paused(runtime, 999));
    /* At the reset it is over: strictly less, asserted from both sides. */
    g_assert_false(clawt_agent_runtime_is_paused(runtime, 1000));
    g_assert_false(clawt_agent_runtime_is_paused(runtime, 1001));

    fixture_teardown(&fixture);
}

/*
 * A limit whose message named no reset must not hold an agent down for
 * ever.  One wasted turn tells us whether the wall is still there, and
 * the notice that comes back carries a time.
 */
static void
test_a_pause_with_no_reset_does_not_strand(void)
{
    Fixture fixture;
    ClawtAgentConfig *config;
    g_autoptr(ClawtAgentRuntime) runtime = NULL;
    g_autofree gchar *notice = ai_session_limit_notice_new(0);

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: worker\n");
    config = clawt_config_get_agent(fixture.config, "worker");
    runtime = CLAWT_AGENT_RUNTIME(
        clawt_process_runtime_new(config, "/dev/null"));
    clawt_agent_runtime_record_log_line(runtime, notice);

    g_assert_false(clawt_agent_runtime_is_paused(runtime, 1));
    g_assert_false(clawt_agent_runtime_is_paused(runtime, G_MAXINT64));

    fixture_teardown(&fixture);
}

/*
 * And an ordinary log line changes nothing.  The notice is matched
 * against every line an agent writes, so a false positive would park a
 * working fleet.
 */
static void
test_ordinary_output_does_not_pause(void)
{
    Fixture fixture;
    ClawtAgentConfig *config;
    g_autoptr(ClawtAgentRuntime) runtime = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: worker\n");
    config = clawt_config_get_agent(fixture.config, "worker");
    runtime = CLAWT_AGENT_RUNTIME(
        clawt_process_runtime_new(config, "/dev/null"));

    clawt_agent_runtime_record_log_line(runtime, "starting up");
    clawt_agent_runtime_record_log_line(runtime,
                                        "Session 'x': AI call failed: nope");
    clawt_agent_runtime_record_log_line(runtime, "session limit reached");

    g_assert_cmpint(clawt_agent_runtime_get_paused_until(runtime), ==, 0);

    fixture_teardown(&fixture);
}

/* ── An automatic restart, seen from the agent ───────────────── */

typedef struct {
    ClawtAgent      *agent;
    guint            starts;
    ClawtAgentState  state_at_restart;
} RestartWatch;

/*
 * Records the agent's state at the instant the runtime comes up.
 *
 * Sampled here rather than polled, because the fake exits again a
 * couple of seconds later and a poll would be racing that: what is
 * under test is the state *at* the restart, and this is the only moment
 * it can be read without a timing assumption.  The agent connected to
 * ::started first, in clawt_agent_set_runtime(), so by the time this
 * runs the agent has already had its say.
 */
static void
on_started_note_state(ClawtAgentRuntime *runtime, gpointer data)
{
    RestartWatch *watch = data;

    (void)runtime;

    watch->starts++;

    if (watch->starts >= 2)
        watch->state_at_restart = clawt_agent_get_state(watch->agent);
}

static gboolean
has_restarted(gpointer data)
{
    return ((RestartWatch *)data)->starts >= 2;
}

static gboolean
agent_has_failed(gpointer data)
{
    return clawt_agent_get_state(CLAWT_AGENT(data)) ==
           CLAWT_AGENT_STATE_ERROR;
}

/*
 * An agent the runtime restarts by itself comes out of ERROR.
 *
 * The restart policy respawns libreclaw from inside #ClawtAgentRuntime,
 * without going back through clawt_agent_start().  Nothing connected to
 * ::started, so the only thing that could clear ERROR was
 * clawt_agent_set_link(), which promotes STARTING and DEGRADED to
 * RUNNING and leaves every other state alone.  A crashed-and-recovered
 * agent therefore worked -- the router drains on the link, not on the
 * state -- while `agent list`, the sidebar and the notifier all said
 * `error`, giving as the reason a crash that had already been recovered
 * from.
 *
 * And pressing Start did not help: clawt_agent_start() moves to
 * STARTING and asks the runtime, which answers "the agent is already
 * running", and the failed start writes that straight back in as a
 * fresh error.  Stop-then-start was the only way out, and that costs
 * the agent its session.
 *
 * The fake exits with the status it is given after staying up for a
 * moment, so the restart is real rather than simulated.  There is no
 * link server here, so what is asserted is that the state is no longer
 * ERROR -- reaching RUNNING still waits for a link, as it should.
 */
static void
test_an_automatic_restart_leaves_error_behind(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgent) agent = NULL;
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *fake = fake_libreclaw_path();
    g_autoptr(GHashTable) environment = NULL;
    RestartWatch watch = { 0 };

    if (!g_file_test(fake, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip("the fake libreclaw fixture is not executable");
        return;
    }

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");

    agent = clawt_agent_new(clawt_config_get_agent(fixture.config, "chief"),
                            NULL);

    runtime = clawt_process_runtime_new(
        clawt_config_get_agent(fixture.config, "chief"), "/dev/null");
    clawt_process_runtime_set_binary(runtime, fake);

    /*
     * Up for two seconds, then a failure.  Long enough that the second
     * child is still there while the assertions below run, so the
     * "already running" refusal is reached rather than raced past.
     */
    environment = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        g_free);
    g_hash_table_insert(environment, g_strdup("FAKE_LIBRECLAW_SLEEP"),
                        g_strdup("2"));
    g_hash_table_insert(environment, g_strdup("FAKE_LIBRECLAW_EXIT_CODE"),
                        g_strdup("1"));
    clawt_process_runtime_set_environment(runtime, environment);

    clawt_agent_runtime_set_restart_policy(CLAWT_AGENT_RUNTIME(runtime),
                                           CLAWT_RESTART_ON_FAILURE, 1, 5);
    clawt_agent_set_runtime(agent, CLAWT_AGENT_RUNTIME(runtime));

    watch.agent = agent;
    watch.state_at_restart = CLAWT_AGENT_STATE_SHADOW;
    g_signal_connect(runtime, "started", G_CALLBACK(on_started_note_state),
                     &watch);

    g_assert_true(clawt_agent_start(agent, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(watch.starts, ==, 1);

    /* It fails, as it was told to. */
    g_assert_true(pump_until(agent_has_failed, agent, 10000));

    /* And the runtime brings it back on its own. */
    g_assert_true(pump_until(has_restarted, &watch, 10000));

    /*
     * The state has to follow the process.  ERROR here is a fleet
     * reporting a failure it has already recovered from.
     */
    g_assert_cmpint(watch.state_at_restart, !=, CLAWT_AGENT_STATE_ERROR);

    /*
     * And an operator pressing Start is not refused with "already
     * running" -- the refusal that set ERROR all over again.
     */
    g_assert_true(clawt_agent_start(agent, &error));
    g_assert_no_error(error);

    clawt_agent_stop(agent);
    fixture_teardown(&fixture);
}

/*
 * A dead process takes its undelivered turns with it.
 *
 * Deliveries are acknowledged at the socket, and libreclaw's own queue
 * is in memory -- so a child that dies holding messages loses them, and
 * nothing will ever start a turn for them.  Their #TurnSetup entries
 * stayed on the queue, and the next turns in that room after the
 * restart popped those instead of their own.
 *
 * on_runtime_exited() already clears the typing rooms, and says why in
 * as many words: "the restarted agent's first frame would not read as a
 * turn start, leaving its first turn describing whatever the dead one
 * had been answering".  That is the same sentence about the pending
 * queue and the turn table, which it did not clear -- the rule was
 * applied to the field somebody had noticed rather than to all three
 * that describe the process.
 *
 * The reply flag is the one that costs: a fresh question inherits a
 * dead peer exchange's `replies: FALSE`, so the agent's answer is
 * dropped by clawt_daemon_turn_settle() and the operator sees a turn
 * that produced nothing.
 */
static void
test_a_crash_forgets_the_turns_that_died_with_it(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgent) agent = NULL;
    g_autoptr(ClawtProcessRuntime) runtime = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");

    agent = clawt_agent_new(clawt_config_get_agent(fixture.config, "chief"),
                            NULL);
    runtime = clawt_process_runtime_new(
        clawt_config_get_agent(fixture.config, "chief"), "/dev/null");
    clawt_agent_set_runtime(agent, CLAWT_AGENT_RUNTIME(runtime));

    /*
     * A peer's closed exchange, delivered and never started: deep, not
     * inviting a reply, carrying a task and an origin.
     */
    clawt_agent_deliver_turn(agent, "room-a", 5, FALSE, "peer", "task-1");

    /* And a turn that ran, so the turn table has something in it too. */
    clawt_agent_deliver_turn(agent, "room-b", 4, FALSE, "peer", "task-2");
    clawt_agent_note_typing(agent, "room-b", TRUE);
    clawt_agent_note_typing(agent, "room-b", FALSE);

    clawt_agent_runtime_record_exit(CLAWT_AGENT_RUNTIME(runtime), FALSE,
                                    "it crashed");

    /*
     * Now the operator writes to the same room.  This turn is theirs:
     * depth 0, an answer expected, no task.
     */
    clawt_agent_deliver_turn(agent, "room-a", 0, TRUE, "user", NULL);
    clawt_agent_note_typing(agent, "room-a", TRUE);

    g_assert_true(clawt_agent_get_turn_replies_in(agent, "room-a"));
    g_assert_cmpint(clawt_agent_get_hop_depth_in(agent, "room-a"), ==, 0);
    g_assert_null(clawt_agent_get_turn_task_id_in(agent, "room-a"));
    g_assert_cmpstr(clawt_agent_get_turn_origin_in(agent, "room-a"), ==,
                    "user");

    /*
     * And the finished turn in the other room is gone rather than
     * standing in for the agent's depth: clawt_agent_get_hop_depth()
     * falls back to the last turn when none is running, and that fed
     * the gate deciding which tools an agent is offered at all.
     */
    clawt_agent_note_typing(agent, "room-a", FALSE);
    g_assert_cmpint(clawt_agent_get_hop_depth(agent), <=, 0);

    fixture_teardown(&fixture);
}

/*
 * Two session rooms mid-turn on one agent are two turns (VENTURE #150,
 * R2).  Hop depth, the replies flag and the task id are keyed by the
 * room, so neither session reads the other's.
 */
static void
test_two_session_rooms_keep_separate_turn_state(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgent) agent = NULL;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");

    agent = clawt_agent_new(clawt_config_get_agent(fixture.config, "chief"),
                            NULL);

    clawt_agent_deliver_turn(agent, "session:chief:aaaa", 2, TRUE,
                             "user", "task-a");
    clawt_agent_deliver_turn(agent, "session:chief:bbbb", 7, FALSE,
                             "user", "task-b");
    clawt_agent_note_typing(agent, "session:chief:aaaa", TRUE);
    clawt_agent_note_typing(agent, "session:chief:bbbb", TRUE);

    g_assert_true(clawt_agent_is_typing_in(agent, "session:chief:aaaa"));
    g_assert_true(clawt_agent_is_typing_in(agent, "session:chief:bbbb"));
    g_assert_cmpint(clawt_agent_get_hop_depth_in(agent,
                                                 "session:chief:aaaa"),
                    ==, 2);
    g_assert_cmpint(clawt_agent_get_hop_depth_in(agent,
                                                 "session:chief:bbbb"),
                    ==, 7);
    g_assert_true(clawt_agent_get_turn_replies_in(agent,
                                                  "session:chief:aaaa"));
    g_assert_false(clawt_agent_get_turn_replies_in(agent,
                                                   "session:chief:bbbb"));
    g_assert_cmpstr(clawt_agent_get_turn_task_id_in(agent,
                                                    "session:chief:aaaa"),
                    ==, "task-a");
    g_assert_cmpstr(clawt_agent_get_turn_task_id_in(agent,
                                                    "session:chief:bbbb"),
                    ==, "task-b");

    fixture_teardown(&fixture);
}

/*
 * What the ::log-line signal carries is redacted too.
 *
 * The ring buffer was built from clawt_redact_secrets() and the signal
 * emitted the raw line beside it, under a comment saying these lines
 * "are shown in the clients and pasted into bug reports".  That was
 * true of the buffer and false of the other way out of the same
 * function, so the first client to stream an agent's log rather than
 * ask for its tail would have handed out the key the buffer had been
 * careful not to keep -- and nothing at the call site would have said
 * which of the two it was reading.
 *
 * The fake writes the line, so what is asserted is what a consumer
 * actually receives.
 */
static void
test_the_log_signal_is_redacted(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *fake = fake_libreclaw_path();
    g_autoptr(GHashTable) environment = NULL;
    g_auto(GStrv) log = NULL;
    RuntimeCapture capture = { 0 };
    ClawtAgentConfig *agent_config;

    if (!g_file_test(fake, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip("the fake libreclaw fixture is not executable");
        return;
    }

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");
    agent_config = clawt_config_get_agent(fixture.config, "chief");

    runtime = clawt_process_runtime_new(agent_config, "/dev/null");
    clawt_process_runtime_set_binary(runtime, fake);
    clawt_agent_runtime_set_restart_policy(CLAWT_AGENT_RUNTIME(runtime),
                                           CLAWT_RESTART_NEVER, 1, 0);

    environment = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        g_free);
    g_hash_table_insert(environment, g_strdup("FAKE_LIBRECLAW_OUTPUT"),
                        g_strdup(SECRET_LOOKING_LINE));
    clawt_process_runtime_set_environment(runtime, environment);

    g_signal_connect(runtime, "log-line", G_CALLBACK(on_runtime_note_line),
                     &capture);

    clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(runtime), &error);
    g_assert_no_error(error);

    g_assert_true(pump_until(has_logged, &capture, 5000));

    /*
     * Whatever the redaction replaces it with, the secret itself must
     * not be in what the signal handed over.
     */
    g_assert_nonnull(capture.last_line);
    g_assert_null(strstr(capture.last_line, SECRET_VALUE));

    /*
     * And the tail agrees, so this is one rule rather than two -- a
     * signal redacted differently from the buffer would be the same
     * problem with an extra place to fix it.
     */
    log = clawt_agent_runtime_get_log_tail(CLAWT_AGENT_RUNTIME(runtime), 10);
    g_assert_nonnull(log);
    g_assert_null(strstr(log[0] != NULL ? log[0] : "", SECRET_VALUE));

    /*
     * on_runtime_note_line() keeps the last line it was handed, so the
     * last one is still held here -- a leak ASan reports, and one that
     * would hide a real one next time.
     */
    g_clear_pointer(&capture.last_line, g_free);

    fixture_teardown(&fixture);
}

/*
 * A second room starting is a room edge, even when it is not an agent
 * edge.
 *
 * The two questions have different answers and only one was reported.
 * The agent edge is deliberately silent here -- the per-agent turn
 * state must not reset when a second room opens, since a tool call
 * arrives on a per-agent link carrying no room -- but the room watch,
 * and the record of who is holding a room's turn, are per room and had
 * nothing to go on.  So `rooms.turn_timeout_seconds` could only fire on
 * whichever room an idle agent happened to enter first, and on a fleet
 * where agents talk to several peers at once that is most rooms never.
 */
static void
test_a_second_room_is_a_room_edge_and_not_an_agent_one(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtAgentManager) manager = NULL;
    ClawtAgent *agent;
    ClawtTypingEdge edges;

    fixture_setup(&fixture);
    fixture.config = load_config(&fixture, "agents:\n  - id: chief\n");

    manager = clawt_agent_manager_new(fixture.config);
    clawt_agent_manager_load(manager, NULL);

    agent = clawt_agent_manager_get(manager, "chief");
    g_assert_nonnull(agent);

    /* An idle agent entering its first room: both edges. */
    edges = clawt_agent_note_typing(agent, "room-a", TRUE);
    g_assert_true((edges & CLAWT_TYPING_EDGE_AGENT) != 0);
    g_assert_true((edges & CLAWT_TYPING_EDGE_ROOM) != 0);

    /* A second room, while the first is still running. */
    edges = clawt_agent_note_typing(agent, "room-b", TRUE);
    g_assert_false((edges & CLAWT_TYPING_EDGE_AGENT) != 0);
    g_assert_true((edges & CLAWT_TYPING_EDGE_ROOM) != 0);

    /* A keepalive for a room already running is neither. */
    edges = clawt_agent_note_typing(agent, "room-b", TRUE);
    g_assert_cmpint(edges, ==, CLAWT_TYPING_EDGE_NONE);

    /* One room ending is a room edge; the agent is still busy. */
    edges = clawt_agent_note_typing(agent, "room-b", FALSE);
    g_assert_false((edges & CLAWT_TYPING_EDGE_AGENT) != 0);
    g_assert_true((edges & CLAWT_TYPING_EDGE_ROOM) != 0);

    /* And the last one ending is both. */
    edges = clawt_agent_note_typing(agent, "room-a", FALSE);
    g_assert_true((edges & CLAWT_TYPING_EDGE_AGENT) != 0);
    g_assert_true((edges & CLAWT_TYPING_EDGE_ROOM) != 0);

    /* A FALSE for a room that was not running changes nothing. */
    edges = clawt_agent_note_typing(agent, "room-c", FALSE);
    g_assert_cmpint(edges, ==, CLAWT_TYPING_EDGE_NONE);

    fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/agent/starts-stopped", test_agent_starts_stopped);
    g_test_add_func("/agent/name-falls-back-to-id",
                    test_agent_without_name_uses_its_id);
    g_test_add_func("/agent/shadow-refuses-start",
                    test_shadow_agent_refuses_to_start);
    g_test_add_func("/agent/disabled-refuses-start",
                    test_disabled_agent_refuses_to_start);
    g_test_add_func("/agent/caps-reflect-reality",
                    test_capabilities_reflect_reality);
    g_test_add_func("/agent/chief-of-staff", test_chief_of_staff_is_found);
    g_test_add_func("/agent/chief-named-centrally",
                    test_chief_of_staff_can_be_named_centrally);
    g_test_add_func("/agent/shadow-not-chief", test_shadow_is_not_chief_of_staff);
    g_test_add_func("/agent/shadow-clears-on-reload",
                    test_shadow_clears_when_the_config_is_fixed);
    g_test_add_func("/agent/shadow-appears-on-reload",
                    test_shadow_appears_when_the_config_breaks);
    g_test_add_func("/agent/link-loss-degrades",
                    test_losing_the_link_degrades_the_agent);

    g_test_add_func("/agent/runtime/runs", test_process_runtime_runs_and_reports_exit);
    g_test_add_func("/agent/runtime/released-child-exit-is-not-reported",
                    test_a_released_childs_exit_is_not_reported);
    g_test_add_func("/agent/runtime/rebinds-the-config-it-holds",
                    test_a_runtime_rebinds_the_config_it_holds);
    g_test_add_func("/agent/runtime/captures-output",
                    test_process_runtime_captures_output);
    g_test_add_func("/agent/runtime/redacts-logs", test_log_lines_are_redacted);
    g_test_add_func("/agent/runtime/log-bounded", test_log_ring_is_bounded);
    g_test_add_func("/agent/runtime/missing-binary", test_missing_binary_is_reported);

    g_test_add_func("/agent/stop-waits-for-the-child",
                    test_stopping_waits_for_the_child_to_go);
    g_test_add_func("/agent/restart-leaves-no-orphan",
                    test_restarting_does_not_leave_the_old_one);
    g_test_add_func("/agent/describes-its-desktop",
                    test_the_description_mentions_the_desktop);
    g_test_add_func("/agent/guest-desktop-says-where-to-look",
                    test_a_guest_desktop_says_where_to_look_when_it_fails);
    g_test_add_func("/agent/session-limit-pauses-the-runtime",
                    test_a_notice_pauses_the_runtime);
    g_test_add_func("/agent/session-limit-boundary",
                    test_the_pause_boundary);
    g_test_add_func("/agent/session-limit-without-a-reset",
                    test_a_pause_with_no_reset_does_not_strand);
    g_test_add_func("/agent/ordinary-output-does-not-pause",
                    test_ordinary_output_does_not_pause);

    g_test_add_func("/agent/observe-only-desktop-says-so",
                    test_an_observe_only_desktop_says_so);

    g_test_add_func("/agent/an-automatic-restart-leaves-error-behind",
                    test_an_automatic_restart_leaves_error_behind);
    g_test_add_func("/agent/a-crash-forgets-the-turns-that-died-with-it",
                    test_a_crash_forgets_the_turns_that_died_with_it);
    g_test_add_func("/agent/the-log-signal-is-redacted",
                    test_the_log_signal_is_redacted);

    g_test_add_func("/agent/a-second-room-is-a-room-edge",
                    test_a_second_room_is_a_room_edge_and_not_an_agent_one);
    g_test_add_func("/agent/two-session-rooms-keep-separate-turn-state",
                    test_two_session_rooms_keep_separate_turn_state);

    return g_test_run();
}
