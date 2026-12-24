/*
 * test-ai-assist.c - design.agent and teach.synthesize, through the daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Both handlers hold a model conversation, and both got it wrong in a
 * way no unit test of the designer or the synthesizer could see, because
 * the defect was where the conversation ran:
 *
 * - design.agent ran it synchronously inside the IPC handler, in a nested
 *   loop on the daemon's context (VENTURE #872);
 * - teach.synthesize ran it on a worker, whose synchronous loop iterated
 *   the global default context -- the daemon's loop in clawtillad -- from
 *   the worker (VENTURE #851).
 *
 * clawt_daemon_ai_test_set_provider() hands both a scripted provider
 * (tests/clawt-test-provider.h) that answers on the context it was asked
 * on, after a delay, so the window in which a loop is or is not held is
 * long enough to look at.  The daemon runs on a private context, so the
 * global default here is nobody's loop and anything dispatching it is a
 * thread that should not be.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"
#include "clawt-test-provider.h"
#include "core/clawt-daemon-private.h"

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    gchar        *socket_path;
    GMainContext *context;
    ClawtDaemon  *daemon;
    ClawtClient  *client;
} Fixture;

static void
fixture_setup(Fixture *fixture)
{
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("clawt-ai-assist-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);
    fixture->socket_path = g_build_filename(fixture->dir, "daemon.sock",
                                            NULL);

    yaml = g_strdup_printf("daemon:\n"
                           "  tailscale: false\n"
                           "  state_dir: \"%s/state\"\n"
                           "  socket: \"%s\"\n"
                           "  automation_dir: \"%s/pods\"\n"
                           "defaults:\n"
                           "  workspace_root: \"%s/agents\"\n"
                           "  autostart: false\n"
                           "ai_assist:\n"
                           "  enabled: true\n"
                           "skills:\n"
                           "  enabled: true\n"
                           "  dir: \"%s/skills\"\n"
                           "  extra_dirs: []\n"
                           "agents:\n"
                           "  - id: kudu\n",
                           fixture->dir, fixture->socket_path, fixture->dir,
                           fixture->dir, fixture->dir);

    g_assert_true(g_file_set_contents(fixture->config_path, yaml, -1,
                                      &error));

    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);

    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);
    clawt_daemon_start(fixture->daemon, &error);
    g_assert_no_error(error);

    fixture->client = clawt_client_new(fixture->socket_path);
    clawt_client_set_auto_reconnect(fixture->client, FALSE);
    g_assert_true(clawt_client_connect(fixture->client, &error));
    g_assert_no_error(error);
}

static void
fixture_teardown(Fixture *fixture)
{
    clawt_daemon_ai_test_set_provider(NULL);
    g_clear_object(&fixture->client);

    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);

    while (g_main_context_iteration(fixture->context, FALSE))
        ;

    g_main_context_pop_thread_default(fixture->context);
    g_clear_pointer(&fixture->context, g_main_context_unref);
    clawt_test_remove_tree(fixture->dir);
    g_clear_pointer(&fixture->dir, g_free);
    g_clear_pointer(&fixture->config_path, g_free);
    g_clear_pointer(&fixture->socket_path, g_free);
}

/*
 * An unrelated timer on the daemon's context, recording how deep in
 * nested main loops it was dispatched.  One is the test's own
 * iteration; two is a loop run from inside a dispatch -- a handler
 * that waited for the model in place.
 */
typedef struct {
    guint ticks;
    gint  deepest;
} Tick;

static gboolean
on_tick(gpointer data)
{
    Tick *tick = data;

    tick->ticks++;
    tick->deepest = MAX(tick->deepest, g_main_depth());

    return G_SOURCE_CONTINUE;
}

