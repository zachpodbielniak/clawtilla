/*
 * test-embedded-stop.c - Stopping an in-process agent holds nothing up
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A real embedded libreclaw with a channel that takes its time to close,
 * so that a stop has something to wait for.  Its loop is the daemon's:
 * what is asserted is that something else on it goes on meanwhile.
 */

#include <clawtilla.h>
#include <glib/gstdio.h>

#include "agent/clawt-embedded-runtime.h"
#include "clawt-test-util.h"

#define CLOSING_MS (800)

#define SLOW_TYPE_CHANNEL (slow_channel_get_type())
G_DECLARE_FINAL_TYPE(SlowChannel, slow_channel, SLOW, CHANNEL, GObject)

struct _SlowChannel {
    GObject parent_instance;
};

static void slow_channel_iface_init(LcChannelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(SlowChannel, slow_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, slow_channel_iface_init))

static const gchar *
slow_get_id(LcChannel *channel)
{
    (void)channel;
    return "slow";
}

static gboolean
slow_is_connected(LcChannel *channel)
{
    (void)channel;
    return TRUE;
}

static void
slow_connect_async(LcChannel *channel, GCancellable *cancellable,
                   GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = g_task_new(channel, cancellable, callback,
                                       user_data);

    g_task_return_boolean(task, TRUE);
}

static gboolean
slow_has_closed(gpointer data)
{
    g_task_return_boolean(G_TASK(data), TRUE);
    return G_SOURCE_REMOVE;
}

static void
slow_disconnect_async(LcChannel *channel, GCancellable *cancellable,
                      GAsyncReadyCallback callback, gpointer user_data)
{
    GTask *task = g_task_new(channel, NULL, callback, user_data);
    g_autoptr(GSource) source = g_timeout_source_new(CLOSING_MS);

    (void)cancellable;
    g_source_set_callback(source, slow_has_closed, task, g_object_unref);
    g_source_attach(source, g_task_get_context(task));
}

static gboolean
slow_finish(LcChannel *channel, GAsyncResult *result, GError **error)
{
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
slow_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id = slow_get_id;
    iface->get_display_name = slow_get_id;
    iface->is_connected = slow_is_connected;
    iface->connect_async = slow_connect_async;
    iface->connect_finish = slow_finish;
    iface->disconnect_async = slow_disconnect_async;
    iface->disconnect_finish = slow_finish;
}

static void
slow_channel_class_init(SlowChannelClass *klass)
{
    (void)klass;
}

static void
slow_channel_init(SlowChannel *self)
{
    (void)self;
}

typedef struct {
    gchar             *dir;
    ClawtConfig       *config;
    ClawtAgentRuntime *runtime;
    guint              exits;
    guint              finished;
    guint              ticks;
} Fixture;

static void
on_exited(ClawtAgentRuntime *runtime, gboolean clean, const gchar *detail,
          gpointer data)
{
    (void)runtime;
    (void)detail;
    g_assert_true(clean);
    ((Fixture *)data)->exits++;
}

static void
on_finished(GObject *source, GAsyncResult *result, gpointer data)
{
    clawt_agent_runtime_stop_finish(CLAWT_AGENT_RUNTIME(source), result);
    ((Fixture *)data)->finished++;
}

static gboolean
on_tick(gpointer data)
{
    ((Fixture *)data)->ticks++;
    return G_SOURCE_CONTINUE;
}

