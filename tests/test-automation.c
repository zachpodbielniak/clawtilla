/*
 * test-automation.c - What loaded, what did not, and who can see it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * ClawtAutomation had no test at all, and its two accessors have no
 * caller: the daemon owns the object and a client reaches the daemon
 * over IPC, so nothing outside src/plugin can ask either question.
 * clawt_automation_get_problems()'s own header said it was kept "so a
 * client can show that a pod file is broken", which was never reachable
 * -- the header says what is actually true now, and docs/automation.org
 * has always been honest that the daemon's log is the whole report.
 *
 * What that leaves is state nothing reads, which is the state most
 * likely to be quietly wrong on the day somebody finally reads it.  So
 * the contract is pinned here: one entry per file that would not load,
 * naming the file; nothing for a file that did; and a reload replaces
 * the list rather than appending to it.
 */

#include <clawtilla.h>
#include "core/clawt-daemon-private.h"

#include <glib/gstdio.h>
#include <unistd.h>
#include <string.h>

#include "clawt-test-util.h"

typedef struct {
    ClawtConfig     *config;
    ClawtEventBus   *bus;
    ClawtAutomation *automation;
    gchar           *dir;      /* the fixture's own root */
    gchar           *pods;     /* daemon.automation_dir, resolved */
} Fixture;

/*
 * A pod's actions never run here -- nothing fires an event -- but the
 * module refuses to be built without somewhere to send one.
 */
static gboolean
never_called(const gchar *action, GHashTable *params,
             GHashTable **out_result, gpointer user_data, GError **error)
{
    (void)action;
    (void)params;
    (void)out_result;
    (void)user_data;

    g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "no action should have run in this test");
    return FALSE;
}

/*
 * The directory comes out of a real config through
 * clawt_config_get_path_value(), which is the route
 * clawt_daemon_start() takes -- a fixture that built the path itself
 * would pass with `daemon.automation_dir` spelled any way at all.
 *
 * state_dir, socket and workspace_root are pinned for the reason
 * CLAUDE.md gives: workspace_root defaults to ~/.clawtilla/agents, and a
 * fixture that takes the default scaffolds into the real fleet.
 */
static void
fixture_setup(Fixture *fixture)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = NULL;

    fixture->dir = g_dir_make_tmp("clawt-pods-XXXXXX", NULL);
    g_assert_nonnull(fixture->dir);

    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "  tailscale: false\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir);

    fixture->config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);
    g_assert_nonnull(fixture->config);

    fixture->pods = clawt_config_get_path_value(fixture->config,
                                                "daemon.automation_dir");
    g_assert_nonnull(fixture->pods);

    fixture->bus = clawt_event_bus_new(16);
    fixture->automation = clawt_automation_new(fixture->bus, NULL,
                                               never_called, NULL);
}

static void
fixture_teardown(Fixture *fixture)
{
    clawt_automation_stop(fixture->automation);

    g_clear_object(&fixture->automation);
    g_clear_object(&fixture->bus);
    g_clear_object(&fixture->config);

    if (fixture->dir != NULL)
        clawt_test_remove_tree(fixture->dir);

    g_clear_pointer(&fixture->pods, g_free);
    g_clear_pointer(&fixture->dir, g_free);
}