/* clawt-test: serial /ai-assist/design-agent-answers-later */
static void
test_design_agent_answers_later(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtTestProvider) provider = clawt_test_provider_new(300);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *payload = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);
    Tick tick = { 0, 0 };
    GSource *timer;

    fixture_setup(&fixture);

    clawt_test_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"made\",\"name\":\"Made\","
        "\"description\":\"Answers questions about releases.\"}");
    clawt_test_provider_push_text(provider, "Drafted.");
    clawt_daemon_ai_test_set_provider(AI_PROVIDER(provider));

    timer = g_timeout_source_new(20);
    g_source_set_callback(timer, on_tick, &tick, NULL);
    g_source_attach(timer, fixture.context);

    json_object_set_string_member(payload, "purpose",
                                  "answer questions about releases");
    json_node_take_object(node, payload);
    reply = clawt_client_request(fixture.client, "design.agent", node,
                                 &error);

    g_source_destroy(timer);
    g_source_unref(timer);

    g_assert_no_error(error);
    g_assert_nonnull(reply);
    g_assert_cmpstr(json_object_get_string_member(
                        json_node_get_object(reply), "id"), ==, "made");

    /*
     * Two model calls, 300 ms each: the timer ran throughout, and never
     * from a loop nested inside a handler.  The old handler waited for
     * the model with ai_tool_executor_run(), a g_main_loop_run() on the
     * daemon's context from inside the IPC dispatch, so every source --
     * this timer, a config reload, another design.agent -- re-entered
     * the daemon underneath a half-finished request.
     */
    g_assert_cmpuint(provider->calls, ==, 2);
    g_assert_cmpuint(tick.ticks, >=, 5);
    g_assert_cmpint(tick.deepest, ==, 1);

    /* ai_assist.max_turns is a turn cap, not a reply length. */
    g_assert_cmpint(provider->last_max_tokens, >, 100);

    fixture_teardown(&fixture);
}

/* clawt-test: serial /ai-assist/synthesize-stays-on-the-daemon-context */
static void
test_synthesize_stays_on_the_daemon_context(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtTestProvider) provider = clawt_test_provider_new(150);
    g_autoptr(ClawtTeachTrace) trace = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *directory = NULL;
    JsonObject *payload = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);
    ClawtTestLoopSpy spy = { 0 };

    fixture_setup(&fixture);

    /* A finished recording on disk, where teach.synthesize looks. */
    directory = g_build_filename(fixture.dir, "state", "teach", "demo", NULL);
    g_assert_cmpint(g_mkdir_with_parents(directory, 0700), ==, 0);
    trace = clawt_teach_trace_new("demo", CLAWT_TEACH_SOURCE_HOST_DEMO);
    clawt_teach_trace_set_directory(trace, directory);
    clawt_teach_trace_set_goal(trace, "cut a release");
    clawt_teach_trace_add_step(
        trace, clawt_teach_step_new(CLAWT_TEACH_STEP_EXEC, "make gate"));
    g_assert_true(clawt_teach_trace_save(trace, &error));
    g_assert_no_error(error);

    clawt_test_provider_push_tool_use(provider, "set_name",
                                      "{\"name\":\"release\"}");
    clawt_test_provider_push_tool_use(
        provider, "set_description",
        "{\"description\":\"Use this when cutting a release.\"}");
    clawt_test_provider_push_tool_use(provider, "write_body",
                                      "{\"body\":\"Run make gate.\"}");
    clawt_test_provider_push_text(provider, "Wrote it.");
    clawt_daemon_ai_test_set_provider(AI_PROVIDER(provider));

    clawt_test_loop_spy_start(&spy);

    json_object_set_string_member(payload, "id", "demo");
    json_node_take_object(node, payload);
    reply = clawt_client_request(fixture.client, "teach.synthesize", node,
                                 &error);

    clawt_test_loop_spy_stop(&spy);

    g_assert_no_error(error);
    g_assert_nonnull(reply);
    g_assert_cmpstr(json_object_get_string_member(
                        json_node_get_object(reply), "name"), ==, "release");

    /*
     * Every request came from this thread, and nothing else dispatched
     * the global default.  On a worker the synchronous run asked from the
     * worker and iterated the global default there -- which in
     * clawtillad is the daemon's own loop.
     */
    g_assert_cmpuint(provider->calls, ==, 4);
    g_assert_cmpuint(provider->calls_off_owner, ==, 0);
    g_assert_cmpuint(spy.off_owner, ==, 0);

    /* And a reply has room for a skill body (VENTURE #850). */
    g_assert_cmpint(provider->last_max_tokens, >, 100);

    fixture_teardown(&fixture);
}