/* Starts the agent and gives it the slow channel. */
static void
fixture_start(Fixture *fx)
{
    g_autoptr(SlowChannel) channel = g_object_new(SLOW_TYPE_CHANNEL, NULL);
    g_autoptr(GError) error = NULL;
    LcApp *app;

    clawt_agent_runtime_start(fx->runtime, &error);
    g_assert_no_error(error);
    app = clawt_embedded_runtime_get_app(CLAWT_EMBEDDED_RUNTIME(fx->runtime));
    g_assert_true(lc_channel_manager_register(
        lc_app_get_channel_manager(app), LC_CHANNEL(channel)));
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    g_autofree gchar *lc_path = NULL;
    g_autofree gchar *lc_yaml = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) agents = NULL;

    (void)data;
    fx->dir = g_dir_make_tmp("clawt-embstop-XXXXXX", &error);
    g_assert_no_error(error);

    lc_path = g_build_filename(fx->dir, "config.yaml", NULL);
    lc_yaml = g_strdup_printf(
        "agent:\n  name: inproc\n  workspace: %s\n"
        "ai:\n  provider: claude-code\n  model: sonnet\n"
        "session:\n  persist_dir: %s/sessions\n", fx->dir, fx->dir);
    g_assert_true(g_file_set_contents(lc_path, lc_yaml, -1, NULL));

    path = g_build_filename(fx->dir, "clawtilla.yaml", NULL);
    yaml = g_strdup_printf(
        "daemon:\n  state_dir: %s\ndefaults:\n  workspace_root: %s/ws\n"
        "agents:\n  - id: inproc\n    runtime:\n      type: embedded\n",
        fx->dir, fx->dir);
    g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
    fx->config = clawt_config_load(path, &error);
    g_assert_no_error(error);

    fx->runtime = CLAWT_AGENT_RUNTIME(clawt_embedded_runtime_new(
        clawt_config_get_agent(fx->config, "inproc"), lc_path, NULL));
    g_signal_connect(fx->runtime, "exited", G_CALLBACK(on_exited), fx);
    fixture_start(fx);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
    (void)data;
    g_clear_object(&fx->runtime);
    g_clear_object(&fx->config);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    clawt_test_remove_tree(fx->dir);
    g_free(fx->dir);
}

/* Runs the loop until @count is @wanted, or fails after 20 seconds. */
static void
run_until(const guint *count, guint wanted)
{
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (*count < wanted && g_get_monotonic_time() < deadline) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_cmpuint(*count, ==, wanted);
}

/*
 * The loop goes on while the agent closes, the agent counts as alive until
 * it has, a start is refused meanwhile, a second stop joins the first, and
 * its end is said once.  Then it starts again.
 */
static void
test_the_loop_goes_on(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    guint tick = g_timeout_add(10, on_tick, fx);

    (void)data;
    clawt_agent_runtime_stop_async(fx->runtime, on_finished, fx);
    g_assert_cmpuint(fx->finished, ==, 0);
    clawt_agent_runtime_stop_async(fx->runtime, on_finished, fx);

    run_until(&fx->ticks, 5);
    g_assert_cmpuint(fx->finished, ==, 0);
    g_assert_cmpuint(fx->exits, ==, 0);
    g_assert_true(clawt_agent_runtime_is_alive(fx->runtime));
    g_assert_false(clawt_agent_runtime_start(fx->runtime, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE);

    run_until(&fx->finished, 2);
    g_source_remove(tick);
    g_assert_cmpuint(fx->exits, ==, 1);
    g_assert_false(clawt_agent_runtime_is_alive(fx->runtime));

    fixture_start(fx);
    g_assert_true(clawt_agent_runtime_is_alive(fx->runtime));
    clawt_agent_runtime_stop(fx->runtime);
    g_assert_cmpuint(fx->exits, ==, 2);
}

/* A blocking stop ends one on its way, and whoever waited is told. */
static void
test_a_blocking_stop_joins(Fixture *fx, gconstpointer data)
{
    (void)data;
    clawt_agent_runtime_stop_begin(fx->runtime);
    g_assert_true(clawt_agent_runtime_is_alive(fx->runtime));
    clawt_agent_runtime_stop_async(fx->runtime, on_finished, fx);

    clawt_agent_runtime_stop(fx->runtime);
    g_assert_false(clawt_agent_runtime_is_alive(fx->runtime));
    run_until(&fx->finished, 1);
    g_assert_cmpuint(fx->exits, ==, 1);

    /* Nothing left to stop. */
    clawt_agent_runtime_stop_async(fx->runtime, on_finished, fx);
    run_until(&fx->finished, 2);
    g_assert_cmpuint(fx->exits, ==, 1);
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add("/embedded-stop/the-loop-goes-on", Fixture, NULL,
               fixture_setup, test_the_loop_goes_on, fixture_teardown);
    g_test_add("/embedded-stop/a-blocking-stop-joins", Fixture, NULL,
               fixture_setup, test_a_blocking_stop_joins, fixture_teardown);

    return g_test_run();
}