static void
write_pod(Fixture *fixture, const gchar *name, const gchar *text)
{
    g_autofree gchar *path = g_build_filename(fixture->pods, name, NULL);

    g_assert_true(clawt_ensure_dir(fixture->pods, 0700, NULL));
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/*
 * A pod that parses.  `on_agent_state` is one of the module's own
 * events and the action is never reached, because nothing here
 * publishes anything.
 */
static const gchar *const GOOD_POD =
    "pod watcher = clawtilla->new(\"researcher\");\n"
    "watcher->on_agent_state =>\n"
    "    clawtilla->notify(title: \"a state changed\");\n";

/*
 * The dot is the one the DSL cannot parse, and it is the mistake
 * docs/automation.org warns about first.
 */
static const gchar *const BAD_POD =
    "pod broken = clawtilla->new(\"researcher\");\n"
    "broken->agent.state =>\n"
    "    clawtilla->notify(title: \"never\");\n";

/*
 * A file that does not parse is one problem, naming the file.
 *
 * The name is the assertion, not the count: a message that says
 * something failed without saying which file leaves somebody reading
 * every pod they have.
 */
static void
test_a_pod_that_does_not_parse_is_a_problem_naming_the_file(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    GLogLevelFlags fatal;
    GPtrArray *problems;
    gboolean named = FALSE;
    guint i;

    fixture_setup(&fixture);
    write_pod(&fixture, "broken.pod", BAD_POD);

    /*
     * The load warns about the file it could not read, which is the
     * behaviour being pinned -- so the warning is swallowed rather than
     * avoided, and always_fatal is put straight back.
     */
    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    g_assert_true(clawt_automation_load(fixture.automation, fixture.pods,
                                        &error));
    g_log_set_always_fatal(fatal);
    g_assert_no_error(error);

    problems = clawt_automation_get_problems(fixture.automation);
    g_assert_nonnull(problems);
    g_assert_cmpuint(problems->len, ==, 1);

    for (i = 0; i < problems->len; i++) {
        if (strstr(g_ptr_array_index(problems, i), "broken.pod") != NULL)
            named = TRUE;
    }

    g_assert_true(named);

    fixture_teardown(&fixture);
}

/*
 * And a file that does parse is not a problem.
 *
 * Without this the test above passes against a get_problems() that
 * reports every file it saw.
 */
static void
test_a_pod_that_parses_is_not_a_problem(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) pods = NULL;
    GPtrArray *problems;

    fixture_setup(&fixture);
    write_pod(&fixture, "watcher.pod", GOOD_POD);

    g_assert_true(clawt_automation_load(fixture.automation, fixture.pods,
                                        &error));
    g_assert_no_error(error);

    problems = clawt_automation_get_problems(fixture.automation);
    g_assert_nonnull(problems);
    g_assert_cmpuint(problems->len, ==, 0);

    /* The other accessor with no caller, asked the matching question. */
    pods = clawt_automation_list_pods(fixture.automation);
    g_assert_nonnull(pods);
    g_assert_cmpstr(pods[0], ==, "watcher");
    g_assert_null(pods[1]);

    fixture_teardown(&fixture);
}

/*
 * A second load is refused, and refusing it does not throw away the
 * first load's report.
 *
 * The engine underneath will not start twice, and it says so with
 * "Engine is not in IDLE state (current: 1)" -- a sentence about
 * podomation, arriving under an "automation:" prefix as though a pod
 * file were at fault.  Worse, clawt_automation_load() cleared the
 * problems array before it got there, so the second call wiped the
 * report of the first and then failed: whatever was wrong with somebody's
 * pods, the answer afterwards was "no problems".
 */
static void
test_a_second_load_is_refused_and_keeps_the_first_report(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) again = NULL;
    GLogLevelFlags fatal;
    GPtrArray *problems;

    fixture_setup(&fixture);
    write_pod(&fixture, "broken.pod", BAD_POD);

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    g_assert_true(clawt_automation_load(fixture.automation, fixture.pods,
                                        &error));
    g_log_set_always_fatal(fatal);
    g_assert_no_error(error);
    g_assert_cmpuint(
        clawt_automation_get_problems(fixture.automation)->len, ==, 1);

    g_assert_false(clawt_automation_load(fixture.automation, fixture.pods,
                                         &again));
    g_assert_error(again, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED);

    /* And the one problem the first load found is still there. */
    problems = clawt_automation_get_problems(fixture.automation);
    g_assert_nonnull(problems);
    g_assert_cmpuint(problems->len, ==, 1);
    g_assert_nonnull(strstr(g_ptr_array_index(problems, 0), "broken.pod"));

    fixture_teardown(&fixture);
}

/*
 * A file that is refused leaves nothing behind, and the file beside it
 * runs (#1002).  podomation keeps what it had read of one before the line
 * it refuses, so a file reported as disabled still had pods watching.
 */