/*
 * The recordings cap counts what is kept on disk (VENTURE #907 item 16).
 * It counted the recorders in memory, which a restart empties, so
 * keystroke traces piled up across restarts with no bound at all.
 */
static void
test_the_recordings_cap_counts_the_disk(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *payload = json_object_new();
    JsonNode *node = json_node_new(JSON_NODE_OBJECT);
    guint i;

    fixture_setup(&fixture);

    for (i = 0; i < 32; i++) {
        g_autofree gchar *name = g_strdup_printf("old%02u", i);
        g_autofree gchar *path = g_build_filename(fixture.dir, "state",
                                                  "teach", name, NULL);

        g_assert_cmpint(g_mkdir_with_parents(path, 0700), ==, 0);
    }

    json_object_set_string_member(payload, "agent", "kudu");
    json_node_take_object(node, payload);
    reply = clawt_client_request(fixture.client, "teach.start", node,
                                 &error);

    g_assert_null(reply);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_LOOP_LIMIT);

    fixture_teardown(&fixture);
}

/*
 * A full table of kept drafts drops the oldest (VENTURE #907 item 17).
 * Both design.agent and teach.synthesize dropped whichever entry a hash
 * iteration reached first, which is no order at all.
 */
static void
test_a_full_table_drops_the_oldest_draft(void)
{
    g_autoptr(GHashTable) drafts = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, g_object_unref);
    guint i;

    for (i = 0; i < 40; i++) {
        g_autofree gchar *id = g_strdup_printf("draft-%02u", i);
        g_autoptr(GObject) draft = g_object_new(G_TYPE_OBJECT, NULL);

        clawt_daemon_keep_draft(drafts, id, draft, 8);
        g_assert_cmpuint(g_hash_table_size(drafts), <=, 8);

        /* The eight most recent are the eight kept. */
        if (i >= 8) {
            g_autofree gchar *gone = g_strdup_printf("draft-%02u", i - 8);
            g_autofree gchar *kept = g_strdup_printf("draft-%02u", i - 7);

            g_assert_false(g_hash_table_contains(drafts, gone));
            g_assert_true(g_hash_table_contains(drafts, kept));
        }
    }
}

static JsonNode *
in_process(Fixture *fixture, const gchar *kind, JsonNode *payload)
{
    g_autoptr(JsonNode) frame = clawt_ipc_request_new(kind, "t");

    clawt_ipc_frame_set_payload(frame, payload);
    return clawt_daemon_handle_request(fixture->daemon, frame);
}

/* Designs "made" with the canned model; the draft's id. */
static gchar *
design_one(Fixture *fixture, ClawtTestProvider *provider)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;

    clawt_test_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"made\",\"name\":\"Made\","
        "\"description\":\"Answers questions about releases.\"}");
    clawt_test_provider_push_text(provider, "Drafted.");
    clawt_daemon_ai_test_set_provider(AI_PROVIDER(provider));

    reply = clawt_client_request(fixture->client, "design.agent",
        clawt_ipc_payload_new("purpose", "answer questions", NULL), &error);
    g_assert_no_error(error);
    return g_strdup(json_object_get_string_member(json_node_get_object(reply),
                                                  "draft"));
}

static JsonNode *
commit_payload(const gchar *draft)
{
    JsonNode *payload = clawt_ipc_payload_new("draft", draft, NULL);

    json_object_set_boolean_member(json_node_get_object(payload), "start",
                                   FALSE);
    return payload;
}

/*
 * A reload between the design and the commit replaces the configuration;
 * the agent went into the old one and the reply said it was committed
 * (VENTURE #1001).
 */
