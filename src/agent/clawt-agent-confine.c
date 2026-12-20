/*
 * clawt-agent-confine.c - Putting an agent's own CLI in a sandbox
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "agent/clawt-agent-confine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libreclaw.h>
#include <ai-glib.h>

gboolean
clawt_agent_confine_wanted(ClawtAgentConfig *config)
{
    g_return_val_if_fail(config != NULL, FALSE);

    return clawt_agent_config_get_enum(config, "runtime.confine") ==
           CLAWT_RUNTIME_CONFINE_BWRAP;
}

gboolean
clawt_agent_confine_tools_wanted(ClawtAgentConfig *config)
{
    g_return_val_if_fail(config != NULL, FALSE);

    return clawt_agent_config_get_boolean(config, "computer.confine_tools");
}

/*
 * The answer per CLI, kept: it is a class datum and cannot change while
 * the process runs, and every agent listing asks it for every agent.
 * The value is the refusal, or "" for a CLI that can be confined.
 */
G_LOCK_DEFINE_STATIC(confine_tools_answers);
static GHashTable *confine_tools_answers;

gchar *
clawt_confine_tools_provider_refusal(const gchar *provider)
{
    const gchar *cli = lc_provider_type_normalize(provider, "agent");
    const gchar *known;
    gchar *answer;

    /* A provider libreclaw does not run is refused elsewhere, by name. */
    if (cli == NULL)
        return g_strdup_printf("provider '%s' is not one libreclaw runs",
                               provider != NULL ? provider : "(none)");

    G_LOCK(confine_tools_answers);
    if (confine_tools_answers == NULL)
        confine_tools_answers = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                      g_free, g_free);
    known = g_hash_table_lookup(confine_tools_answers, cli);
    if (known != NULL) {
        answer = (*known != '\0') ? g_strdup(known) : NULL;
        G_UNLOCK(confine_tools_answers);
        return answer;
    }
    G_UNLOCK(confine_tools_answers);

    /*
     * A probe client, built and dropped: what it can do is a class datum,
     * and building one starts nothing.  The same route the account check
     * takes for config_dir support.
     */
    {
        g_autoptr(AiCliClient) probe =
            lc_client_factory_new(cli, NULL, NULL, NULL, FALSE);

        if (probe == NULL)
            answer = g_strdup_printf("libreclaw could not build a %s client",
                                     cli);
        else if (ai_cli_client_can_confine_tools(probe))
            answer = NULL;
        else
            answer = g_strdup_printf(
                "%s cannot have its own tools taken away: %s", cli,
                ai_cli_client_get_confine_tools_refusal(probe));
    }

    G_LOCK(confine_tools_answers);
    g_hash_table_replace(confine_tools_answers, g_strdup(cli),
                         g_strdup(answer != NULL ? answer : ""));
    G_UNLOCK(confine_tools_answers);

    return answer;
}

const gchar *
clawt_confine_tools_computer_refusal(ClawtComputerType type)
{
    /*
     * No default: below, so -Wswitch names the next computer type and
     * somebody decides whether it can hold a confined agent.  The
     * permissive answer here is the dangerous one.
     */
    switch (type) {
    case CLAWT_COMPUTER_CONTAINER:
    case CLAWT_COMPUTER_VM:
        return NULL;

    case CLAWT_COMPUTER_SSH:
        /*
         * Its workspace, its task checkouts and its conversation
         * directories are on this machine, and nothing mounts them over
         * there: a confined agent could reach none of its own work.
         */
        return "an ssh computer cannot see the agent's workspace, task "
               "checkouts or conversation directories, which stay on this "
               "machine; use a container or a VM";

    case CLAWT_COMPUTER_HOST:
    case CLAWT_COMPUTER_DISPLAY:
        /*
         * The tools run on the host, inside computer.host.confine -- so
         * the agent is confined to what that mode lets clawtilla's own
         * tools reach, which is narrower than what its CLI's tools
         * reached.  Allowed; docs/computers.org says what it buys.
         */
        return NULL;

    case CLAWT_COMPUTER_DISTROBOX:
        return "a distrobox shares the home directory with the host, so "
               "confining the agent's tools to it would confine nothing; "
               "use a container or a VM";

    case CLAWT_COMPUTER_NONE:
        return "the agent has no computer, so with its own tools taken "
               "away it would have no shell and no files at all; give it "
               "a container or a VM";
    }

    return "this computer type has not been checked for confined tools";
}

gchar *
clawt_agent_confine_tools_refusal(ClawtAgentConfig *config)
{
    g_autoptr(GPtrArray) fallbacks = NULL;
    ClawtComputerType type;
    const gchar *computer;
    gchar *why;
    guint i;

    g_return_val_if_fail(config != NULL, NULL);

    type = (ClawtComputerType)clawt_agent_config_get_enum(config,
                                                          "computer.type");
    computer = clawt_confine_tools_computer_refusal(type);
    if (computer != NULL)
        return g_strdup_printf("computer.confine_tools: %s", computer);

    /*
     * A container or VM reaches the agent's checkouts and conversation
     * directories through the workspace mount (they live under the
     * workspace); without it the agent could work on nothing of its own.
     */
    if ((type == CLAWT_COMPUTER_CONTAINER || type == CLAWT_COMPUTER_VM) &&
        !clawt_agent_config_get_boolean(config, "computer.workspace"))
        return g_strdup("computer.confine_tools: needs computer.workspace "
                        "on -- the agent's task checkouts and conversation "
                        "directories are in its workspace, and without the "
                        "mount its computer cannot see them");

    why = clawt_confine_tools_provider_refusal(
        clawt_agent_config_get_string(config, "model.provider"));
    if (why != NULL) {
        g_autofree gchar *owned = why;

        return g_strdup_printf("computer.confine_tools: %s", owned);
    }

    /*
     * Every fallback too: libreclaw switches to one on its own when the
     * primary is out of quota, and a confined agent that failed over onto
     * a CLI with its tools would be unconfined from then on.  ai-glib
     * refuses that run anyway; saying so here makes it a refusal at
     * start rather than a turn that fails at 3 a.m.
     */
    fallbacks = clawt_agent_config_get_fallbacks(config);
    for (i = 0; i < fallbacks->len; i++) {
        const ClawtModelFallback *entry = g_ptr_array_index(fallbacks, i);

        why = clawt_confine_tools_provider_refusal(entry->provider);
        if (why != NULL) {
            g_autofree gchar *owned = why;

            return g_strdup_printf("computer.confine_tools: model.fallbacks "
                                   "entry %u (%s/%s): %s", i + 1,
                                   entry->provider,
                                   entry->model != NULL ? entry->model : "",
                                   owned);
        }
    }

    return NULL;
}