static void
test_a_refused_file_leaves_no_pods(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) pods = NULL;
    GLogLevelFlags fatal;
    GPtrArray *problems;

    fixture_setup(&fixture);
    write_pod(&fixture, "watcher.pod", GOOD_POD);
    write_pod(&fixture, "half.pod",
              "pod half = clawtilla->new(\"researcher\");\n"
              "half->on_agent_state =>\n"
              "    clawtilla->notify(title: \"half\");\n"
              "pod other = no_such_module->new(\"researcher\");\n");

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    g_assert_true(clawt_automation_load(fixture.automation, fixture.pods,
                                        &error));
    g_log_set_always_fatal(fatal);
    g_assert_no_error(error);

    problems = clawt_automation_get_problems(fixture.automation);
    g_assert_cmpuint(problems->len, ==, 1);
    g_assert_nonnull(strstr(g_ptr_array_index(problems, 0), "half.pod"));

    pods = clawt_automation_list_pods(fixture.automation);
    g_assert_cmpuint(g_strv_length(pods), ==, 1);
    g_assert_cmpstr(pods[0], ==, "watcher");

    fixture_teardown(&fixture);
}

/*
 * A directory that is not there is not a failure and not a problem.
 *
 * Most fleets have no automation at all, and creating the directory to
 * hold nothing would be a file appearing in somebody's home for a
 * feature they never used.
 */
static void
test_a_missing_directory_is_not_a_problem(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *absent = NULL;

    fixture_setup(&fixture);
    absent = g_build_filename(fixture.dir, "no-such-directory", NULL);

    g_assert_true(clawt_automation_load(fixture.automation, absent,
                                        &error));
    g_assert_no_error(error);
    g_assert_cmpuint(
        clawt_automation_get_problems(fixture.automation)->len, ==, 0);

    fixture_teardown(&fixture);
}

/* What a pod did, and where from. */
typedef struct {
    GThread *thread;
    guint    calls;
    gboolean publishing;
    gboolean during;     /* an action ran inside the publish */
} Acted;

static gboolean
note_action(const gchar *action, GHashTable *params,
            GHashTable **out_result, gpointer user_data, GError **error)
{
    Acted *acted = user_data;

    (void)action;
    (void)params;
    (void)error;

    acted->thread = g_thread_self();
    acted->during = acted->during || acted->publishing;
    acted->calls++;
    *out_result = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        g_free);
    return TRUE;
}

/*
 * A pod's action changes the fleet, so it runs on the daemon's loop and
 * never inside the publish that set it off.  podomation puts a handler
 * on a thread of its own when it has a timeout, which is its default,
 * and emits an event where it was fired (#999).
 */
static void
test_a_pod_acts_on_the_loop(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtAutomation) automation = NULL;
    g_autoptr(GError) error = NULL;
    Acted acted = { NULL, 0, FALSE, FALSE };
    gint64 deadline;
    guint i;

    g_main_context_push_thread_default(context);
    fixture_setup(&fixture);
    write_pod(&fixture, "watcher.pod", GOOD_POD);
    automation = clawt_automation_new(fixture.bus, NULL, note_action, &acted);
    g_assert_true(clawt_automation_load(automation, fixture.pods, &error));
    g_assert_no_error(error);

    for (i = 0; i < 2; i++) {
        g_autoptr(ClawtEvent) event = clawt_event_new("agent.state",
                                                      "researcher");

        clawt_event_set_detail(event, "state", "idle");
        acted.publishing = TRUE;
        clawt_event_bus_publish(fixture.bus, event);
        acted.publishing = FALSE;
    }

    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (acted.calls < 2 && g_get_monotonic_time() < deadline)
        if (!g_main_context_iteration(context, FALSE))
            g_usleep(1000);

    g_assert_cmpuint(acted.calls, ==, 2);
    g_assert_true(acted.thread == g_thread_self());
    g_assert_false(acted.during);

    clawt_automation_stop(automation);
    g_clear_object(&automation);
    fixture_teardown(&fixture);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
}

/* ── podomation's own modules (#1023) ────────────────────────────── */

