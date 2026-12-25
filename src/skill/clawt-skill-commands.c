/*
 * clawt-skill-commands.c - `/name` in clawtilla's own chat
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "skill/clawt-skill-commands.h"
#include "skill/clawt-skill-provision.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* What one agent's commands and skills may come to when they are copied. */
#define STAGE_LEVELS     (4)
#define STAGE_FILES_MAX  (2000)
#define STAGE_FILE_BYTES (1024 * 1024)
#define STAGE_BYTES_MAX  (16 * 1024 * 1024)

#include <ai-glib.h>

void
clawt_skill_command_free(ClawtSkillCommand *self)
{
    if (self == NULL)
        return;

    g_free(self->name);
    g_free(self->description);
    g_free(self->argument_hint);
    g_free(self->origin);
    g_free(self);
}

/*
 * A command set over one agent's workspace.
 *
 * The shell policy is pinned to NEVER, and the reason is two rules at
 * once.  ai-glib's default is opt-in: a resource declaring `shell: true`
 * has its `` !`cmd` `` backticks executed at resolve time.  Here that
 * would be a subprocess run on the daemon's main context from inside an
 * IPC handler, which is the thing this codebase has fixed five separate
 * times -- and it would let a file in a skills directory decide to run
 * code on the daemon's host, which is a permission nobody granted by
 * assigning a skill.  Expansion here produces text and nothing else.
 */
/* ── What a sandboxed agent's workspace holds ────────────────────── */

typedef struct {
    GStrv  roots;     /* the skill library's directories, which it links to */
    guint  files;
    gsize  bytes;
} Stage;

/*
 * Where the links clawtilla puts in a workspace lead: clawtilla.yaml's
 * skill directories and the bundled ones.
 */
static GStrv
skill_roots(ClawtConfig *config)
{
    g_autoptr(GStrvBuilder) roots = g_strv_builder_new();
    g_autofree gchar *own = clawt_config_get_path_value(config, "skills.dir");
    g_autofree gchar *state = clawt_config_get_path_value(config,
                                                          "daemon.state_dir");
    g_auto(GStrv) extra = clawt_config_get_string_list(config,
                                                       "skills.extra_dirs");
    guint i;

    if (own != NULL && *own != '\0')
        g_strv_builder_add(roots, own);
    if (state != NULL && *state != '\0') {
        g_autofree gchar *bundled = g_build_filename(state, "bundled-skills",
                                                     NULL);

        g_strv_builder_add(roots, bundled);
    }
    for (i = 0; extra != NULL && extra[i] != NULL; i++) {
        g_autofree gchar *path = clawt_expand_path(g_strstrip(extra[i]));

        if (path != NULL && *path != '\0')
            g_strv_builder_add(roots, path);
    }

    return g_strv_builder_end(roots);
}

/*
 * What the link @name in @dir says, when it names something in the skill
 * library.  By its text, as the provisioning tells its own links: what a
 * library entry is itself, often a link into a checkout, is the
 * operator's affair.
 */
static gchar *
library_target(const Stage *stage, gint dir, const gchar *name)
{
    gchar target[PATH_MAX];
    gssize length = readlinkat(dir, name, target, sizeof target - 1);
    g_autofree gchar *plain = NULL;
    guint i;

    if (length <= 0)
        return NULL;
    target[length] = '\0';
    if (*target != '/')
        return NULL;

    plain = g_canonicalize_filename(target, NULL);
    for (i = 0; stage->roots[i] != NULL; i++) {
        g_autofree gchar *root = g_canonicalize_filename(stage->roots[i],
                                                         NULL);

        if (g_str_has_prefix(plain, root) && plain[strlen(root)] == '/')
            return g_steal_pointer(&plain);
    }

    return NULL;
}

/* The regular file @fd, which is taken over, as @to. */
static void
stage_file(Stage *stage, gint fd, const gchar *to)
{
    g_autofree gchar *text = NULL;
    struct stat info;
    gsize length = 0;

    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
        info.st_size <= STAGE_FILE_BYTES && stage->files < STAGE_FILES_MAX &&
        stage->bytes + (gsize)info.st_size <= STAGE_BYTES_MAX) {
        text = g_malloc((gsize)info.st_size + 1);
        while (length < (gsize)info.st_size) {
            gssize got = read(fd, text + length,
                              (gsize)info.st_size - length);

            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0)
                break;
            length += (gsize)got;
        }
        stage->files++;
        stage->bytes += length;
        g_file_set_contents(to, text, (gssize)length, NULL);
    } else {
        g_debug("skill commands: left out %s", to);
    }
    close(fd);
}

/*
 * The Markdown under @fd, which is taken over, as @to.  @trusted once it
 * is in the skill library, where links are the operator's and followed.
 */