gboolean
clawt_agent_confine_available(void)
{
    g_autofree gchar *bwrap = g_find_program_in_path("bwrap");

    return bwrap != NULL;
}

gboolean
clawt_agent_confine_check(ClawtAgentConfig *config, GError **error)
{
    g_return_val_if_fail(config != NULL, FALSE);

    if (!clawt_agent_confine_wanted(config))
        return TRUE;

    /*
     * An embedded agent is the daemon: there is no child process to wrap,
     * and running it anyway would be running it unconfined while its
     * configuration says otherwise.  Which key asked for it is named,
     * because an agent that inherited bwrap from defaults.confine has
     * nothing in its own block to explain the refusal.
     */
    if (clawt_agent_config_get_enum(config, "runtime.type") ==
            CLAWT_RUNTIME_EMBEDDED) {
        gboolean own = clawt_agent_config_has_key(config, "runtime.confine");

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                    "runtime.confine: bwrap%s cannot apply to "
                    "runtime.type: embedded -- an embedded agent runs "
                    "inside the daemon, so there is no process of its own "
                    "to put in a sandbox. Use runtime.type: process, or "
                    "set this agent's runtime.confine: none",
                    own ? "" : " (from defaults.confine)");
        return FALSE;
    }

    if (!clawt_agent_confine_available()) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "runtime.confine: bwrap needs bubblewrap, which "
                            "is not installed where the daemon runs; "
                            "install it (Fedora: bubblewrap) or set "
                            "runtime.confine: none. The agent is not run "
                            "unconfined instead");
        return FALSE;
    }

    return TRUE;
}

/* ── Where a CLI keeps its login ─────────────────────────────────── */

GStrv
clawt_agent_confine_default_login_paths(const gchar *provider)
{
    g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
    const gchar *home = g_get_home_dir();
    const gchar *cli;

    /*
     * Normalised the way libreclaw does, because that decides which CLI
     * runs: "claude" and "claude-code" are one login, and an unknown name
     * runs Claude Code.
     */
    cli = lc_provider_type_normalize(provider, "agent");

    if (g_strcmp0(cli, "claude-code") == 0 ||
        g_strcmp0(cli, "claude-tmux") == 0) {
        /*
         * Two places: the directory, and a JSON file beside it that holds
         * the account state and is rewritten on every token refresh.
         */
        g_ptr_array_add(out, g_build_filename(home, ".claude", NULL));
        g_ptr_array_add(out, g_build_filename(home, ".claude.json", NULL));
    } else if (g_strcmp0(cli, "codex-cli") == 0) {
        g_ptr_array_add(out, g_build_filename(home, ".codex", NULL));
    } else if (g_strcmp0(cli, "grok-build") == 0) {
        g_ptr_array_add(out, g_build_filename(home, ".grok", NULL));
    } else if (g_strcmp0(cli, "opencode") == 0) {
        g_ptr_array_add(out, g_build_filename(g_get_user_config_dir(),
                                              "opencode", NULL));
        g_ptr_array_add(out, g_build_filename(g_get_user_data_dir(),
                                              "opencode", NULL));
        g_ptr_array_add(out, g_build_filename(g_get_user_state_dir(),
                                              "opencode", NULL));
    } else if (g_strcmp0(cli, "cursor") == 0) {
        g_ptr_array_add(out, g_build_filename(home, ".cursor", NULL));
        g_ptr_array_add(out, g_build_filename(g_get_user_config_dir(),
                                              "cursor", NULL));
    } else if (g_strcmp0(cli, "antigravity") == 0) {
        g_ptr_array_add(out, g_build_filename(home, ".gemini", NULL));
    }

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

GStrv
clawt_agent_confine_login_paths(ClawtAgentConfig *config)
{
    ClawtConfig *fleet;
    const gchar *account_id;
    g_autoptr(ClawtAccountSpec) account = NULL;

    g_return_val_if_fail(config != NULL, NULL);

    fleet = clawt_agent_config_get_config(config);
    account_id = clawt_agent_config_get_string(config, "model.account");

    if (fleet != NULL && account_id != NULL && *account_id != '\0')
        account = clawt_config_get_account(fleet, account_id);

    if (account != NULL && account->config_dir != NULL) {
        gchar **one = g_new0(gchar *, 2);

        one[0] = g_strdup(account->config_dir);
        return one;
    }

    return clawt_agent_confine_default_login_paths(
        clawt_agent_config_get_string(config, "model.provider"));
}

gchar *
clawt_agent_confine_private_login_path(const gchar *state_dir,
                                       const gchar *login)
{
    g_autofree gchar *base = NULL;

    g_return_val_if_fail(state_dir != NULL, NULL);
    g_return_val_if_fail(login != NULL, NULL);

    /*
     * By the login's own name: `.claude`, `.claude.json`, an account's
     * directory.  Two logins of one agent never share a name.
     */
    base = g_path_get_basename(login);

    return g_build_filename(state_dir, "login", base, NULL);
}

/* ── Programs and what they need ─────────────────────────────────── */

/*
 * A path -- the operator's or the agent's own -- that would show
 * daemon.sock, the agent sockets or the link socket inside the box.  TRUE means the caller must not start
 * the box.  The mount is not dropped: a box that quietly lacks a mount
 * the config named is the same class of lie as one that quietly lacks
 * its confinement.
 */
static gboolean
refuse_socket_exposure(ClawtAgentConfig *config,
                       const gchar      *path,
                       GError          **error)
{
    ClawtConfig *fleet = clawt_agent_config_get_config(config);
    g_autoptr(GError) why = NULL;

    if (path == NULL || path[0] == '\0')
        return FALSE;

    if (!clawt_mount_exposes_sockets(path, fleet, &why))
        return FALSE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                "refusing to start the box: %s", why->message);
    return TRUE;
}