/* A context of the test's own, and an automation acting on it. */
typedef struct {
    Fixture          fixture;
    GMainContext    *context;
    ClawtAutomation *automation;
    Acted            acted;
} Running;

static void
running_setup(Running *r)
{
    memset(r, 0, sizeof *r);
    r->context = g_main_context_new();
    g_main_context_push_thread_default(r->context);
    fixture_setup(&r->fixture);
    r->automation = clawt_automation_new(r->fixture.bus, r->context,
                                         note_action, &r->acted);
    clawt_automation_set_module_dir(r->automation, CLAWT_TEST_POD_MODULE_DIR);
}

static void
running_teardown(Running *r)
{
    clawt_automation_stop(r->automation);
    g_clear_object(&r->automation);
    fixture_teardown(&r->fixture);
    while (g_main_context_iteration(r->context, FALSE))
        ;
    g_main_context_pop_thread_default(r->context);
    g_clear_pointer(&r->context, g_main_context_unref);
}

/* Loads the pods, which must all be good. */
static void
running_load(Running *r)
{
    g_autoptr(GError) error = NULL;
    GPtrArray *problems;

    g_assert_true(clawt_automation_load(r->automation, r->fixture.pods,
                                        &error));
    g_assert_no_error(error);
    problems = clawt_automation_get_problems(r->automation);
    if (problems->len > 0)
        g_test_message("%s", (const gchar *)g_ptr_array_index(problems, 0));
    g_assert_cmpuint(problems->len, ==, 0);
}

static void
publish_state(Running *r, const gchar *state)
{
    g_autoptr(ClawtEvent) event = clawt_event_new("agent.state",
                                                  "researcher");

    clawt_event_set_detail(event, "state", state);
    clawt_event_bus_publish(r->fixture.bus, event);
}

static gchar *
in_dir(Running *r, const gchar *name)
{
    return g_build_filename(r->fixture.dir, name, NULL);
}

/* Runs the loop until @path is there, or ten seconds. */
static gboolean
appears(Running *r, const gchar *path)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    while (!g_file_test(path, G_FILE_TEST_EXISTS) &&
           g_get_monotonic_time() < deadline)
        if (!g_main_context_iteration(r->context, FALSE))
            g_usleep(1000);

    return g_file_test(path, G_FILE_TEST_EXISTS);
}

/*
 * Every worked example in docs/automation.org is a file the daemon loads.
 * They named cron, timer, gotify and matrix, and none of those was ever
 * there.  The matrix one looks for its server at once, on a port of this
 * machine nothing listens on, and says it found none.
 */
static void
test_the_documented_examples_load(void)
{
    g_autofree gchar *path = g_build_filename(CLAWT_TEST_FIXTURES, "..", "..",
                                              "docs", "automation.org", NULL);
    g_autofree gchar *text = NULL;
    g_autofree gchar *account = NULL;
    g_autoptr(GHashTable) seen = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    g_auto(GStrv) blocks = NULL;
    g_auto(GStrv) pods = NULL;
    const gchar *const uses[] = { "cron->new", "timer->new", "gotify->",
                                  "matrix->", "=> bash {" };
    g_autoptr(GString) all = g_string_new(NULL);
    Running r;
    GLogLevelFlags fatal;
    guint files = 0;
    guint i;

    g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
    running_setup(&r);

    account = in_dir(&r, "matrix.yaml");
    g_assert_true(g_file_set_contents(account,
        "modules:\n  matrix:\n    enabled: true\n"
        "    homeserver: \"http://127.0.0.1:1\"\n"
        "    access_token: \"not-a-token\"\n", -1, NULL));

    blocks = g_strsplit(text, "#+begin_src\n", -1);
    for (i = 1; blocks[i] != NULL; i++) {
        gchar *end = strstr(blocks[i], "#+end_src");
        const gchar *name = "# ~/.clawtilla/pods/";
        g_auto(GStrv) halves = NULL;
        g_autofree gchar *file = NULL;
        g_autofree gchar *body = NULL;

        g_assert_nonnull(end);
        *end = '\0';
        if (!g_str_has_prefix(blocks[i], name))
            continue;

        file = g_strndup(blocks[i] + strlen(name),
                         strcspn(blocks[i] + strlen(name), "\n"));
        g_assert_true(g_hash_table_add(seen, g_strdup(file)));
        halves = g_strsplit(blocks[i],
                            "/home/you/.config/clawtilla/matrix.yaml", -1);
        body = g_strjoinv(account, halves);
        write_pod(&r.fixture, file, body);
        g_string_append(all, body);
        files++;
    }

    g_assert_cmpuint(files, >=, 10);
    for (i = 0; i < G_N_ELEMENTS(uses); i++)
        g_assert_nonnull(strstr(all->str, uses[i]));

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    running_load(&r);
    pods = clawt_automation_list_pods(r.automation);
    g_assert_true(g_strv_contains((const gchar *const *)pods, "nightly"));
    g_assert_true(g_strv_contains((const gchar *const *)pods,
                                  "every_ten_minutes"));

    running_teardown(&r);
    g_log_set_always_fatal(fatal);
}

