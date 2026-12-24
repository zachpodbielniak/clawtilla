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

/* Whether @pods is in one of @agent's computer.host.deny_paths. */
static gboolean
is_denied(ClawtAgentConfig *agent, const gchar *pods)
{
    g_auto(GStrv) denied = clawt_agent_config_get_string_list(
        agent, "computer.host.deny_paths");
    guint i;

    for (i = 0; denied != NULL && denied[i] != NULL; i++)
        if (is_beneath(pods, denied[i]))
            return TRUE;

    return FALSE;
}

/*
 * What @agent's host computer lets it write that holds @pods, or NULL.
 *
 * Asked only of a computer that is one: the keys may be left over from
 * before its type was changed.  And a denial wins, as it does in the
 * sandbox: `allow_paths: [~]` with the pods denied is a fleet that did
 * just what the documentation asks for.
 */
static gchar *
host_writer(ClawtAgentConfig *agent, const gchar *pods)
{
    const gchar *id = clawt_agent_config_get_id(agent);
    gint type = clawt_agent_config_get_enum(agent, "computer.type");
    g_autofree gchar *root = NULL;
    g_auto(GStrv) allowed = NULL;
    guint i;

    if ((type != CLAWT_COMPUTER_HOST && type != CLAWT_COMPUTER_DISPLAY) ||
        is_denied(agent, pods))
        return NULL;

    root = clawt_agent_config_get_path_value(agent, "computer.host.root");
    if (is_beneath(pods, root))
        return g_strdup_printf("%s may write to %s (computer.host.root)", id,
                               root);

    allowed = clawt_agent_config_get_string_list(agent,
                                                 "computer.host.allow_paths");
    for (i = 0; allowed != NULL && allowed[i] != NULL; i++)
        if (is_beneath(pods, allowed[i]))
            return g_strdup_printf("%s may write to %s "
                                   "(computer.host.allow_paths)", id,
                                   allowed[i]);

    return NULL;
}

/* What gives an agent a hand in @pods, a canonical path, or NULL. */
static gchar *
writer_of(ClawtDaemon *self, const gchar *pods)
{
    GPtrArray *agents = clawt_config_get_agents(self->config);
    g_autoptr(GPtrArray) shared = clawt_config_get_default_mounts(
        self->config);
    guint i;
    guint j;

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
        gchar *writer;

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

        writer = host_writer(agent, pods);
        if (writer != NULL)
            return writer;
    }

    return NULL;
}

/*
 * What gives an agent a hand in @directory, in words, or NULL.
 *
 * A pod file is code this process runs, outside every box and limit an
 * agent has.  So the directory they are in must not be one an agent is
 * given to write in: its workspace, the exchange, a folder mounted
 * read-write into its computer, a path its host computer may use.  Nor
 * may a link in it lead to such a place: what is read is the file at the
 * end.  This is about what is granted; an agent with no box runs as the
 * same user and nothing here can keep it from a file of that user's.
 */
gchar *
clawt_daemon_automation_writer(ClawtDaemon *self, const gchar *directory)
{
    gchar *real = realpath(directory, NULL);
    g_autofree gchar *pods = g_strdup(real);
    g_autoptr(GDir) dir = NULL;
    const gchar *name;
    gchar *writer;

    free(real);

    if (pods == NULL)
        return NULL;

    writer = writer_of(self, pods);
    if (writer != NULL)
        return writer;

    dir = g_dir_open(pods, 0, NULL);

    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = g_build_filename(pods, name, NULL);
        g_autofree gchar *target = NULL;

        if (!g_str_has_suffix(name, ".pod") ||
            !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
            continue;

        real = realpath(path, NULL);
        target = g_strdup(real);
        free(real);
        writer = target != NULL ? writer_of(self, target) : NULL;

        if (writer != NULL) {
            gchar *said = g_strdup_printf("%s is a link to %s, and %s", name,
                                          target, writer);

            g_free(writer);
            return said;
        }
    }

    return NULL;
}
