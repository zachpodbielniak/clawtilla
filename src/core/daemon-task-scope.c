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

#include <sys/stat.h>

typedef struct {
    ClawtDaemon *daemon;
    gchar       *agent_id;
    gboolean     was_available;
    gboolean     from_probe;
} ScopeWait;

static void
scope_wait_free(gpointer data)
{
    ScopeWait *wait = data;

    g_free(wait->agent_id);
    g_free(wait);
}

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

/*
 * The directory is ready, or it will not be.  Runs on the daemon
 * context, after the router has put the leased delivery back, and
 * drains that agent again.  A failure still delivers, with no
 * task_cgroup, and warns only when the host had looked usable.
 */
static void
on_scope_ready(ClawtTaskScopes *scopes,
               const gchar     *task_id,
               const gchar     *dir,
               const GError    *error,
               gpointer         user_data)
{
    ScopeWait *wait = user_data;
    ClawtDaemon *self = wait->daemon;

    (void)scopes;
    (void)dir;

    if (error != NULL &&
        !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
        (wait->was_available ||
         (wait->from_probe &&
          !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))))
        g_warning("task %s runs outside a cgroup of its own, so its "
                  "processes outlive it: %s",
                  task_id != NULL ? task_id : "?", error->message);

    if (!self->running || self->router == NULL || self->task_scopes == NULL)
        return;

    clawt_mailbox_router_drain(self->router, wait->agent_id);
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
    ScopeWait *wait;
    gboolean was_available;
    gboolean from_probe;
    const gchar *dir;
    g_autoptr(GError) error = NULL;

    agent = clawt_agent_manager_get(self->agents, agent_id);
    if (agent == NULL)
        return NULL;

    runtime = clawt_agent_get_runtime(agent);
    if (CLAWT_IS_PROCESS_RUNTIME(runtime) &&
        clawt_process_runtime_get_confined(CLAWT_PROCESS_RUNTIME(runtime)))
        return NULL;

    was_available = clawt_task_scopes_get_available(self->task_scopes);
    dir = clawt_task_scopes_enter(self->task_scopes, task_id, &error);
    if (dir != NULL)
        return g_strdup(dir);

    from_probe = error != NULL &&
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PENDING);
    if (from_probe ||
        (error != NULL &&
         g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))) {
        wait = g_new0(ScopeWait, 1);
        wait->daemon = self;
        wait->agent_id = g_strdup(agent_id);
        wait->was_available = was_available;
        wait->from_probe = from_probe;
        clawt_task_scopes_enter_async(self->task_scopes, task_id,
                                      on_scope_ready, wait, scope_wait_free);
        clawt_mailbox_router_defer_scope(router);
        return NULL;
    }

    if (was_available && error != NULL)
        g_warning("task %s runs outside a cgroup of its own, so its "
                  "processes outlive it: %s", task_id, error->message);
    return NULL;
}

/*
 * Which daemon this is, to the scopes: its state directory, by device
 * and inode.  That outlives a restart, and a copy of the directory --
 * whose daemon knows the same tasks -- has another (VENTURE #1080).
 */
static gchar *
scope_owner(ClawtDaemon *self)
{
    struct stat st;

    if (self->state_dir == NULL || stat(self->state_dir, &st) != 0)
        return NULL;

    return g_strdup_printf("%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT,
                           (guint64)st.st_dev, (guint64)st.st_ino);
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
    g_autofree gchar *owner = NULL;

    g_return_if_fail(self->router != NULL);

    owner = scope_owner(self);
    self->task_scopes = clawt_task_scopes_new(self->main_context);
    clawt_task_scopes_set_owner(self->task_scopes, owner);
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

    /* The directory waits for the same turn the scope does. */
    clawt_daemon_session_dirs_settle(self);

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
    if (self->task_scopes != NULL)
        clawt_task_scopes_stop(self->task_scopes);
    g_clear_object(&self->task_scopes);
}