/*
 * The bind itself, with no question asked about what the path shows.
 *
 * Only two callers: grant(), once it has asked, and grant_daemon_path()
 * for the state directory and the socket files the daemon hands this
 * agent on purpose.  Nothing else may call it -- a bind that skips the socket
 * check is how a path written by the agent (.mcp.json, VENTURE #90)
 * put daemon.sock in its own box.
 *
 * Binds a path when it exists and the sandbox does not already reach it
 * *in the same mode*.  A program inside the workspace is not bound a
 * second time read-only over the writable bind -- which would make the
 * agent's own files unwritable for no reason anybody could see from the
 * configuration.
 *
 * But "already reachable" is not "already bound as asked" (VENTURE #753).
 * The exchange root is read-only with `shared/` and the agent's own
 * directory writable inside it; asked only whether they were reachable,
 * both were skipped, so every bwrap agent got them read-only while
 * clawt_computer_describe_mounts() said read-write.  And a read-only
 * mount under the workspace was skipped as covered, and stayed writable.
 * A bind whose mode differs from the grant that covers it is added, and
 * the sandbox writes binds out general to specific, so it stands.
 *
 * Only when the difference was asked for, though: @narrow.  A mount is
 * declared in a mode, and a read-only mount under the writable workspace
 * means the agent must not write there.  Every other read-only grant --
 * a program, its package, an .mcp.json target, a connector's directory
 * -- means "must be able to read", which a writable bind already
 * answers.  Treated as narrowing, an .mcp.json argument naming the
 * workspace put a read-only bind over the whole workspace and libreclaw
 * could not write its session store (VENTURE #859).
 */
static void
bind_path(ClawtSandbox *sandbox, const gchar *path, gboolean writable,
          gboolean narrow)
{
    g_autofree gchar *real = NULL;
    gboolean covered_writable = FALSE;

    if (path == NULL || *path == '\0' || !g_file_test(path, G_FILE_TEST_EXISTS))
        return;

    if (clawt_sandbox_path_grant(sandbox, path, &covered_writable) &&
        (covered_writable == writable || (covered_writable && !narrow)))
        return;

    /*
     * /usr and /etc are in every box already, read-only; binding a
     * program from there again says nothing and makes the argv harder to
     * read.  Asked of the resolved path, since /bin/sh is /usr/bin/bash.
     */
    real = clawt_canonicalize_missing(path);
    if (!writable && real != NULL &&
        (clawt_path_is_within(real, "/usr") ||
         clawt_path_is_within(real, "/etc")))
        return;

    clawt_sandbox_add_mount_path(sandbox, path, writable);
}

/*
 * The one choke point every bind of the box goes through (VENTURE #90).
 *
 * Asks clawt_mount_exposes_sockets() of @path first, before whether it
 * exists and before whether the sandbox already reaches it:
 *
 *  - before existence, because a path that is missing today is bound the
 *    day it appears -- an agent socket that a later start creates;
 *  - before the sandbox's own predicate, because that predicate answers
 *    for the canonical path, and a symlink in the workspace naming the
 *    socket directory is "outside" by it and would be bound by its own
 *    spelling, which bwrap follows.
 *
 * The check canonicalises (realpath plus the missing tail), so a symlink
 * is judged by what it points at.  FALSE, with CLAWT_ERROR_CONFINEMENT
 * set, means the box must not be built; nothing is dropped quietly.
 */
static gboolean
grant_mode(ClawtSandbox     *sandbox,
           ClawtAgentConfig *config,
           const gchar      *path,
           gboolean          writable,
           gboolean          narrow,
           GError          **error)
{
    if (path == NULL || *path == '\0')
        return TRUE;

    if (refuse_socket_exposure(config, path, error))
        return FALSE;

    bind_path(sandbox, path, writable, narrow);
    return TRUE;
}

/* A path the agent must reach: never narrows a writable bind above it. */
static gboolean
grant(ClawtSandbox     *sandbox,
      ClawtAgentConfig *config,
      const gchar      *path,
      gboolean          writable,
      GError          **error)
{
    return grant_mode(sandbox, config, path, writable, FALSE, error);
}

