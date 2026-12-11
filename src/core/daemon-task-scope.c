/*
 * daemon-task-scope.c - a task's processes end with the task
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

static gboolean
scope_is_done(ClawtDaemon *self, const gchar *task_id)
{
    ClawtTask *task = clawt_task_manager_get(self->tasks, task_id);
    ClawtAgent *agent;

    if (task == NULL)
        return TRUE;
    if (!clawt_task_is_finished(task))
        return FALSE;
    if (clawt_task_get_state(task) == CLAWT_TASK_CANCELLED)
        return TRUE;

    agent = clawt_agent_manager_get(self->agents,
                                    clawt_task_get_assignee(task));
    return agent == NULL || !clawt_agent_has_turn_for_task(agent, task_id);
}

static gchar *
on_task_scope_wanted(ClawtMailboxRouter *router,
                     const gchar        *agent_id,
                     const gchar        *task_id,
                     gpointer            user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent;
    ClawtAgentRuntime *runtime;
    gboolean was_available;
    const gchar *dir;
    g_autoptr(GError) error = NULL;

    (void)router;

    agent = clawt_agent_manager_get(self->agents, agent_id);
    if (agent == NULL)
        return NULL;

    runtime = clawt_agent_get_runtime(agent);
    if (CLAWT_IS_PROCESS_RUNTIME(runtime) &&
        clawt_process_runtime_get_confined(CLAWT_PROCESS_RUNTIME(runtime)))
        return NULL;

    was_available = clawt_task_scopes_get_available(self->task_scopes);
    dir = clawt_task_scopes_enter(self->task_scopes, task_id, &error);
    if (dir == NULL) {
        if (was_available)
            g_warning("task %s runs outside a cgroup of its own, so its "
                      "processes outlive it: %s", task_id, error->message);
        return NULL;
    }
    return g_strdup(dir);
}

static gboolean
owns_task(const gchar *task_id, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    return clawt_task_manager_get(self->tasks, task_id) != NULL;
}

void
clawt_daemon_task_scope_setup(ClawtDaemon *self)
{
    g_return_if_fail(self->router != NULL);

    self->task_scopes = clawt_task_scopes_new(self->main_context);
    clawt_task_scopes_probe(self->task_scopes, NULL);
    clawt_task_scopes_end_leftovers(self->task_scopes, owns_task, self);
    clawt_mailbox_router_set_task_scope_func(self->router,
                                             on_task_scope_wanted, self);
}

void
clawt_daemon_task_scope_sweep(ClawtDaemon *self)
{
    g_autoptr(GPtrArray) ids = NULL;
    guint i;

    if (self->task_scopes == NULL)
        return;

    ids = clawt_task_scopes_dup_ids(self->task_scopes);
    for (i = 0; i < ids->len; i++) {
        const gchar *task_id = g_ptr_array_index(ids, i);

        if (scope_is_done(self, task_id))
            clawt_task_scopes_end(self->task_scopes, task_id);
    }
}

void
clawt_daemon_task_scope_teardown(ClawtDaemon *self)
{
    if (self->router != NULL)
        clawt_mailbox_router_set_task_scope_func(self->router, NULL, NULL);
    g_clear_object(&self->task_scopes);
}
