/*
 * clawt-embedded-runtime.c - Running an agent inside the daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "agent/clawt-embedded-runtime.h"
#include "usage/clawt-agent-db.h"

struct _ClawtEmbeddedRuntime {
    ClawtAgentRuntime parent_instance;

    gchar        *config_path;
    GMainContext *main_context;
    LcApp        *app;
    gboolean      running;
    gboolean      leaving;      /* a stop is on its way; running until then */

    /*
     * The database its libreclaw has open in this process, from the first
     * start until this object goes (clawt_agent_db_set_in_process()):
     * something of that libreclaw may still hold it when a stop returns.
     */
    gchar        *db_path;
};

G_DEFINE_FINAL_TYPE(ClawtEmbeddedRuntime, clawt_embedded_runtime,
                    CLAWT_TYPE_AGENT_RUNTIME)

ClawtEmbeddedRuntime *
clawt_embedded_runtime_new(ClawtAgentConfig *config,
                           const gchar      *config_path,
                           GMainContext     *main_context)
{
    ClawtEmbeddedRuntime *self;

    g_return_val_if_fail(config != NULL, NULL);
    g_return_val_if_fail(config_path != NULL, NULL);

    self = g_object_new(CLAWT_TYPE_EMBEDDED_RUNTIME, NULL);
    self->config_path = g_strdup(config_path);

    clawt_agent_runtime_bind_config(CLAWT_AGENT_RUNTIME(self), config);

    if (main_context != NULL)
        self->main_context = g_main_context_ref(main_context);

    return self;
}

void
clawt_embedded_runtime_set_config_path(ClawtEmbeddedRuntime *self,
                                       const gchar          *path)
{
    g_autofree gchar *copy = g_strdup(path);

    g_return_if_fail(CLAWT_IS_EMBEDDED_RUNTIME(self));
    g_return_if_fail(path != NULL);

    g_free(self->config_path);
    self->config_path = g_steal_pointer(&copy);
}

LcApp *
clawt_embedded_runtime_get_app(ClawtEmbeddedRuntime *self)
{
    g_return_val_if_fail(CLAWT_IS_EMBEDDED_RUNTIME(self), NULL);

    return self->app;
}

static gboolean
embedded_runtime_start(ClawtAgentRuntime *runtime, GError **error)
{
    ClawtEmbeddedRuntime *self = CLAWT_EMBEDDED_RUNTIME(runtime);
    g_autoptr(GError) local = NULL;

    /* Two libreclaws would have one database and one set of sessions. */
    if (self->leaving) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "%s is still stopping",
                    clawt_agent_runtime_get_agent_id(runtime));
        return FALSE;
    }

    if (self->running)
        return TRUE;

    {
        ClawtAgentConfig *config = clawt_agent_runtime_get_config(runtime);

        if (config != NULL &&
            !clawt_agent_launch_check_libreclaw(
                clawt_agent_confine_tools_wanted(config), NULL, error))
            return FALSE;

        /* What ai.environment names in the configuration it reads. */
        if (config != NULL && clawt_agent_confine_tools_wanted(config)) {
            g_autofree gchar *state_dir =
                clawt_agent_launch_state_dir(self->config_path);
            g_autofree gchar *git_dir = clawt_agent_launch_git_dir(state_dir);

            if (!clawt_agent_launch_make_git_dir(git_dir, error))
                return FALSE;
        }
    }

    /*
     * The daemon's own PodEngine is not shared here.  Sharing it would be
     * cheaper, but it would also let one agent's container operations
     * cancel another's, and the daemon has no way to tell them apart
     * afterwards.
     */
    if (self->db_path == NULL) {
        g_autofree gchar *state_dir =
            clawt_agent_launch_state_dir(self->config_path);

        self->db_path = clawt_usage_database_path(state_dir);
        clawt_agent_db_set_in_process(self->db_path, TRUE);
    }

    self->app = lc_app_new_embedded(self->config_path, self->main_context,
                                    NULL);

    if (self->app == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
                    "could not create an embedded agent for %s",
                    clawt_agent_runtime_get_agent_id(runtime));
        return FALSE;
    }

    /*
     * Config errors surface here rather than at construction: libreclaw
     * loads the file during start, not during new().
     */
    if (!lc_app_start_embedded(self->app, &local)) {
        g_clear_object(&self->app);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_RUNTIME_SPAWN,
                    "%s could not start: %s",
                    clawt_agent_runtime_get_agent_id(runtime),
                    local != NULL ? local->message : "unknown reason");
        return FALSE;
    }

    self->running = TRUE;

    clawt_agent_runtime_record_log_line(
        runtime, "started in-process (embedded runtime)");

    return TRUE;
}

/* The libreclaw is gone: said once, by whichever stop ended first. */
static void
app_is_gone(ClawtEmbeddedRuntime *self)
{
    self->leaving = FALSE;
    self->running = FALSE;
    g_clear_object(&self->app);
    clawt_agent_runtime_record_exit(CLAWT_AGENT_RUNTIME(self), TRUE,
                                    "stopped");
}

/*
 * Blocks for as long as libreclaw takes to end its turns and close its
 * channels, four seconds at most.  A stop on its way is finished here.
 */