/*
 * A path the daemon itself computed for this agent, bound without the
 * socket question.  Exactly two kinds, both parameters of
 * clawt_agent_confine_build() filled in by the daemon's start code and
 * never read from the workspace or anything else the agent writes:
 *
 *  - @sockets: its link socket and its own agent socket, each the file
 *    and never the directory.  These are what grant() refuses, so they
 *    cannot go through it.
 *  - @state_dir: <daemon.state_dir>/agents/<id>
 *    (clawt_config_agent_state_dir()).  That is inside the link socket's
 *    directory, never an ancestor of it, so the question has one answer
 *    for it; asking would only refuse the callers that hand the daemon's
 *    own state directory in its place.
 *
 * Anything else goes through grant().  A new caller of this is a new
 * hole unless its path is the daemon's own choice in the same way.
 */
static void
grant_daemon_path(ClawtSandbox *sandbox, const gchar *path, gboolean writable)
{
    bind_path(sandbox, path, writable, FALSE);
}

/*
 * The directory a program's package lives in, when it has one.
 *
 * An npm-installed CLI is a script in node_modules/<pkg>/bin that
 * requires the rest of <pkg>: binding only the script gives a box in which
 * the CLI exists and dies on its first require().  Read off the path --
 * the component after the last node_modules, two for an @scope -- rather
 * than by walking up looking for package.json, which would find one in a
 * home directory and bind all of it.  NULL for anything else, which is
 * the common case of a single native binary.
 */
static gchar *
package_root(const gchar *real)
{
    const gchar *marker = "/node_modules/";
    const gchar *found = NULL;
    const gchar *p = real;
    const gchar *name;
    const gchar *end;

    while ((p = strstr(p, marker)) != NULL) {
        found = p;
        p += strlen(marker);
    }

    if (found == NULL)
        return NULL;

    name = found + strlen(marker);
    end = strchr(name, '/');

    if (end != NULL && name[0] == '@')
        end = strchr(end + 1, '/');

    if (end == NULL)
        return NULL;

    return g_strndup(real, (gsize)(end - real));
}

/*
 * The interpreter a script names on its #! line, resolved, or NULL.
 *
 * `#!/usr/bin/env node` is how every npm CLI starts, and env finds node on
 * PATH -- which, for a node from nvm or Homebrew, is a directory under
 * $HOME the box would otherwise not contain.
 */
static gchar *
script_interpreter(const gchar *path)
{
    gchar head[256];
    gsize length;
    FILE *file;
    g_auto(GStrv) words = NULL;
    gchar *newline;
    const gchar *program;

    /*
     * Only the first line, read as bytes.  The thing being looked at is
     * as often a 200 MB native CLI as a script, and reading the whole of
     * it on every agent start to learn it has no #! is a cost with
     * nothing to show for it.
     */
    file = fopen(path, "rb");
    if (file == NULL)
        return NULL;

    length = fread(head, 1, sizeof(head) - 1, file);
    fclose(file);
    head[length] = '\0';

    if (length < 3 || head[0] != '#' || head[1] != '!')
        return NULL;

    newline = strchr(head, '\n');
    if (newline != NULL)
        *newline = '\0';

    words = g_strsplit_set(head + 2, " \t", -1);
    if (words == NULL || words[0] == NULL)
        return NULL;

    program = g_strstrip(words[0]);

    if (g_str_has_suffix(program, "/env")) {
        guint i;

        for (i = 1; words[i] != NULL; i++) {
            if (*words[i] == '\0' || words[i][0] == '-')
                continue;

            return g_find_program_in_path(words[i]);
        }

        return NULL;
    }

    return g_strdup(program);
}

/*
 * Makes a program runnable inside the box: the name it is called by, the
 * file that name resolves to, its package if it is one, and its
 * interpreter if it is a script.  System paths are already there and add
 * nothing.
 *
 * Every one of those goes through grant(), so each is asked whether it
 * shows a socket: the name as found, its resolved file, the package root
 * and, through the recursion, the interpreter and whatever that resolves
 * to.  FALSE with @error set stops at the first refusal.
 */
static gboolean
grant_program(ClawtSandbox     *sandbox,
              ClawtAgentConfig *config,
              const gchar      *program,
              guint             depth,
              GError          **error)
{
    g_autofree gchar *found = NULL;
    g_autofree gchar *real = NULL;
    g_autofree gchar *package = NULL;
    g_autofree gchar *interpreter = NULL;

    if (program == NULL || *program == '\0' || depth > 2)
        return TRUE;

    /*
     * The command as written, when it is a path.  A relative name is
     * only ever looked up on PATH, and what that finds is asked below.
     */
    if (strchr(program, '/') != NULL &&
        refuse_socket_exposure(config, program, error))
        return FALSE;

    found = g_path_is_absolute(program) ? g_strdup(program)
                                        : g_find_program_in_path(program);

    if (found == NULL)
        return TRUE;

    real = clawt_canonicalize_missing(found);

    /*
     * The name as the CLI will be called by, so PATH lookups inside the
     * box find it -- bwrap follows a symlinked source, so this puts the
     * real file at the link's own spelling -- and the real file at its own
     * path, so a program that finds its siblings through /proc/self/exe
     * finds them.
     */
    if (!grant(sandbox, config, found, FALSE, error) ||
        !grant(sandbox, config, real, FALSE, error))
        return FALSE;

    /*
     * A bind is of the canonical path, so a CLI installed as a symlink
     * on PATH -- ~/.local/bin/claude into a versions directory -- had
     * its target in the box and its name missing: libreclaw found it
     * outside and the exec inside said "No such file or directory".
     * Only a link: no bind, and both ends were asked above.
     */
    clawt_sandbox_add_symlink(sandbox, found);

    if (real != NULL) {
        package = package_root(real);

        if (!grant(sandbox, config, package, FALSE, error))
            return FALSE;
    }

    interpreter = script_interpreter(real != NULL ? real : found);
    if (interpreter != NULL &&
        !grant_program(sandbox, config, interpreter, depth + 1, error))
        return FALSE;

    return TRUE;
}