/* A pod of another module's, acting on the fleet. */
static void
test_another_modules_event_reaches_an_action(void)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    Running r;

    running_setup(&r);
    write_pod(&r.fixture, "tick.pod",
              "pod t = timer->new(20);\n"
              "t->on_tick => clawtilla->notify(title: \"tick\");\n");
    running_load(&r);

    while (r.acted.calls < 2 && g_get_monotonic_time() < deadline)
        if (!g_main_context_iteration(r.context, FALSE))
            g_usleep(1000);

    g_assert_cmpuint(r.acted.calls, >=, 2);
    g_assert_true(r.acted.thread == g_thread_self());
    running_teardown(&r);
}

/* A body in bash or bacon runs, and is told what happened. */
static void
test_an_inline_body_runs(void)
{
    g_autofree gchar *bash = NULL;
    g_autofree gchar *bacon = NULL;
    g_autofree gchar *pod = NULL;
    g_autofree gchar *said = NULL;
    Running r;

    running_setup(&r);
    bash = in_dir(&r, "by-bash");
    bacon = in_dir(&r, "by-bacon");
    pod = g_strdup_printf(
        "pod fleet = clawtilla->new();\n"
        "fleet->on_agent_state => bash {\n"
        "    echo \"$POD_EVENT_DATA_AGENT $POD_EVENT_DATA_STATE\" > '%s.new'\n"
        "    mv '%s.new' '%s'\n"
        "};\n"
        "fleet->on_agent_state => bacon {\n"
        "    echo done > '%s'\n"
        "};\n", bash, bash, bash, bacon);
    write_pod(&r.fixture, "inline.pod", pod);
    running_load(&r);
    publish_state(&r, "error");

    g_assert_true(appears(&r, bash));
    g_assert_true(g_file_get_contents(bash, &said, NULL, NULL));
    g_assert_cmpstr(said, ==, "researcher error\n");
    g_assert_true(appears(&r, bacon));
    running_teardown(&r);
}

/*
 * A body nothing here can run is a refusal that names the module, not a
 * file counted as loaded -- in whatever kind of statement it stands.
 */