static void
embedded_runtime_stop(ClawtAgentRuntime *runtime)
{
    ClawtEmbeddedRuntime *self = CLAWT_EMBEDDED_RUNTIME(runtime);

    if (!self->running)
        return;

    if (self->app != NULL)
        lc_app_stop_embedded(self->app);

    /* Its callbacks may have run in there, and said it already. */
    if (self->running)
        app_is_gone(self);
}

typedef struct {
    ClawtEmbeddedRuntime *self;
    GTask                *task;     /* nullable: nobody waits */
} EmbeddedStop;

static void
on_app_stopped(GObject *source, GAsyncResult *result, gpointer user_data)
{
    EmbeddedStop *stop = user_data;
    ClawtEmbeddedRuntime *self = stop->self;
    g_autoptr(GError) error = NULL;

    if (!lc_app_stop_embedded_finish(LC_APP(source), result, &error))
        g_warning("embedded agent %s: %s",
                  clawt_agent_runtime_get_agent_id(CLAWT_AGENT_RUNTIME(self)),
                  error != NULL ? error->message : "it did not stop cleanly");

    /* Not when a blocking stop was first, or it has been started again. */
    if (self->running && self->app == LC_APP(source))
        app_is_gone(self);

    if (stop->task != NULL) {
        g_task_return_boolean(stop->task, TRUE);
        g_object_unref(stop->task);
    }

    g_object_unref(self);
    g_free(stop);
}

/* Takes @task; libreclaw joins a second stop to the first. */
static void
stop_without_waiting(ClawtEmbeddedRuntime *self, GTask *task)
{
    EmbeddedStop *stop;

    if (!self->running || self->app == NULL) {
        if (task != NULL) {
            g_task_return_boolean(task, TRUE);
            g_object_unref(task);
        }
        return;
    }

    stop = g_new0(EmbeddedStop, 1);
    stop->self = g_object_ref(self);
    stop->task = task;
    self->leaving = TRUE;

    /* Its callback comes on this thread's context, which has to be the
     * one the daemon runs, not whatever is current here. */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    lc_app_stop_embedded_async(self->app, on_app_stopped, stop);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);
}

static void
embedded_runtime_stop_begin(ClawtAgentRuntime *runtime)
{
    ClawtEmbeddedRuntime *self = CLAWT_EMBEDDED_RUNTIME(runtime);

    if (!self->leaving)
        stop_without_waiting(self, NULL);
}

static void
embedded_runtime_stop_async(ClawtAgentRuntime *runtime, GTask *task)
{
    stop_without_waiting(CLAWT_EMBEDDED_RUNTIME(runtime), task);
}

static gboolean
embedded_runtime_is_alive(ClawtAgentRuntime *runtime)
{
    return CLAWT_EMBEDDED_RUNTIME(runtime)->running;
}

static GPid
embedded_runtime_get_pid(ClawtAgentRuntime *runtime)
{
    (void)runtime;

    /*
     * Zero, not getpid().  Reporting the daemon's own pid would invite a
     * caller to signal it, and killing "the agent" would take the whole
     * fleet with it.
     */
    return 0;
}

/*
 * What running in-process costs.
 *
 * No INTERRUPT: cancelling a turn means signalling a process and there
 * isn't one.  No separate environment or credentials either, which is why
 * the process runtime remains the default.
 */
static ClawtAgentCaps
embedded_runtime_get_caps(ClawtAgentRuntime *runtime)
{
    (void)runtime;

    return CLAWT_AGENT_CAPS_STREAMING;
}

static void
clawt_embedded_runtime_dispose(GObject *object)
{
    ClawtEmbeddedRuntime *self = CLAWT_EMBEDDED_RUNTIME(object);

    if (self->app != NULL) {
        lc_app_stop_embedded(self->app);
        g_clear_object(&self->app);
    }

    self->running = FALSE;

    G_OBJECT_CLASS(clawt_embedded_runtime_parent_class)->dispose(object);
}

static void
clawt_embedded_runtime_finalize(GObject *object)
{
    ClawtEmbeddedRuntime *self = CLAWT_EMBEDDED_RUNTIME(object);

    if (self->db_path != NULL)
        clawt_agent_db_set_in_process(self->db_path, FALSE);
    g_free(self->db_path);
    g_free(self->config_path);
    g_clear_pointer(&self->main_context, g_main_context_unref);

    G_OBJECT_CLASS(clawt_embedded_runtime_parent_class)->finalize(object);
}

static void
clawt_embedded_runtime_class_init(ClawtEmbeddedRuntimeClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    ClawtAgentRuntimeClass *runtime_class = CLAWT_AGENT_RUNTIME_CLASS(klass);

    object_class->dispose = clawt_embedded_runtime_dispose;
    object_class->finalize = clawt_embedded_runtime_finalize;

    runtime_class->start = embedded_runtime_start;
    runtime_class->stop = embedded_runtime_stop;
    runtime_class->stop_begin = embedded_runtime_stop_begin;
    runtime_class->stop_async = embedded_runtime_stop_async;
    runtime_class->is_alive = embedded_runtime_is_alive;
    runtime_class->get_pid = embedded_runtime_get_pid;
    runtime_class->get_caps = embedded_runtime_get_caps;
}

static void
clawt_embedded_runtime_init(ClawtEmbeddedRuntime *self)
{
    self->running = FALSE;
}