/*
 * Whether @path is, canonically, one of the sockets the daemon hands this
 * agent (@sockets of clawt_agent_confine_build()).
 *
 * The daemon's own servers in .mcp.json -- clawtilla, a connector relay,
 * the desktop tools -- carry `--socket <the agent's own socket>`, which
 * is a path the socket check refuses by design.  That one path, exactly,
 * is no exposure: the box binds it anyway, writable, below.  Compared
 * canonically, so a link to it is the same answer; anything else under
 * agent-sockets/ -- another agent's socket -- or daemon.sock is not in
 * the list and is still refused.
 */
static gboolean
is_own_socket(const gchar *path, const gchar * const *sockets)
{
    g_autofree gchar *canon = NULL;
    guint i;

    if (path == NULL || sockets == NULL)
        return FALSE;

    canon = clawt_canonicalize_missing(path);

    for (i = 0; canon != NULL && sockets[i] != NULL; i++) {
        g_autofree gchar *own = clawt_canonicalize_missing(sockets[i]);

        if (g_strcmp0(canon, own) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Every program and file the workspace's .mcp.json hands the CLI.
 *
 * The CLI starts these itself, inside the box, so a server whose command
 * lives in a build tree -- clawtilla-mcp-server, beside the daemon -- is
 * missing there unless it is bound.  Arguments that are existing absolute
 * paths are bound too, read-only: a token file, a config file.  Anything
 * the sandbox already reaches is left alone.
 *
 * The workspace is the agent's own and writable, and the workspace writer
 * keeps every server not named clawtilla* as the agent left it, so what
 * is read here is the agent's word.  A command or argument that names the
 * socket directory, a socket, or a link to either refuses the whole box
 * (VENTURE #90): the server is not dropped, and the agent is not started
 * without its confinement.  The one exception is an argument that is
 * exactly a socket in @sockets, the daemon's own grant to this agent,
 * which every server the daemon writes names (is_own_socket()).
 */
static gboolean
grant_mcp_targets(ClawtSandbox        *sandbox,
                  ClawtAgentConfig    *config,
                  const gchar         *workspace,
                  const gchar * const *sockets,
                  GError             **error)
{
    g_autofree gchar *path = g_build_filename(workspace, ".mcp.json", NULL);
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonNode *root;
    JsonObject *servers;
    g_autoptr(GList) members = NULL;
    GList *l;

    if (!json_parser_load_from_file(parser, path, NULL))
        return TRUE;

    root = json_parser_get_root(parser);

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root) ||
        json_node_get_object(root) == NULL)
        return TRUE;

    if (!json_object_has_member(json_node_get_object(root), "mcpServers"))
        return TRUE;

    if (!JSON_NODE_HOLDS_OBJECT(json_object_get_member(
            json_node_get_object(root), "mcpServers")))
        return TRUE;

    servers = json_object_get_object_member(json_node_get_object(root),
                                            "mcpServers");

    if (servers == NULL)
        return TRUE;

    members = json_object_get_members(servers);

    for (l = members; l != NULL; l = l->next) {
        const gchar *name = l->data;
        JsonNode *node = json_object_get_member(servers, name);
        JsonObject *server;

        if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
            continue;

        server = json_node_get_object(node);

        if (server == NULL)
            continue;

        if (json_object_has_member(server, "command") &&
            JSON_NODE_HOLDS_VALUE(json_object_get_member(server, "command")) &&
            !grant_program(sandbox, config,
                           json_object_get_string_member(server, "command"),
                           0, error)) {
            g_prefix_error(error, ".mcp.json server '%s', command: ", name);
            return FALSE;
        }

        if (json_object_has_member(server, "args") &&
            JSON_NODE_HOLDS_ARRAY(json_object_get_member(server, "args"))) {
            JsonArray *args = json_object_get_array_member(server, "args");
            guint i;

            for (i = 0; args != NULL && i < json_array_get_length(args);
                 i++) {
                JsonNode *arg = json_array_get_element(args, i);
                const gchar *text;

                if (arg == NULL || !JSON_NODE_HOLDS_VALUE(arg) ||
                    json_node_get_value_type(arg) != G_TYPE_STRING)
                    continue;

                text = json_node_get_string(arg);

                if (text == NULL || !g_path_is_absolute(text))
                    continue;

                /* The agent's own socket: bound by the sockets loop. */
                if (is_own_socket(text, sockets))
                    continue;

                /*
                 * grant() canonicalises before it asks, so a link in the
                 * workspace is judged by the directory it names.
                 */
                if (!grant(sandbox, config, text, FALSE, error)) {
                    g_prefix_error(error, ".mcp.json server '%s', "
                                   "argument %u: ", name, i);
                    return FALSE;
                }
            }
        }
    }

    return TRUE;
}

/* ── A connector's credential ────────────────────────────────────── */

GStrv
clawt_agent_confine_connector_paths(ClawtAgentConfig *config)
{
    ClawtConfig *fleet;
    g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) bindings = NULL;
    g_autofree gchar *secrets_dir = NULL;
    guint i;

    g_return_val_if_fail(config != NULL, NULL);

    fleet = clawt_agent_config_get_config(config);

    if (fleet != NULL) {
        secrets_dir = clawt_config_get_path_value(fleet, "secrets.dir");
        bindings = clawt_integration_resolve_for_agent(fleet, config);
    }

    /*
     * Exactly the connectors the agent's .mcp.json names, because that is
     * what decides which relays its CLI starts: the same resolution the
     * workspace writer walks, never the secrets directory as a whole and
     * never a connector scoped to somebody else.
     */
    for (i = 0; secrets_dir != NULL && bindings != NULL && i < bindings->len;
         i++) {
        ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);
        const gchar *name = clawt_integration_binding_get_name(binding);
        const gchar *configured;
        g_autofree gchar *dir = NULL;

        if (g_strcmp0(clawt_integration_binding_get_info(binding)->id,
                      "connector") != 0 || name == NULL)
            continue;

        /*
         * The connector's own directory, whether or not anything is in
         * it yet: a directory bind sees what the daemon renames into it
         * later -- a renewal, or the first connect after the agent
         * started -- where a file bind is frozen at the box's start.
         */
        dir = clawt_connector_token_dir(secrets_dir, name);
        g_ptr_array_add(out, g_strdup(dir));

        /*
         * A token_file somebody chose outside it -- a key written by
         * hand, a broker's key -- is the file itself, which a change
         * reaches at the agent's next start.  Only a file: a directory
         * named here would hand over whatever else is in it.
         */
        configured = clawt_integration_binding_get_string(binding,
                                                          "token_file");

        if (configured != NULL && *configured != '\0' &&
            !clawt_path_is_within(configured, dir) &&
            !g_file_test(configured, G_FILE_TEST_IS_DIR))
            g_ptr_array_add(out, g_strdup(configured));
    }

    /*
     * And the catalogue overlay, when the agent holds any connector: the
     * relay looks its provider up there, and a provider defined only in
     * a file of the person's own was "a provider clawtilla does not
     * know" inside a box whose home is empty.  Catalogue entries are
     * descriptions, not secrets.
     */
    if (out->len > 0) {
        g_autofree gchar *overlay =
            clawt_config_get_path_value(fleet, "connectors.dir");

        if (overlay != NULL && *overlay != '\0')
            g_ptr_array_add(out, g_steal_pointer(&overlay));
    }

    g_ptr_array_add(out, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

gboolean
clawt_agent_confine_prepare_connector_secrets(ClawtAgentConfig  *config,
                                              GError           **error)
{
    ClawtConfig *fleet;
    g_autofree gchar *secrets_dir = NULL;
    g_autofree gchar *root = NULL;
    g_auto(GStrv) paths = NULL;
    guint i;

    g_return_val_if_fail(config != NULL, FALSE);

    fleet = clawt_agent_config_get_config(config);

    if (fleet == NULL)
        return TRUE;

    secrets_dir = clawt_config_get_path_value(fleet, "secrets.dir");

    if (secrets_dir == NULL)
        return TRUE;

    root = g_build_filename(secrets_dir, "connectors", NULL);
    paths = clawt_agent_confine_connector_paths(config);

    /*
     * Made now, empty and 0700, for the same reason the list names them
     * whether or not they exist: bwrap will not bind a missing source,
     * and a directory that appears after the box was built is not in
     * it.  Only the directories under connectors/; a file somebody named
     * is theirs to create.
     */
    for (i = 0; paths != NULL && paths[i] != NULL; i++) {
        if (!clawt_path_is_within(paths[i], root))
            continue;

        if (!clawt_ensure_dir(secrets_dir, 0700, error) ||
            !clawt_ensure_dir(root, 0700, error) ||
            !clawt_ensure_dir(paths[i], 0700, error))
            return FALSE;
    }

    return TRUE;
}

/* ── The box ─────────────────────────────────────────────────────── */

/*
 * A path as the host has it: "~", $HOME and the $XDG_* variables
 * expanded the way a mount's source is (clawt_expand_path(), which is
 * what clawt_mount_resolved_source() mounts), then symlinks resolved
 * where it exists.  Expanding only a leading "~" let `source: $HOME`
 * pass the login check as a literal relative path and be copied into a
 * rehearsal (security review of #148, round 3).
 */
static gchar *
confine_canonical(const gchar *path)
{
    g_autofree gchar *expanded = NULL;
    char *real;

    if (path == NULL)
        return NULL;

    expanded = clawt_expand_path(path);
    if (expanded == NULL)
        return NULL;

    real = realpath(expanded, NULL);
    if (real != NULL) {
        gchar *out = g_strdup(real);

        free(real);
        return out;
    }

    return clawt_normalize_path_lexically(expanded);
}

gboolean
clawt_agent_confine_mount_covers_login(ClawtAgentConfig *config,
                                       const gchar      *source)
{
    g_return_val_if_fail(config != NULL, FALSE);

    return clawt_agent_config_get_rehearsal_id(config) != NULL &&
           clawt_agent_confine_path_holds_login(config, source);
}

gboolean
clawt_agent_confine_path_holds_login(ClawtAgentConfig *config,
                                     const gchar      *source)
{
    g_auto(GStrv) logins = NULL;
    g_autofree gchar *mine = NULL;
    guint i;

    g_return_val_if_fail(config != NULL, FALSE);

    if (source == NULL)
        return FALSE;

    mine = confine_canonical(source);
    logins = clawt_agent_confine_login_paths(config);

    for (i = 0; mine != NULL && logins != NULL && logins[i] != NULL; i++) {
        g_autofree gchar *login = confine_canonical(logins[i]);

        if (login == NULL)
            continue;

        /* Above it (the home directory) or inside it (its history). */
        if (clawt_path_is_within(login, mine) ||
            clawt_path_is_within(mine, login))
            return TRUE;
    }

    return FALSE;
}

ClawtSandbox *
clawt_agent_confine_build(ClawtAgentConfig     *config,
                          const gchar          *state_dir,
                          GPtrArray            *mounts,
                          const gchar * const  *sockets,
                          const gchar          *libreclaw,
                          GError              **error)
{
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GPtrArray) own_mounts = NULL;
    g_autofree gchar *workspace = NULL;
    g_auto(GStrv) extra = NULL;
    guint i;

    g_return_val_if_fail(config != NULL, NULL);

    workspace = clawt_agent_config_get_workspace(config);

    if (workspace == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT,
                            "runtime.confine: bwrap needs a workspace to "
                            "put the agent in, and this one has none");
        return NULL;
    }

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, workspace);

    /*
     * The network, from runtime.network, decided here with the binds so
     * the box and the setting cannot disagree.  Open shares the
     * machine's; gated and none get a namespace of their own with only
     * loopback in it, and the process runtime adds the relay that makes
     * the egress gate and the broker reachable from there.
     */
    clawt_sandbox_set_allow_network(
        sandbox, clawt_agent_config_get_enum(config, "runtime.network") ==
                 CLAWT_RUNTIME_NETWORK_OPEN);
    clawt_sandbox_set_private_home(sandbox, g_get_home_dir());
    clawt_sandbox_set_agent_confined(sandbox, TRUE);

    /*
     * The state directory: the rendered config.yaml libreclaw is started
     * with, the session store, the usage database, the link token and the
     * credential files it reads.  Usually the workspace itself, in which
     * case it is already in.
     */
    grant_daemon_path(sandbox, state_dir, TRUE);

    /*
     * The mounts the agent is told about, at their host spelling --
     * because its own tools run here and read the host path, which is
     * what clawt_computer_describe_mounts() tells it.  In the mode they
     * were declared in: a mount bound wider than it was written is the
     * direction that costs something.
     */
    if (mounts == NULL) {
        own_mounts = clawt_agent_config_get_mounts(config);
        mounts = own_mounts;
    }

    for (i = 0; mounts != NULL && i < mounts->len; i++) {
        ClawtMount *mount = g_ptr_array_index(mounts, i);
        ClawtMountType type = clawt_mount_get_mount_type(mount);

        /*
         * A volume name and a tmpfs have no host path.  Anything else
         * is bound as given, which is how a mount of the runtime
         * directory undoes the per-agent socket isolation.
         */
        if (type == CLAWT_MOUNT_VOLUME || type == CLAWT_MOUNT_TMPFS)
            continue;

        /*
         * A copy's mount over the CLI's login (fix-check of #148): the
         * home directory, or anything holding or held by a login path.
         * Mounts are bound after the private login, so one of these put
         * the live login, history and credential back in front of the
         * copy -- read-only, but a read of the live credential is the
         * thing the private login is for.  Left out, and said once.
         */
        if (clawt_agent_confine_mount_covers_login(config,
                clawt_mount_get_source(mount))) {
            g_message("rehearsal copy %s: the mount of %s is left out, "
                      "because it holds the CLI's login",
                      clawt_agent_config_get_id(config),
                      clawt_mount_get_source(mount));
            continue;
        }

        /* Declared in a mode, so a read-only one narrows (VENTURE #753). */
        if (!grant_mode(sandbox, config, clawt_mount_get_source(mount),
                        clawt_mount_get_mode(mount) == CLAWT_MOUNT_MODE_RW,
                        TRUE, error))
            return NULL;
    }

    /*
     * The CLI's login, writable: an OAuth token is refreshed in place, and
     * a CLI that cannot write it back signs out an hour into its first
     * session.  An `accounts:` entry names its directory; otherwise the
     * CLI's own default.
     *
     * A rehearsal's copy never gets the live login (security review of
     * VENTURE #148): writable, it could plant a hook, an MCP server or a
     * skill that every live agent and the operator's own sessions load.
     * It gets its own copy, seeded by the daemon under its state
     * directory, bound where the CLI looks.  One that is not there is
     * not replaced by the live login: the copy starts signed out.
     */
    {
        g_auto(GStrv) logins = clawt_agent_confine_login_paths(config);
        gboolean copy = clawt_agent_config_get_rehearsal_id(config) != NULL;

        for (i = 0; logins != NULL && logins[i] != NULL; i++) {
            g_autofree gchar *mine = NULL;

            if (!copy) {
                if (!grant(sandbox, config, logins[i], TRUE, error))
                    return NULL;
                continue;
            }

            mine = (state_dir != NULL)
                ? clawt_agent_confine_private_login_path(state_dir, logins[i])
                : NULL;

            if (mine != NULL && g_file_test(mine, G_FILE_TEST_EXISTS))
                clawt_sandbox_add_bind(sandbox, mine, logins[i], TRUE);
        }
    }

    /*
     * The AI CLI itself, found the way ai-glib will find it inside: by
     * asking the client class, which knows its binary's name and the
     * variable that overrides it.
     */
    {
        const gchar *provider =
            clawt_agent_config_get_string(config, "model.provider");
        const gchar *cli = lc_provider_type_normalize(provider, "agent");
        /*
         * No probe for a provider libreclaw refuses: building one for
         * NULL would grant Claude Code's program to an agent that runs
         * nothing.
         */
        g_autoptr(AiCliClient) probe = (provider == NULL || cli != NULL)
            ? lc_client_factory_new(cli, NULL, NULL, NULL, FALSE) : NULL;

        if (probe != NULL) {
            g_autofree gchar *executable =
                ai_cli_client_resolve_executable(probe, NULL);

            if (!grant_program(sandbox, config, executable, 0, error))
                return NULL;
        }

        /*
         * claude-tmux drives the CLI through tmux, which has to be in the
         * box too; it is nearly always in /usr and costs nothing then.
         */
        if (g_strcmp0(cli, "claude-tmux") == 0 &&
            !grant_program(sandbox, config, "tmux", 0, error))
            return NULL;
    }

    if (!grant_program(sandbox, config, libreclaw, 0, error) ||
        !grant_mcp_targets(sandbox, config, workspace, sockets, error))
        return NULL;

    /*
     * Each granted connector's credential, read-only, one by one.  The
     * relay its CLI starts runs in here and reads the credential itself;
     * the rest of secrets.dir -- other agents' connectors, the OAuth
     * registrations under connector-auth/, every other secret -- stays
     * outside, under the empty home.  Granted through the one sandbox,
     * so the predicate (clawt_sandbox_path_is_allowed()) and the argv
     * say the same thing about each path.
     */
    /*
     * The integration broker's key arrives here too, and only through
     * here: the gateway connector the config loader makes for this agent
     * (clawt_broker_connector_nodes()) is a connector scoped to it, whose
     * token_file is <state_dir>/broker/keys/<target>.json -- bound as
     * that one file, nothing else of <state_dir>/broker, which is the
     * isolation Jentic One's documentation asks for.  One list, so the
     * broker's key and every other connector's cannot be bound by rules
     * that drift apart.
     */
    {
        g_auto(GStrv) secrets = clawt_agent_confine_connector_paths(config);

        for (i = 0; secrets != NULL && secrets[i] != NULL; i++) {
            if (!grant(sandbox, config, secrets[i], FALSE, error))
                return NULL;
        }
    }

    /*
     * The daemon's sockets, writable because connect() on a unix socket is
     * a write.  Each socket rather than the directory holding it: that
     * directory holds every agent's link and the operator's IPC socket.
     * With the state directory, the only binds that skip the socket
     * check: these are the sockets it guards, and they come from the
     * daemon, never the workspace.
     */
    for (i = 0; sockets != NULL && sockets[i] != NULL; i++)
        grant_daemon_path(sandbox, sockets[i], TRUE);

    /*
     * A display computer's screen is not granted here (0.51.4): its X
     * socket's number is only known once the display starts, and the
     * directories that hold it are not the agent's to have -- the X
     * socket directory holds the operator's own X server, gowl's runtime
     * directory its control sockets.  The process runtime binds the one
     * socket at each start (clawt_process_runtime_set_display_binds()).
     */

    /* What the operator named, read-only. */
    extra = clawt_agent_config_get_string_list(config,
                                               "runtime.confine_paths");

    for (i = 0; extra != NULL && extra[i] != NULL; i++) {
        g_autofree gchar *expanded = clawt_expand_path(extra[i]);

        /*
         * The same hole as a mount: these are bound read-only into the
         * box.  Refused even when the path does not exist yet, because
         * grant() would skip it today and bind it the day it appears.
         */
        if (refuse_socket_exposure(config, extra[i], error))
            return NULL;

        if (!g_file_test(expanded, G_FILE_TEST_EXISTS)) {
            g_warning("agent %s: runtime.confine_paths names %s, which "
                      "does not exist; it is left out of the sandbox",
                      clawt_agent_config_get_id(config), expanded);
            continue;
        }

        if (!grant(sandbox, config, expanded, FALSE, error))
            return NULL;
    }

    /*
     * On a host computer the operator has already said what is
     * off-limits, and the agent is told so; those are denied in this box
     * as well, so the sentence is true of its own tools too.
     */
    if (clawt_agent_config_get_enum(config, "computer.type") ==
            CLAWT_COMPUTER_HOST ||
        clawt_agent_config_get_enum(config, "computer.type") ==
            CLAWT_COMPUTER_DISPLAY) {
        g_auto(GStrv) deny = clawt_agent_config_get_string_list(
            config, "computer.host.deny_paths");

        for (i = 0; deny != NULL && deny[i] != NULL; i++) {
            g_autofree gchar *expanded = clawt_expand_path(deny[i]);

            clawt_sandbox_add_deny_path(sandbox, expanded);
        }
    }

    return g_steal_pointer(&sandbox);
}