static void
test_a_missing_module_refuses_the_file(void)
{
    static const struct {
        const gchar *file;
        const gchar *module;
        const gchar *text;
    } cases[] = {
        { "a.pod", "bash",
          "pod a = clawtilla->new();\n"
          "a->on_agent_state => bash { true };\n" },
        { "b.pod", "bacon",
          "pod b = clawtilla->new();\n"
          "b->on_agent_state => bacon { true };\n" },
        { "c.pod", "log",
          "pod c = clawtilla->new();\n"
          "c->on_agent_state => parallel {\n"
          "    log->write_info(\"x\");\n"
          "};\n" },
        { "d.pod", "log",
          "pod d = clawtilla->new();\n"
          "res r := d->on_agent_state => clawtilla->notify(title: \"x\");\n"
          "if (r->ok == \"true\") {\n"
          "    d->on_agent_state => log->write_info(\"x\");\n"
          "}\n" },
        { "e.pod", "gotify",
          "gotify->config(url: \"http://127.0.0.1:1\");\n" }
    };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *empty = NULL;
    g_auto(GStrv) pods = NULL;
    GPtrArray *problems;
    GLogLevelFlags fatal;
    Running r;
    guint i;

    running_setup(&r);
    empty = in_dir(&r, "no-modules");
    clawt_automation_set_module_dir(r.automation, empty);
    write_pod(&r.fixture, "watcher.pod", GOOD_POD);
    for (i = 0; i < G_N_ELEMENTS(cases); i++)
        write_pod(&r.fixture, cases[i].file, cases[i].text);

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    g_assert_true(clawt_automation_load(r.automation, r.fixture.pods,
                                        &error));
    g_log_set_always_fatal(fatal);
    g_assert_no_error(error);

    problems = clawt_automation_get_problems(r.automation);
    g_assert_cmpuint(problems->len, ==, G_N_ELEMENTS(cases));
    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        const gchar *problem = g_ptr_array_index(problems, i);
        g_autofree gchar *module = g_strdup_printf("libpod-module-%s.so",
                                                   cases[i].module);

        g_test_message("%s", problem);
        g_assert_true(g_str_has_prefix(problem, cases[i].file));
        g_assert_nonnull(strstr(problem, module));
        g_assert_nonnull(strstr(problem, empty));
    }

    pods = clawt_automation_list_pods(r.automation);
    g_assert_cmpuint(g_strv_length(pods), ==, 1);
    g_assert_cmpstr(pods[0], ==, "watcher");
    running_teardown(&r);
}

/*
 * A handler that does not come back holds the pods and nothing else: the
 * daemon's loop goes round while it runs, and a stop gives up on it.
 *
 * clawt-test: serial /automation/a-stuck-handler-holds-nobody
 */
static void
test_a_stuck_handler_holds_nobody(void)
{
    g_autofree gchar *began = NULL;
    g_autofree gchar *go = NULL;
    g_autofree gchar *ended = NULL;
    g_autofree gchar *pod = NULL;
    GLogLevelFlags fatal;
    gint64 worst = 0;
    gint64 before;
    Running r;
    guint i;

    running_setup(&r);
    began = in_dir(&r, "began");
    go = in_dir(&r, "go");
    ended = in_dir(&r, "ended");
    pod = g_strdup_printf(
        "pod fleet = clawtilla->new();\n"
        "fleet->on_agent_state => bash {\n"
        "    touch '%s'\n"
        "    while [ ! -e '%s' ]; do sleep 0.05; done\n"
        "    touch '%s'\n"
        "};\n", began, go, ended);
    write_pod(&r.fixture, "stuck.pod", pod);
    running_load(&r);
    publish_state(&r, "idle");
    g_assert_true(appears(&r, began));

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    for (i = 0; i < 1100; i++) {
        before = g_get_monotonic_time();
        publish_state(&r, "idle");
        g_main_context_iteration(r.context, FALSE);
        worst = MAX(worst, g_get_monotonic_time() - before);
    }
    g_assert_cmpint(worst, <, G_USEC_PER_SEC);
    g_assert_false(g_file_test(ended, G_FILE_TEST_EXISTS));

    before = g_get_monotonic_time();
    clawt_automation_stop(r.automation);
    g_assert_cmpint(g_get_monotonic_time() - before, <, 6 * G_USEC_PER_SEC);
    g_log_set_always_fatal(fatal);

    /* Let go, it finishes by itself; the object need not be there. */
    g_clear_object(&r.automation);
    g_assert_true(g_file_set_contents(go, "", 0, NULL));
    g_assert_true(appears(&r, ended));
    g_usleep(200000);

    fixture_teardown(&r.fixture);
    while (g_main_context_iteration(r.context, FALSE))
        ;
    g_main_context_pop_thread_default(r.context);
    g_main_context_unref(r.context);
}