static void
test_a_design_outlives_a_reload(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtTestProvider) provider = clawt_test_provider_new(1);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *draft = NULL;
    g_autofree gchar *saved = NULL;

    fixture_setup(&fixture);
    draft = design_one(&fixture, provider);

    g_assert_true(clawt_daemon_reload(fixture.daemon, &error));
    g_assert_no_error(error);

    reply = in_process(&fixture, "design.commit", commit_payload(draft));
    g_assert_false(clawt_ipc_frame_is_error(reply));
    g_assert_true(json_object_get_boolean_member(
        clawt_ipc_frame_get_payload(reply), "committed"));

    g_assert_nonnull(clawt_agent_manager_get(fixture.daemon->agents, "made"));
    g_assert_true(g_file_get_contents(fixture.config_path, &saved, NULL, NULL));
    g_assert_nonnull(strstr(saved, "id: made"));

    fixture_teardown(&fixture);
}

/*
 * A save that is refused -- the file was edited by hand -- leaves no agent
 * behind, in the fleet or for the next save to write, and the design is
 * still there to commit again (VENTURE #1002).
 */
static void
test_a_refused_commit_leaves_no_agent(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtTestProvider) provider = clawt_test_provider_new(1);
    g_autoptr(JsonNode) refused = NULL;
    g_autoptr(JsonNode) again = NULL;
    g_autofree gchar *draft = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *edited = NULL;

    fixture_setup(&fixture);
    draft = design_one(&fixture, provider);

    g_assert_true(g_file_get_contents(fixture.config_path, &text, NULL, NULL));
    edited = g_strconcat(text, "federation:\n  ping_seconds: 31\n", NULL);
    g_assert_true(g_file_set_contents(fixture.config_path, edited, -1, NULL));

    refused = in_process(&fixture, "design.commit", commit_payload(draft));
    g_assert_true(clawt_ipc_frame_is_error(refused));
    g_assert_null(clawt_agent_manager_get(fixture.daemon->agents, "made"));
    g_assert_null(clawt_config_get_agent(
        clawt_daemon_get_config(fixture.daemon), "made"));

    again = in_process(&fixture, "design.commit", commit_payload(draft));
    g_assert_false(clawt_ipc_frame_is_error(again));
    g_assert_nonnull(clawt_agent_manager_get(fixture.daemon->agents, "made"));

    fixture_teardown(&fixture);
}

/* A backend whose start waits to be let go, as a compositor's does. */
#define TEST_TYPE_SLOW_RECORDER (test_slow_recorder_get_type())
G_DECLARE_FINAL_TYPE(TestSlowRecorder, test_slow_recorder, TEST, SLOW_RECORDER,
                     ClawtTeachRecorder)

struct _TestSlowRecorder {
    ClawtTeachRecorder parent_instance;
    gint               go;
};

G_DEFINE_FINAL_TYPE(TestSlowRecorder, test_slow_recorder,
                    CLAWT_TYPE_TEACH_RECORDER)

static gboolean
slow_start(ClawtTeachRecorder *recorder, GError **error)
{
    gint waited;

    (void)error;
    for (waited = 0; waited < 5000; waited++) {
        if (g_atomic_int_get(&TEST_SLOW_RECORDER(recorder)->go))
            break;
        g_usleep(2000);
    }
    return TRUE;
}

static gboolean
slow_nothing(ClawtTeachRecorder *recorder, GError **error)
{
    (void)recorder;
    (void)error;
    return TRUE;
}

static void
test_slow_recorder_class_init(TestSlowRecorderClass *klass)
{
    ClawtTeachRecorderClass *recorder_class = CLAWT_TEACH_RECORDER_CLASS(klass);

    recorder_class->start = slow_start;
    recorder_class->stop = slow_nothing;
    recorder_class->drain = slow_nothing;
}

static void
test_slow_recorder_init(TestSlowRecorder *self)
{
    (void)self;
}

static void
on_slow_started(GObject *source, GAsyncResult *result, gpointer data)
{
    g_assert_true(clawt_teach_recorder_start_finish(
        CLAWT_TEACH_RECORDER(source), result, NULL));
    *(gboolean *)data = TRUE;
}