/* ── What the clients say ────────────────────────────────────────── */

const gchar *
clawt_agent_confine_label(void)
{
    return "Sandbox its own tools (bubblewrap)";
}

const gchar *
clawt_agent_confine_explanation(void)
{
    return "Runs the agent's CLI -- its own Bash, Read and Write, and its "
           "MCP servers -- inside bubblewrap, which can reach only its "
           "workspace, its mounts and its login. Takes effect at its next "
           "start. Without bubblewrap installed the agent is disabled "
           "(shadow), never run unconfined.";
}

const gchar *
clawt_agent_confine_tools_label(void)
{
    return "Confine the agent's own tools to this computer";
}

const gchar *
clawt_agent_confine_tools_explanation(void)
{
    return "The agent's built-in shell and file tools are turned off; it "
           "works only through its computer. For claude-code, claude-tmux, "
           "grok-build and opencode, on a container, VM or host computer. "
           "Takes effect at the agent's next reset.";
}

const gchar *
clawt_agent_confine_tools_reset_note(void)
{
    return "Its CLI's tools and its prompt change, so this takes effect when "
           "the agent is reset. Reset it now?";
}

const gchar *
clawt_agent_confine_tools_badge(void)
{
    return "confined";
}

const gchar *
clawt_agent_confine_notice(const gchar *mode,
                           const gchar *runtime_type,
                           gboolean     available)
{
    if (g_strcmp0(mode, "bwrap") != 0)
        return NULL;

    if (g_strcmp0(runtime_type, "embedded") == 0)
        return "An embedded agent runs inside the daemon and cannot be "
               "sandboxed, so it is disabled (shadow) until its runtime is "
               "process or this is turned off.";

    if (!available)
        return "bubblewrap is not installed where the daemon runs, so "
               "this agent is disabled (shadow) until it is. Install "
               "bubblewrap (Fedora: bubblewrap) or turn this off.";

    return NULL;
}