/* The last event there is still reaches a pod. */
static void
test_a_stop_is_heard(void)
{
    g_autofree gchar *heard = NULL;
    g_autofree gchar *pod = NULL;
    Running r;

    running_setup(&r);
    heard = in_dir(&r, "heard");
    pod = g_strdup_printf("pod fleet = clawtilla->new();\n"
                          "fleet->on_daemon_stopped => bash { touch '%s' };\n",
                          heard);
    write_pod(&r.fixture, "bye.pod", pod);
    running_load(&r);
    clawt_automation_stop(r.automation);
    g_assert_true(g_file_test(heard, G_FILE_TEST_EXISTS));
    running_teardown(&r);
}

/* Code only the operator can have written is the only code that runs. */
static void
test_a_file_anybody_may_write_is_not_read(void)
{
    g_autofree gchar *open_file = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) pods = NULL;
    GPtrArray *problems;
    GLogLevelFlags fatal;
    Running r;

    running_setup(&r);
    write_pod(&r.fixture, "mine.pod", GOOD_POD);
    write_pod(&r.fixture, "open.pod", "pod other = clawtilla->new();\n");
    open_file = g_build_filename(r.fixture.pods, "open.pod", NULL);
    g_assert_cmpint(g_chmod(open_file, 0666), ==, 0);

    /* the directory first: then nothing in it is read */
    g_assert_cmpint(g_chmod(r.fixture.pods, 0777), ==, 0);
    g_assert_false(clawt_automation_load(r.automation, r.fixture.pods,
                                         &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);
    g_assert_cmpint(g_chmod(r.fixture.pods, 0755), ==, 0);

    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
    g_assert_true(clawt_automation_load(r.automation, r.fixture.pods,
                                        &error));
    g_log_set_always_fatal(fatal);
    g_assert_no_error(error);

    problems = clawt_automation_get_problems(r.automation);
    g_assert_cmpuint(problems->len, ==, 1);
    g_assert_true(g_str_has_prefix(g_ptr_array_index(problems, 0),
                                   "open.pod"));
    pods = clawt_automation_list_pods(r.automation);
    g_assert_cmpuint(g_strv_length(pods), ==, 1);
    running_teardown(&r);
}