static void
stage_dir(Stage *stage, gint fd, const gchar *to, gboolean trusted,
          guint depth)
{
    DIR *listing = fdopendir(fd);
    struct dirent *entry;
    guint seen = 0;

    if (listing == NULL) {
        close(fd);
        return;
    }

    g_mkdir_with_parents(to, 0700);
    while (depth < STAGE_LEVELS && seen < STAGE_FILES_MAX &&
           (entry = readdir(listing)) != NULL) {
        const gchar *name = entry->d_name;
        g_autofree gchar *target = NULL;
        g_autofree gchar *path = NULL;
        struct stat info;
        gint below;

        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        seen++;

        /* Not blocking: what is a file now can be a FIFO when it is opened. */
        below = openat(fd, name, O_RDONLY | O_NONBLOCK | O_CLOEXEC |
                                 (trusted ? 0 : O_NOFOLLOW));
        if (below < 0 && errno == ELOOP && !trusted &&
            (target = library_target(stage, fd, name)) != NULL)
            below = open(target, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (below < 0)
            continue;

        path = g_build_filename(to, name, NULL);
        if (fstat(below, &info) == 0 && S_ISDIR(info.st_mode))
            stage_dir(stage, below, path, trusted || target != NULL,
                      depth + 1);
        else if (g_str_has_suffix(name, ".md"))
            stage_file(stage, below, path);
        else
            close(below);
    }
    closedir(listing);
}

/*
 * The registry of an agent whose sandbox can write its workspace.
 *
 * ai-glib opens what it finds by name, on the daemon's loop: a link there
 * would show the agent a file of the operator's as a command of its own,
 * and a FIFO would stop the daemon.  So what is a file and small enough is
 * copied to a directory of ours, and that is what is scanned.
 */
static AiResourceRegistry *
registry_from_copy(ClawtAgentConfig *agent, const gchar *workspace)
{
    static const AiResourceKind kinds[] = {
        AI_RESOURCE_COMMAND, AI_RESOURCE_SKILL, AI_RESOURCE_AGENT
    };
    AiResourceRegistry *registry;
    g_autofree gchar *copy = g_dir_make_tmp("clawt-commands-XXXXXX", NULL);
    g_autoptr(GError) error = NULL;
    Stage stage = { NULL, 0, 0 };
    guint i;

    if (copy == NULL)
        return NULL;

    /* Empty as yet: this is for the names of the directories it reads. */
    registry = ai_resource_registry_new();
    ai_resource_registry_set_working_directory(registry, copy);

    stage.roots = skill_roots(clawt_agent_config_get_config(agent));
    for (i = 0; i < G_N_ELEMENTS(kinds); i++) {
        g_auto(GStrv) paths =
            ai_resource_registry_get_search_paths(registry, kinds[i]);
        guint n;

        for (n = 0; paths[n] != NULL; n++) {
            const gchar *below;
            gint fd;

            if (!g_str_has_prefix(paths[n], copy) ||
                paths[n][strlen(copy)] != '/' ||
                g_file_test(paths[n], G_FILE_TEST_EXISTS))
                continue;
            below = paths[n] + strlen(copy) + 1;

            fd = clawt_beneath_open_dir(workspace, below, FALSE, NULL);
            if (fd >= 0)
                stage_dir(&stage, fd, paths[n], FALSE, 0);
        }
    }
    g_strfreev(stage.roots);

    ai_resource_registry_scan(registry);

    if (!clawt_remove_tree(copy, g_get_tmp_dir(), &error))
        g_message("skill commands: %s", error->message);

    return registry;
}

/* Every command, skill and agent the agent's workspace holds. */
static AiResourceRegistry *
registry_for(ClawtAgentConfig *agent)
{
    g_autofree gchar *workspace = clawt_agent_config_get_workspace(agent);
    AiResourceRegistry *registry;

    if (workspace == NULL)
        return NULL;

    if (!clawt_agent_config_follows_links(agent))
        return registry_from_copy(agent, workspace);

    registry = ai_resource_registry_new();
    ai_resource_registry_set_working_directory(registry, workspace);
    ai_resource_registry_scan(registry);
    return registry;
}

static AiCommandSet *
command_set_for(ClawtAgentConfig *agent)
{
    g_autoptr(AiResourceRegistry) registry = registry_for(agent);
    AiCommandSet *set;

    if (registry == NULL)
        return NULL;

    set = ai_command_set_new(registry);
    ai_command_set_set_shell_policy(set, AI_COMMAND_SHELL_NEVER);

    return set;
}

static gint
compare_commands(gconstpointer a, gconstpointer b)
{
    ClawtSkillCommand *const *x = a;
    ClawtSkillCommand *const *y = b;

    return g_strcmp0((*x)->name, (*y)->name);
}

GPtrArray *
clawt_skill_commands_list(ClawtAgentConfig *agent)
{
    g_autoptr(AiCommandSet) set = NULL;
    GPtrArray *out;
    GList *commands;
    GList *l;

    g_return_val_if_fail(agent != NULL, NULL);

    out = g_ptr_array_new_with_free_func(
        (GDestroyNotify)clawt_skill_command_free);

    set = command_set_for(agent);

    if (set == NULL)
        return out;

    commands = ai_command_set_list(set);

    for (l = commands; l != NULL; l = l->next) {
        AiCommand *command = l->data;
        ClawtSkillCommand *entry;
        const gchar *name = ai_command_get_name(command);

        /*
         * A resource whose name is not a valid command is skipped
         * rather than offered.  ai-glib names a namespaced file
         * `git:status`, which is a real command in claude's own
         * vocabulary and is not one clawtilla can round-trip: the name
         * comes back over IPC and is looked up again, and a colon is
         * not in the gate this subsystem validates against.
         */
        if (name == NULL || strchr(name, ':') != NULL ||
            strchr(name, '/') != NULL || strchr(name, ' ') != NULL)
            continue;

        entry = g_new0(ClawtSkillCommand, 1);
        entry->name = g_strdup(name);
        entry->description = g_strdup(ai_command_get_description(command));
        entry->argument_hint =
            g_strdup(ai_command_get_argument_hint(command));
        entry->origin = g_strdup(ai_command_get_origin(command));

        g_ptr_array_add(out, entry);
    }

    g_list_free_full(commands, g_object_unref);
    g_ptr_array_sort(out, compare_commands);

    return out;
}

gchar *
clawt_skill_commands_expand(ClawtAgentConfig  *agent,
                            const gchar       *name,
                            const gchar       *arguments,
                            GError           **error)
{
    g_autoptr(AiCommandSet) set = NULL;
    g_autoptr(AiCommandResult) result = NULL;
    g_autoptr(GError) local_error = NULL;
    g_autofree gchar *line = NULL;
    const gchar *bare;

    g_return_val_if_fail(agent != NULL, NULL);

    if (name == NULL || *name == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "a command name is required");
        return NULL;
    }

    bare = (name[0] == '/') ? name + 1 : name;

    /*
     * A skill is named, not pasted (0.51.1).  Its body used to be
     * expanded into the message -- the whole procedure in the transcript,
     * a wall of text in every client to scroll past -- and only its
     * SKILL.md at that, so a skill with scripts or reference files beside
     * it lost them.  The agent's harness has the skill installed where it
     * looks for skills (that is what assigning one does), so a line
     * naming it is enough, and the harness loads it whole.
     */
    {
        g_autoptr(AiResourceRegistry) registry = registry_for(agent);

        if (registry != NULL &&
            ai_resource_registry_lookup(registry, AI_RESOURCE_SKILL, bare) !=
                NULL)
            return clawt_skill_commands_invocation(bare, arguments);
    }

    set = command_set_for(agent);

    if (set == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "this agent has no workspace to read commands "
                            "from");
        return NULL;
    }

    line = g_strdup_printf("/%s%s%s", bare,
                           (arguments != NULL && *arguments != '\0')
                               ? " " : "",
                           (arguments != NULL) ? arguments : "");

    /*
     * NULL cwd and NULL cancellable, which with the NEVER policy above
     * means no path through here can start a process.  Both are passed
     * explicitly rather than left to a default so that a later reader
     * can see the shell path is closed at both ends.
     */
    result = ai_command_set_resolve(set, line, NULL, NULL, &local_error);

    if (result == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            local_error != NULL
                                ? local_error->message
                                : "no such command");
        return NULL;
    }

    switch (ai_command_result_get_outcome(result)) {
    case AI_COMMAND_OUTCOME_PROMPT:
    case AI_COMMAND_OUTCOME_AGENT:
        return g_strdup(ai_command_result_get_prompt(result));

    case AI_COMMAND_OUTCOME_BUILTIN:
        /*
         * clawtilla registers no builtins with the set, so this can
         * only be reached if ai-glib gains one.  Named rather than
         * returned as an empty prompt, which would send an empty
         * message to an agent and cost a turn.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "'/%s' is handled by the CLI itself, not by clawtilla",
                    bare);
        return NULL;

    case AI_COMMAND_OUTCOME_NOT_A_COMMAND:
    default:
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "'/%s' is not a command this agent has", bare);
        return NULL;
    }
}

gboolean
clawt_skill_command_line_is_command(const gchar *line)
{
    if (line == NULL)
        return FALSE;

    return ai_command_set_is_command_line(line);
}

gchar *
clawt_skill_commands_invocation(const gchar *name, const gchar *arguments)
{
    const gchar *bare;

    g_return_val_if_fail(name != NULL, NULL);

    bare = (name[0] == '/') ? name + 1 : name;

    /* What was typed after the name follows on its own, untouched. */
    {
        g_autofree gchar *trimmed = g_strstrip(g_strdup(arguments != NULL
                                                        ? arguments : ""));

        if (*trimmed != '\0')
            return g_strdup_printf("Use skill: %s\n\n%s", bare, trimmed);
    }
    return g_strdup_printf("Use skill: %s", bare);
}
