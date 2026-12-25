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

static void
embedded_runtime_stop(ClawtAgentRuntime *runtime)
{
    ClawtEmbeddedRuntime *self = CLAWT_EMBEDDED_RUNTIME(runtime);

    if (!self->running)
        return;

    self->running = FALSE;

    if (self->app != NULL) {
        lc_app_stop_embedded(self->app);
        g_clear_object(&self->app);
    }

    clawt_agent_runtime_record_exit(runtime, TRUE, "stopped");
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
    runtime_class->is_alive = embedded_runtime_is_alive;
    runtime_class->get_pid = embedded_runtime_get_pid;
    runtime_class->get_caps = embedded_runtime_get_caps;
}

static void
clawt_embedded_runtime_init(ClawtEmbeddedRuntime *self)
{
    self->running = FALSE;
}