/* Where an agent was given to write, the daemon runs nothing. */
static void
test_an_agents_folder_holds_no_pods(void)
{
    static const struct {
        const gchar *where;     /* the pods, under the fixture's root */
        const gchar *agent;     /* more of the agent's block */
        gboolean     loads;
        const gchar *linked;    /* the file is here, and a link there */
    } cases[] = {
        { "pods", "", TRUE, NULL },
        { "agents/alpha/pods", "", FALSE, NULL },
        { "exchange/pods", "", FALSE, NULL },
        { "share/pods",
          "    computer:\n      type: container\n      mounts:\n"
          "        - source: \"%s/share\"\n          target: /mnt/share\n"
          "          mode: rw\n", FALSE, NULL },
        { "share/pods",
          "    computer:\n      type: container\n      mounts:\n"
          "        - source: \"%s/share\"\n          target: /mnt/share\n"
          "          mode: ro\n", TRUE, NULL },
        { "share/pods",
          "    computer:\n      type: host\n      host:\n"
          "        allow_paths: [\"%s/share\"]\n", FALSE, NULL },
        /* what the documentation asks of a broad allow */
        { "share/pods",
          "    computer:\n      type: host\n      host:\n"
          "        allow_paths: [\"%s/share\"]\n"
          "        deny_paths: [\"%s/share/pods\"]\n", TRUE, NULL },
        /* left over from when it was a host computer */
        { "share/pods",
          "    computer:\n      type: container\n      host:\n"
          "        allow_paths: [\"%s/share\"]\n", TRUE, NULL },
        { "share/pods",
          "    computer:\n      type: host\n      host:\n"
          "        root: \"%s/share\"\n", FALSE, NULL },
        /* the file is in the workspace, whatever the directory is */
        { "pods", "", FALSE, "agents/alpha" }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autoptr(GMainContext) context = g_main_context_new();
        g_autoptr(ClawtDaemon) daemon = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *dir = g_dir_make_tmp("clawt-pods-XXXXXX", NULL);
        g_autofree gchar *pods = g_build_filename(dir, cases[i].where, NULL);
        g_autofree gchar *config = g_build_filename(dir, "c.yaml", NULL);
        g_autofree gchar *pod = g_build_filename(pods, "w.pod", NULL);
        g_auto(GStrv) halves = g_strsplit(cases[i].agent, "%s", -1);
        g_autofree gchar *agent = g_strjoinv(dir, halves);
        g_autofree gchar *yaml = g_strdup_printf(
            "daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
            "  socket: \"%s/d.sock\"\n  automation_dir: \"%s\"\n"
            "skills:\n  dir: \"%s/skills\"\n"
            "defaults:\n  workspace_root: \"%s/agents\"\n"
            "  exchange_dir: \"%s/exchange\"\n"
            "agents:\n  - id: alpha\n    runtime:\n      autostart: false\n%s",
            dir, dir, pods, dir, dir, dir, agent);
        g_auto(GStrv) names = NULL;
        GLogLevelFlags fatal;

        g_test_message("case %u: %s", i, cases[i].where);
        g_assert_cmpint(g_mkdir_with_parents(pods, 0700), ==, 0);
        if (cases[i].linked != NULL) {
            g_autofree gchar *folder = g_build_filename(dir, cases[i].linked,
                                                        NULL);
            g_autofree gchar *target = g_build_filename(folder, "w.pod",
                                                        NULL);

            g_assert_cmpint(g_mkdir_with_parents(folder, 0700), ==, 0);
            g_assert_true(g_file_set_contents(target, GOOD_POD, -1, NULL));
            g_assert_cmpint(symlink(target, pod), ==, 0);
        } else {
            g_assert_true(g_file_set_contents(pod, GOOD_POD, -1, NULL));
        }
        g_assert_true(g_file_set_contents(config, yaml, -1, NULL));

        g_main_context_push_thread_default(context);
        daemon = clawt_daemon_new(config, context);
        fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);
        clawt_daemon_start(daemon, &error);
        g_log_set_always_fatal(fatal);
        g_assert_no_error(error);
        names = clawt_automation_list_pods(daemon->automation);
        g_assert_cmpuint(g_strv_length(names), ==, cases[i].loads ? 1 : 0);

        clawt_daemon_stop(daemon);
        clawt_test_daemon_stopped();
        g_clear_object(&daemon);
        while (g_main_context_iteration(context, FALSE))
            ;
        g_main_context_pop_thread_default(context);
        clawt_test_remove_tree(dir);
    }
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/automation/unparsable-pod-names-its-file",
                    test_a_pod_that_does_not_parse_is_a_problem_naming_the_file);
    g_test_add_func("/automation/good-pod-is-not-a-problem",
                    test_a_pod_that_parses_is_not_a_problem);
    g_test_add_func("/automation/acts-on-the-loop",
                    test_a_pod_acts_on_the_loop);
    g_test_add_func("/automation/second-load-refused",
                    test_a_second_load_is_refused_and_keeps_the_first_report);
    g_test_add_func("/automation/missing-directory",
                    test_a_missing_directory_is_not_a_problem);

    g_test_add_func("/automation/refused-file-leaves-no-pods",
                    test_a_refused_file_leaves_no_pods);

    g_test_add_func("/automation/documented-examples-load",
                    test_the_documented_examples_load);
    g_test_add_func("/automation/another-modules-event",
                    test_another_modules_event_reaches_an_action);
    g_test_add_func("/automation/inline-body-runs", test_an_inline_body_runs);
    g_test_add_func("/automation/missing-module-refuses-the-file",
                    test_a_missing_module_refuses_the_file);
    g_test_add_func("/automation/a-stuck-handler-holds-nobody",
                    test_a_stuck_handler_holds_nobody);
    g_test_add_func("/automation/a-stop-is-heard", test_a_stop_is_heard);
    g_test_add_func("/automation/a-file-anybody-may-write",
                    test_a_file_anybody_may_write_is_not_read);
    g_test_add_func("/automation/an-agents-folder-holds-no-pods",
                    test_an_agents_folder_holds_no_pods);

    return g_test_run();
}