/*
 * While a recording is still starting its worker holds the recorder and
 * its directory: no second one for that agent, and it is not removed
 * (VENTURE #1002).
 */
static void
test_a_starting_recording_is_left_alone(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtTeachRecorder) recorder = NULL;
    g_autoptr(ClawtTeachTrace) trace = NULL;
    g_autoptr(JsonNode) second = NULL;
    g_autoptr(JsonNode) removed = NULL;
    g_autoptr(JsonNode) stopped = NULL;
    g_autoptr(JsonNode) drafted = NULL;
    g_autoptr(JsonNode) listed = NULL;
    g_autofree gchar *directory = NULL;
    gboolean started = FALSE;

    fixture_setup(&fixture);
    /* the table is made by the first teach request */
    listed = in_process(&fixture, "teach.list",
                        clawt_ipc_payload_new("agent", "kudu", NULL));

    directory = g_build_filename(fixture.dir, "state", "teach", "slow", NULL);
    g_assert_cmpint(g_mkdir_with_parents(directory, 0700), ==, 0);
    recorder = g_object_new(TEST_TYPE_SLOW_RECORDER, NULL);
    trace = clawt_teach_trace_new("slow", CLAWT_TEACH_SOURCE_HOST_DEMO);
    clawt_teach_trace_set_directory(trace, directory);
    clawt_teach_trace_set_agent_id(trace, "kudu");
    clawt_teach_recorder_adopt_trace(recorder, trace);
    g_hash_table_insert(fixture.daemon->teach_recorders, g_strdup("slow"),
                        g_object_ref(recorder));
    clawt_teach_recorder_start_async(recorder, on_slow_started, &started);

    second = in_process(&fixture, "teach.start",
                        clawt_ipc_payload_new("agent", "kudu", NULL));
    g_assert_true(clawt_ipc_frame_is_error(second));
    g_assert_nonnull(strstr(json_object_get_string_member(
        json_node_get_object(second), "error"), "already being"));

    removed = in_process(&fixture, "teach.remove",
                         clawt_ipc_payload_new("id", "slow", NULL));
    g_assert_true(clawt_ipc_frame_is_error(removed));
    g_assert_true(g_file_test(directory, G_FILE_TEST_IS_DIR));

    stopped = in_process(&fixture, "teach.stop",
                         clawt_ipc_payload_new("id", "slow", NULL));
    g_assert_true(clawt_ipc_frame_is_error(stopped));

    /* nor is a skill drafted from a trace that has nothing in it yet */
    drafted = in_process(&fixture, "teach.synthesize",
                         clawt_ipc_payload_new("id", "slow", NULL));
    g_assert_true(clawt_ipc_frame_is_error(drafted));
    g_assert_nonnull(strstr(json_object_get_string_member(
        json_node_get_object(drafted), "error"), "still starting"));

    g_atomic_int_set(&TEST_SLOW_RECORDER(recorder)->go, 1);
    while (!started)
        g_main_context_iteration(fixture.context, TRUE);
    clawt_teach_recorder_stop(recorder, "done", NULL);

    fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/ai-assist/design-agent-answers-later",
                    test_design_agent_answers_later);
    g_test_add_func("/ai-assist/synthesize-stays-on-the-daemon-context",
                    test_synthesize_stays_on_the_daemon_context);

    g_test_add_func("/teach-daemon/recordings-cap-counts-the-disk",
                    test_the_recordings_cap_counts_the_disk);
    g_test_add_func("/design-daemon/full-table-drops-the-oldest",
                    test_a_full_table_drops_the_oldest_draft);
    g_test_add_func("/ai-assist/design-outlives-a-reload",
                    test_a_design_outlives_a_reload);
    g_test_add_func("/ai-assist/refused-commit-leaves-no-agent",
                    test_a_refused_commit_leaves_no_agent);
    g_test_add_func("/ai-assist/starting-recording-left-alone",
                    test_a_starting_recording_is_left_alone);

    return g_test_run();
}
