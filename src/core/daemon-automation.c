/*
 * daemon-automation.c - Which pod files the daemon runs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

#include <stdlib.h>

/* Whether @pods, a canonical path, is @place or somewhere beneath it. */
static gboolean
is_beneath(const gchar *pods, const gchar *place)
{
    g_autofree gchar *expanded = NULL;
    gchar *real;
    gboolean beneath;

    if (place == NULL || *place == '\0')
        return FALSE;

    expanded = clawt_expand_path(place);
    real = realpath(expanded, NULL);

    /* A place that is not there holds nothing. */
    if (real == NULL)
        return FALSE;

    beneath = clawt_path_is_within(pods, real);
    free(real);

    return beneath;
}

/*
 * What gives an agent a hand in @directory, in words, or NULL.
 *
 * A pod file is code this process runs, outside every box and limit an
 * agent has.  So the directory they are in must not be one an agent is
 * given to write in: its workspace, the exchange, a folder mounted
 * read-write into its computer, a path its host computer may use.  This
 * is about what is granted; an agent with no box runs as the same user
 * and nothing here can keep it from a file of that user's.
 */
gchar *
clawt_daemon_automation_writer(ClawtDaemon *self, const gchar *directory)
{
    GPtrArray *agents = clawt_config_get_agents(self->config);
    g_autoptr(GPtrArray) shared = clawt_config_get_default_mounts(
        self->config);
    g_autofree gchar *pods = NULL;
    gchar *real = realpath(directory, NULL);
    guint i;
    guint j;

    if (real == NULL)
        return NULL;

    pods = g_strdup(real);
    free(real);

    if (self->exchange != NULL &&
        is_beneath(pods, clawt_exchange_get_root(self->exchange)))
        return g_strdup("it is in the exchange directory, which every "
                        "agent writes in");

    for (i = 0; shared != NULL && i < shared->len; i++) {
        ClawtMount *mount = g_ptr_array_index(shared, i);
        g_autofree gchar *source = clawt_mount_resolved_source(mount);

        if (clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RW &&
            is_beneath(pods, source))
            return g_strdup_printf("agents may write to %s, which "
                                   "defaults.mounts shares", source);
    }

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
        const gchar *id = clawt_agent_config_get_id(agent);
        g_autofree gchar *workspace = clawt_agent_config_get_workspace(agent);
        g_autoptr(GPtrArray) mounts = clawt_agent_config_get_mounts(agent);
        g_auto(GStrv) allowed = clawt_agent_config_get_string_list(
            agent, "computer.host.allow_paths");

        if (is_beneath(pods, workspace))
            return g_strdup_printf("it is in %s's workspace", id);

        for (j = 0; mounts != NULL && j < mounts->len; j++) {
            ClawtMount *mount = g_ptr_array_index(mounts, j);
            g_autofree gchar *source = clawt_mount_resolved_source(mount);

            if (clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RW &&
                is_beneath(pods, source))
                return g_strdup_printf("%s may write to %s, which is "
                                       "mounted into its computer", id,
                                       source);
        }

        for (j = 0; allowed != NULL && allowed[j] != NULL; j++)
            if (is_beneath(pods, allowed[j]))
                return g_strdup_printf("%s may write to %s "
                                       "(computer.host.allow_paths)", id,
                                       allowed[j]);
    }

    return NULL;
}
