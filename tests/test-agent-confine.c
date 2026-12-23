/*
 * test-agent-confine.c - An agent's own CLI in a sandbox
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * `runtime.confine: bwrap` read as data: the bwrap argv and the
 * environment clawt_process_runtime_prepare() would spawn, the refusals
 * at load, and the binds the builder grants.  Hermetic -- no bubblewrap
 * is run and none needs to be installed.  Whether bwrap is "installed" is
 * decided by PATH, which each test points at a directory holding a stub
 * called bwrap or at an empty one, so the answer does not depend on the
 * machine.  The one test that runs a real box is behind
 * CLAWT_TEST_INTEGRATION=1.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>

#include "clawt-test-util.h"

typedef struct {
    gchar *base;        /* canonical, so emitted paths compare equal */
    gchar *workspace;
    gchar *state;
    gchar *bin;         /* holds a stub bwrap and a stub interpreter */
    gchar *empty;       /* a PATH with nothing on it */
    gchar *tools;       /* outside every bind */
    gchar *saved_path;
} Fixture;

static void
write_executable(const gchar *path, const gchar *text)
{
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
    g_assert_cmpint(g_chmod(path, 0755), ==, 0);
}

static void
fixture_setup(Fixture *fixture)
{
    g_autofree gchar *made = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autofree gchar *stub = NULL;

    fixture->base = clawt_canonicalize_missing(made);
    fixture->workspace = g_build_filename(fixture->base, "workspace", NULL);
    fixture->state = g_build_filename(fixture->base, "state", NULL);
    fixture->bin = g_build_filename(fixture->base, "bin", NULL);
    fixture->empty = g_build_filename(fixture->base, "empty", NULL);
    fixture->tools = g_build_filename(fixture->base, "tools", NULL);

    g_assert_cmpint(g_mkdir_with_parents(fixture->workspace, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(fixture->state, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(fixture->bin, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(fixture->empty, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(fixture->tools, 0700), ==, 0);

    stub = g_build_filename(fixture->bin, "bwrap", NULL);
    write_executable(stub, "#!/bin/sh\nexit 0\n");

    fixture->saved_path = g_strdup(g_getenv("PATH"));
}

/* bubblewrap "installed": the stub is the only bwrap on PATH. */
static void
with_bwrap(Fixture *fixture)
{
    g_setenv("PATH", fixture->bin, TRUE);
}

static void
without_bwrap(Fixture *fixture)
{
    g_setenv("PATH", fixture->empty, TRUE);
}

static void
fixture_teardown(Fixture *fixture)
{
    if (fixture->saved_path != NULL)
        g_setenv("PATH", fixture->saved_path, TRUE);
    else
        g_unsetenv("PATH");

    clawt_test_remove_tree(fixture->base);

    g_clear_pointer(&fixture->base, g_free);
    g_clear_pointer(&fixture->workspace, g_free);
    g_clear_pointer(&fixture->state, g_free);
    g_clear_pointer(&fixture->bin, g_free);
    g_clear_pointer(&fixture->empty, g_free);
    g_clear_pointer(&fixture->tools, g_free);
    g_clear_pointer(&fixture->saved_path, g_free);
}

/*
 * A one-agent config.  @agent_extra continues the agent's block and
 * @top_extra goes before `agents:`.  The workspace and the state
 * directory are pinned to the fixture so nothing reaches the real fleet.
 */
static ClawtConfig *
load(Fixture *fixture, const gchar *top_extra, const gchar *agent_extra)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s\"\n"
        "%s"
        "agents:\n"
        "  - id: boxed\n"
        "    workspace: \"%s\"\n"
        "%s",
        fixture->state, top_extra != NULL ? top_extra : "",
        fixture->workspace, agent_extra != NULL ? agent_extra : "");
    ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

    g_assert_no_error(error);
    g_assert_nonnull(config);

    return config;
}

/* The index of "flag path" in @argv, or -1. */
static gint
find_pair(GStrv argv, const gchar *flag, const gchar *path)
{
    guint i;

    for (i = 0; argv[i] != NULL; i++) {
        if (g_strcmp0(argv[i], flag) == 0 && argv[i + 1] != NULL &&
            g_strcmp0(argv[i + 1], path) == 0)
            return (gint)i;
    }

    return -1;
}

static const gchar *
env_value(GStrv env, const gchar *name)
{
    gsize length = strlen(name);
    guint i;

    for (i = 0; env[i] != NULL; i++) {
        if (strncmp(env[i], name, length) == 0 && env[i][length] == '=')
            return env[i] + length + 1;
    }

    return NULL;
}

/* ── Asking for it ───────────────────────────────────────────────── */

/*
 * Off unless asked for, so an upgrade changes nothing about agents that
 * were already running -- and the fleet default turns it on for every
 * agent that says nothing, while one that says none keeps its answer.
 */
static void
test_off_by_default_and_fleet_default(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) plain = NULL;
    g_autoptr(ClawtConfig) fleet = NULL;
    g_autoptr(ClawtConfig) opted_out = NULL;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    plain = load(&fixture, NULL, NULL);
    g_assert_false(clawt_agent_confine_wanted(
        clawt_config_get_agent(plain, "boxed")));

    fleet = load(&fixture, "defaults:\n  confine: bwrap\n", NULL);
    g_assert_true(clawt_agent_confine_wanted(
        clawt_config_get_agent(fleet, "boxed")));
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(fleet, "boxed")));

    opted_out = load(&fixture, "defaults:\n  confine: bwrap\n",
                     "    runtime:\n      confine: none\n");
    g_assert_false(clawt_agent_confine_wanted(
        clawt_config_get_agent(opted_out, "boxed")));

    fixture_teardown(&fixture);
}

/*
 * An embedded agent is the daemon; there is nothing to wrap.  Refused at
 * load as a shadow naming both keys -- and naming defaults.confine when
 * that is where the bwrap came from, since the agent's own block then
 * says nothing that would explain it.
 */
static void
test_embedded_is_refused(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) own = NULL;
    g_autoptr(ClawtConfig) inherited = NULL;
    g_autoptr(ClawtConfig) exempt = NULL;
    ClawtAgentConfig *agent;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    own = load(&fixture, NULL,
               "    runtime:\n      type: embedded\n      confine: bwrap\n");
    agent = clawt_config_get_agent(own, "boxed");
    g_assert_true(clawt_agent_config_is_shadow(agent));
    g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                            "embedded"));
    g_assert_null(strstr(clawt_agent_config_get_shadow_reason(agent),
                         "defaults.confine"));

    inherited = load(&fixture, "defaults:\n  confine: bwrap\n",
                     "    runtime:\n      type: embedded\n");
    agent = clawt_config_get_agent(inherited, "boxed");
    g_assert_true(clawt_agent_config_is_shadow(agent));
    g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                            "defaults.confine"));

    /* The remedy the message names works. */
    exempt = load(&fixture, "defaults:\n  confine: bwrap\n",
                  "    runtime:\n      type: embedded\n      confine: none\n");
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(exempt, "boxed")));

    fixture_teardown(&fixture);
}

/*
 * No bubblewrap is a shadow with the reason, never an agent that starts
 * unconfined -- and the same config is fine once bwrap is there.
 */
static void
test_missing_bwrap_is_a_shadow(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    ClawtAgentConfig *agent;

    fixture_setup(&fixture);
    without_bwrap(&fixture);

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");
    agent = clawt_config_get_agent(config, "boxed");

    g_assert_false(clawt_agent_confine_available());
    g_assert_true(clawt_agent_config_is_shadow(agent));
    g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                            "bubblewrap"));
    g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                            "not run unconfined"));

    with_bwrap(&fixture);
    g_assert_true(clawt_agent_config_revalidate(agent));

    fixture_teardown(&fixture);
}

/* An enum value the type does not have is reported, not read as 0. */
static void
test_unknown_value_is_a_shadow(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    ClawtAgentConfig *agent;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    config = load(&fixture, NULL, "    runtime:\n      confine: firejail\n");
    agent = clawt_config_get_agent(config, "boxed");

    g_assert_true(clawt_agent_config_is_shadow(agent));
    g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                            "firejail"));

    fixture_teardown(&fixture);
}

/* ── What goes in the box ────────────────────────────────────────── */

/*
 * The builder grants each thing the agent needs, in the mode it needs
 * it, and the predicate agrees with every one of them -- they are the one
 * object, which is the point.
 */
static void
test_builder_grants(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) mounts =
        g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
    g_auto(GStrv) wrapped = NULL;
    g_autofree gchar *login = NULL;
    g_autofree gchar *shared = NULL;
    g_autofree gchar *reference = NULL;
    g_autofree gchar *link_socket = NULL;
    g_autofree gchar *ipc_socket = NULL;
    g_autofree gchar *server = NULL;
    g_autofree gchar *token = NULL;
    g_autofree gchar *interpreter = NULL;
    g_autofree gchar *extra = NULL;
    g_autofree gchar *mcp = NULL;
    g_autofree gchar *login_mine = NULL;
    g_autofree gchar *linked = NULL;
    g_autofree gchar *top = NULL;
    g_autofree gchar *agent_block = NULL;
    g_autofree gchar *secret = NULL;
    g_autofree gchar *outside = NULL;
    const gchar *sockets[3];
    const gchar *argv[] = { "libreclaw", NULL };
    ClawtMount *mount;
    gint home_at;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    login = g_build_filename(fixture.base, "claude-login", NULL);
    shared = g_build_filename(fixture.base, "shared", NULL);
    reference = g_build_filename(fixture.base, "reference", NULL);
    extra = g_build_filename(fixture.base, "extra", NULL);
    outside = g_build_filename(fixture.base, "not-granted", NULL);
    g_assert_cmpint(g_mkdir(login, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(shared, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(reference, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(extra, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(outside, 0700), ==, 0);

    /*
     * Stand-ins for the sockets: the builder asks only whether the path
     * is there, and `make test` opens no sockets.
     */
    link_socket = g_build_filename(fixture.base, "agents.sock", NULL);
    ipc_socket = g_build_filename(fixture.base, "daemon.sock", NULL);
    g_assert_true(g_file_set_contents(link_socket, "", 0, NULL));
    g_assert_true(g_file_set_contents(ipc_socket, "", 0, NULL));

    /*
     * An MCP server the operator configured, in a build tree, written the
     * way npm writes a CLI -- a script naming its interpreter through env
     * -- with a token file argument outside every other bind.
     */
    interpreter = g_build_filename(fixture.bin, "fakenode", NULL);
    write_executable(interpreter, "#!/bin/sh\nexit 0\n");
    server = g_build_filename(fixture.tools, "fake-mcp", NULL);
    write_executable(server, "#!/usr/bin/env fakenode\n");
    token = g_build_filename(fixture.tools, "token", NULL);
    g_assert_true(g_file_set_contents(token, "t", -1, NULL));

    /*
     * And a second server reached through a symlink on PATH, the way
     * ~/.local/bin/claude is: its target is bound, and its name has to
     * be recreated or nothing inside can call it by that name.
     */
    linked = g_build_filename(fixture.bin, "linked-mcp", NULL);
    g_assert_cmpint(symlink(server, linked), ==, 0);

    mcp = g_build_filename(fixture.workspace, ".mcp.json", NULL);
    g_assert_true(g_file_set_contents(
        mcp, "{\"mcpServers\":{\"other\":{\"command\":\"linked-mcp\"}}}", -1,
        NULL));

    secret = g_build_filename(fixture.workspace, "secret.key", NULL);
    g_assert_true(g_file_set_contents(secret, "k", -1, NULL));

    top = g_strdup_printf(
        "accounts:\n"
        "  - id: work\n"
        "    provider: claude-code\n"
        "    config_dir: \"%s\"\n"
        "integrations:\n"
        "  - name: thing\n"
        "    type: mcp\n"
        "    scope: all\n"
        "    command: \"%s\"\n"
        "    args: [\"--token-file\", \"%s\", \"relative\"]\n",
        login, server, token);
    agent_block = g_strdup_printf(
        "    model:\n"
        "      provider: claude-code\n"
        "      account: work\n"
        "    runtime:\n"
        "      confine: bwrap\n"
        "      confine_paths: [\"%s\"]\n"
        "    computer:\n"
        "      type: host\n"
        "      host:\n"
        "        confirm_host_control: true\n"
        "        deny_paths: [\"%s\"]\n", extra, secret);
    config = load(&fixture, top, agent_block);
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "boxed")));

    {
        g_autoptr(ClawtLoginPlan) plan = clawt_login_plan_new(
            clawt_config_get_agent(config, "boxed"));

        g_assert_true(clawt_login_plan_prepare(plan, &error));
        g_assert_no_error(error);
        login_mine = clawt_login_private_path(config, "boxed", 0, login);
    }

    mount = clawt_mount_new(shared, "/mnt/shared");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
    g_ptr_array_add(mounts, mount);
    mount = clawt_mount_new(reference, "/mnt/reference");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RO);
    g_ptr_array_add(mounts, mount);

    sockets[0] = link_socket;
    sockets[1] = ipc_socket;
    sockets[2] = NULL;

    sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
                                                               "boxed"),
                                        fixture.state, mounts, sockets,
                                        NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(sandbox);
    g_assert_cmpint(clawt_sandbox_get_mode(sandbox), ==,
                    CLAWT_CONFINE_BWRAP);

    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    /* Writable, and the working directory. */
    g_assert_cmpint(find_pair(wrapped, "--bind", fixture.workspace), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--chdir", fixture.workspace), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--bind", fixture.state), >=, 0);

    /*
     * The agent's own copy of the login, at the login's path.  The live
     * one was here writable, and this test said so (VENTURE #973).
     */
    g_assert_cmpint(find_pair(wrapped, "--bind", login), ==, -1);
    g_assert_cmpint(find_pair(wrapped, "--bind", login_mine), >=, 0);
    g_assert_cmpstr(wrapped[find_pair(wrapped, "--bind", login_mine) + 2],
                    ==, login);

    /* Mounts in the mode they were declared in. */
    g_assert_cmpint(find_pair(wrapped, "--bind", shared), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", reference), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--bind", reference), ==, -1);

    /* Both sockets, and nothing else from the directory holding them. */
    g_assert_cmpint(find_pair(wrapped, "--bind", link_socket), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--bind", ipc_socket), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--bind", fixture.base), ==, -1);

    /* The operator's server, its interpreter, and its file argument. */
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", server), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", interpreter), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", token), >=, 0);

    /* What the operator named, read-only. */
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", extra), >=, 0);

    /* The symlinked one: "--symlink <target> <name>", after its target. */
    {
        gint target_at = find_pair(wrapped, "--ro-bind", server);
        gint link_at = find_pair(wrapped, "--symlink", server);

        g_assert_cmpint(link_at, >, target_at);
        g_assert_cmpstr(wrapped[link_at + 2], ==, linked);
    }

    /* A host computer's deny reaches this box too. */
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", "/dev/null"), >=, 0);

    /* And what nobody granted is not there at all. */
    {
        guint i;

        for (i = 0; wrapped[i] != NULL; i++)
            g_assert_cmpstr(wrapped[i], !=, outside);
    }

    /* The predicate is the same object, so it agrees. */
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, token));
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, shared));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, outside));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, secret));

    /*
     * The network is the CLI's, and $HOME is private: a tmpfs before
     * every bind, so the workspace under it is not covered.
     */
    {
        guint i;

        for (i = 0; wrapped[i] != NULL; i++)
            g_assert_cmpstr(wrapped[i], !=, "--unshare-net");
    }

    home_at = find_pair(wrapped, "--tmpfs", g_get_home_dir());

    /*
     * $HOME under `make test` is a path that does not exist and need not
     * canonicalise to itself, so the tmpfs is looked for by position
     * rather than by spelling when the plain one is not there.
     */
    if (home_at < 0) {
        g_autofree gchar *canonical =
            clawt_canonicalize_missing(g_get_home_dir());

        home_at = find_pair(wrapped, "--tmpfs", canonical);
    }

    g_assert_cmpint(home_at, >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--bind", fixture.workspace), >,
                    home_at);

    fixture_teardown(&fixture);
}

/*
 * The connector credentials a box binds, as data and then as the box.
 * Two agents and five connectors: one granted by name, one to everyone,
 * one to the other agent only, one to nobody, and one granted with a
 * hand-written token_file outside secrets.dir.  The granted three are
 * bound read-only, each by its own directory (or file), and nothing of
 * the other two -- nor secrets.dir, nor the OAuth registrations beside
 * them -- is in the argv or passes the predicate.
 */
static void
test_connector_secrets(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) paths = NULL;
    g_auto(GStrv) wrapped = NULL;
    g_autofree gchar *secrets = NULL;
    g_autofree gchar *top = NULL;
    g_autofree gchar *mine = NULL;
    g_autofree gchar *everyone = NULL;
    g_autofree gchar *theirs = NULL;
    g_autofree gchar *nobody = NULL;
    g_autofree gchar *handset = NULL;
    g_autofree gchar *their_token = NULL;
    g_autofree gchar *auth_dir = NULL;
    g_autofree gchar *loose = NULL;
    g_autofree gchar *overlay = NULL;
    const gchar *argv[] = { "libreclaw", NULL };
    ClawtAgentConfig *agent;
    guint i;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    secrets = g_build_filename(fixture.base, "secrets", NULL);
    overlay = g_build_filename(fixture.base, "connectors.d", NULL);
    g_assert_cmpint(g_mkdir_with_parents(overlay, 0700), ==, 0);
    handset = g_build_filename(fixture.tools, "my-key.json", NULL);
    g_assert_true(g_file_set_contents(handset, "{}", -1, NULL));

    top = g_strdup_printf(
        "secrets:\n"
        "  dir: \"%s\"\n"
        "connectors:\n"
        "  dir: \"%s\"\n"
        "integrations:\n"
        "  - name: mine\n"
        "    type: connector\n"
        "    provider: bearer\n"
        "    url: https://mcp.example.com/mine\n"
        "    scope: selected\n"
        "    agents: [boxed]\n"
        "  - name: everyone\n"
        "    type: connector\n"
        "    provider: bearer\n"
        "    url: https://mcp.example.com/everyone\n"
        "    scope: all\n"
        "  - name: theirs\n"
        "    type: connector\n"
        "    provider: bearer\n"
        "    url: https://mcp.example.com/theirs\n"
        "    scope: selected\n"
        "    agents: [neighbour]\n"
        "  - name: nobody\n"
        "    type: connector\n"
        "    provider: bearer\n"
        "    url: https://mcp.example.com/nobody\n"
        "    scope: none\n"
        "  - name: handset\n"
        "    type: connector\n"
        "    provider: bearer\n"
        "    url: https://mcp.example.com/handset\n"
        "    token_file: \"%s\"\n"
        "    scope: selected\n"
        "    agents: [boxed]\n",
        secrets, overlay, handset);
    config = load(&fixture, top,
                  "    runtime:\n"
                  "      confine: bwrap\n"
                  "  - id: neighbour\n"
                  "    workspace: \"/nonexistent/neighbour\"\n");
    agent = clawt_config_get_agent(config, "boxed");
    g_assert_nonnull(agent);

    mine = clawt_connector_token_dir(secrets, "mine");
    everyone = clawt_connector_token_dir(secrets, "everyone");
    theirs = clawt_connector_token_dir(secrets, "theirs");
    nobody = clawt_connector_token_dir(secrets, "nobody");

    /*
     * As data: exactly the granted three -- the handset one by its file
     * as well as its directory -- and the catalogue overlay.
     */
    paths = clawt_agent_confine_connector_paths(agent);
    g_assert_nonnull(paths);

    for (i = 0; paths[i] != NULL; i++)
        g_test_message("bind: %s", paths[i]);

    g_assert_cmpuint(g_strv_length(paths), ==, 5);
    g_assert_true(g_strv_contains((const gchar * const *)paths, overlay));
    g_assert_true(g_strv_contains((const gchar * const *)paths, mine));
    g_assert_true(g_strv_contains((const gchar * const *)paths, everyone));
    g_assert_true(g_strv_contains((const gchar * const *)paths, handset));
    g_assert_false(g_strv_contains((const gchar * const *)paths, theirs));
    g_assert_false(g_strv_contains((const gchar * const *)paths, nobody));
    g_assert_false(g_strv_contains((const gchar * const *)paths, secrets));

    /* Nothing is made for a connector the agent does not hold. */
    g_assert_true(clawt_agent_confine_prepare_connector_secrets(agent,
                                                                &error));
    g_assert_no_error(error);
    g_assert_true(g_file_test(mine, G_FILE_TEST_IS_DIR));
    g_assert_true(g_file_test(everyone, G_FILE_TEST_IS_DIR));
    g_assert_false(g_file_test(theirs, G_FILE_TEST_EXISTS));

    {
        GStatBuf st;

        g_assert_cmpint(g_stat(mine, &st), ==, 0);
        g_assert_cmpint(st.st_mode & 0777, ==, 0700);
    }

    /*
     * What is in secrets.dir but not granted: another agent's
     * credential, an OAuth registration, a loose secret file.
     */
    g_assert_cmpint(g_mkdir_with_parents(theirs, 0700), ==, 0);
    their_token = g_build_filename(theirs, "token.json", NULL);
    g_assert_true(g_file_set_contents(their_token, "{}", -1, NULL));
    auth_dir = g_build_filename(secrets, "connector-auth", NULL);
    g_assert_cmpint(g_mkdir_with_parents(auth_dir, 0700), ==, 0);
    loose = g_build_filename(secrets, "github-token", NULL);
    g_assert_true(g_file_set_contents(loose, "x", -1, NULL));

    /* As the box: each granted path read-only, and the predicate agrees. */
    sandbox = clawt_agent_confine_build(agent, fixture.state, NULL, NULL,
                                        NULL, &error);
    g_assert_no_error(error);
    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    g_assert_cmpint(find_pair(wrapped, "--ro-bind", mine), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", everyone), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", handset), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", overlay), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--bind", mine), ==, -1);

    for (i = 0; wrapped[i] != NULL; i++) {
        g_assert_cmpstr(wrapped[i], !=, secrets);
        g_assert_cmpstr(wrapped[i], !=, theirs);
        g_assert_cmpstr(wrapped[i], !=, their_token);
        g_assert_cmpstr(wrapped[i], !=, auth_dir);
        g_assert_cmpstr(wrapped[i], !=, loose);
    }

    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, mine));
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, handset));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, secrets));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, their_token));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, auth_dir));
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, loose));

    fixture_teardown(&fixture);
}

/*
 * A confined agent's connector relays run inside its box, so the held
 * results a relay spills and the apps the daemon keeps must be under a
 * writable bind -- the agent's own state directory, built here as the
 * daemon builds it.  Checked on the argv and on the predicate both: the
 * wall and the door.
 */
static void
test_held_results_are_writable(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) wrapped = NULL;
    g_autofree gchar *agent_state = NULL;
    g_autofree gchar *spill = NULL;
    g_autofree gchar *apps = NULL;
    g_autofree gchar *prefix = NULL;
    const gchar *argv[] = { "libreclaw", NULL };

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");
    agent_state = clawt_config_agent_state_dir(config, "boxed");
    g_assert_cmpint(g_mkdir_with_parents(agent_state, 0700), ==, 0);

    spill = clawt_mcp_result_spill_dir(config, "boxed");
    apps = clawt_mcp_app_store_dir(config, "boxed");
    prefix = g_strconcat(agent_state, G_DIR_SEPARATOR_S, NULL);

    g_assert_true(g_str_has_prefix(spill, prefix));
    g_assert_true(g_str_has_prefix(apps, prefix));

    sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
                                                               "boxed"),
                                        agent_state, NULL, NULL, NULL,
                                        &error);
    g_assert_no_error(error);
    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    g_assert_cmpint(find_pair(wrapped, "--bind", agent_state), >=, 0);
    g_assert_true(clawt_sandbox_path_is_allowed(sandbox, spill));

    fixture_teardown(&fixture);
}

/*
 * A bind is added when the grant that covers it has another mode, and
 * every bind goes out general to specific (VENTURE #753).
 *
 * The exchange root is read-only with `shared/` and the agent's own
 * directory writable inside it.  The builder asked only whether a path
 * was already reachable, so both writable directories were skipped as
 * covered by the read-only root, and the agent got them read-only while
 * clawt_computer_describe_mounts() told it read-write.  And a read-only
 * mount inside the workspace was skipped as covered by the writable
 * workspace, and stayed writable.
 */
static void
test_a_bind_of_another_mode_is_not_skipped(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) mounts =
        g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
    g_auto(GStrv) wrapped = NULL;
    g_autofree gchar *exchange = NULL;
    g_autofree gchar *shared = NULL;
    g_autofree gchar *own = NULL;
    g_autofree gchar *keys = NULL;
    const gchar *argv[] = { "libreclaw", NULL };
    ClawtMount *mount;
    gint root_at;
    gint shared_at;
    gint workspace_at;
    gint keys_at;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    exchange = g_build_filename(fixture.base, "exchange", NULL);
    shared = g_build_filename(exchange, "shared", NULL);
    own = g_build_filename(exchange, "boxed", NULL);
    keys = g_build_filename(fixture.workspace, "keys", NULL);
    g_assert_cmpint(g_mkdir_with_parents(shared, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(own, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(keys, 0700), ==, 0);

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");

    /* The more specific ones first, as a careless config might. */
    mount = clawt_mount_new(keys, "/mnt/keys");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RO);
    g_ptr_array_add(mounts, mount);
    mount = clawt_mount_new(exchange, "/exchange");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RO);
    g_ptr_array_add(mounts, mount);
    mount = clawt_mount_new(shared, "/exchange/shared");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
    g_ptr_array_add(mounts, mount);
    mount = clawt_mount_new(own, "/exchange/boxed");
    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RW);
    g_ptr_array_add(mounts, mount);

    sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
                                                               "boxed"),
                                        fixture.state, mounts, NULL, NULL,
                                        &error);
    g_assert_no_error(error);
    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    root_at = find_pair(wrapped, "--ro-bind", exchange);
    shared_at = find_pair(wrapped, "--bind", shared);
    workspace_at = find_pair(wrapped, "--bind", fixture.workspace);
    keys_at = find_pair(wrapped, "--ro-bind", keys);

    /* Every one of them is there, in its own mode ... */
    g_assert_cmpint(root_at, >=, 0);
    g_assert_cmpint(shared_at, >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--bind", own), >=, 0);
    g_assert_cmpint(workspace_at, >=, 0);
    g_assert_cmpint(keys_at, >=, 0);

    /* ... and each after what contains it, so it is the one that stands. */
    g_assert_cmpint(shared_at, >, root_at);
    g_assert_cmpint(keys_at, >, workspace_at);

    fixture_teardown(&fixture);
}

/*
 * A read-only *reach* is not a narrowing (VENTURE #859).  The #753 fix
 * added a bind whenever the covering grant's mode differed -- right for
 * a declared read-only mount, wrong for a program or an .mcp.json
 * target, which only needs to be readable.  An .mcp.json naming the
 * workspace (a filesystem server, say) put --ro-bind W W after --bind W
 * W, and the whole workspace went read-only; a server script inside the
 * workspace became a read-only mount point.
 */
static void
test_a_reach_does_not_narrow(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) wrapped = NULL;
    g_autofree gchar *mcp = NULL;
    g_autofree gchar *json = NULL;
    g_autofree gchar *tools = NULL;
    g_autofree gchar *server = NULL;
    const gchar *argv[] = { "libreclaw", NULL };

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    tools = g_build_filename(fixture.workspace, "tools", NULL);
    server = g_build_filename(tools, "server.js", NULL);
    g_assert_cmpint(g_mkdir_with_parents(tools, 0700), ==, 0);
    g_assert_true(g_file_set_contents(server, "", 0, NULL));
    mcp = g_build_filename(fixture.workspace, ".mcp.json", NULL);
    json = g_strdup_printf(
        "{\"mcpServers\":{\"fs\":{\"command\":\"/bin/true\","
        "\"args\":[\"%s\",\"%s\"]}}}", fixture.workspace, server);
    g_assert_true(g_file_set_contents(mcp, json, -1, NULL));

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");
    sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
                                                               "boxed"),
                                        fixture.state, NULL, NULL, NULL,
                                        &error);
    g_assert_no_error(error);
    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    g_assert_cmpint(find_pair(wrapped, "--bind", fixture.workspace), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", fixture.workspace), <, 0);
    g_assert_cmpint(find_pair(wrapped, "--ro-bind", server), <, 0);

    fixture_teardown(&fixture);
}

/* ── VENTURE #972: what an agent may name in its own .mcp.json ───── */

static gboolean
argv_mentions(GStrv argv, const gchar *path)
{
    guint i;

    for (i = 0; argv[i] != NULL; i++) {
        if (clawt_path_is_within(argv[i], path))
            return TRUE;
    }

    return FALSE;
}

/* The box of an agent whose .mcp.json has one server of its own. */
static GStrv
box_with_server(Fixture *fixture, const gchar *extra, const gchar *command,
                const gchar *arg, gboolean left_out)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = g_build_filename(fixture->workspace,
                                              ".mcp.json", NULL);
    g_autofree gchar *json = g_strdup_printf(
        "{\"mcpServers\":{\"mine\":{\"command\":\"%s\",\"args\":[\"%s\"]}}}",
        command, arg != NULL ? arg : "x");
    g_autofree gchar *yaml = g_strdup_printf(
        "    runtime:\n      confine: bwrap\n%s", extra != NULL ? extra : "");
    const gchar *argv[] = { "libreclaw", NULL };

    g_assert_true(g_file_set_contents(path, json, -1, NULL));
    config = load(fixture, NULL, yaml);

    if (left_out)
        g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                              "*server 'mine' names *left out*"
                              "runtime.confine_paths*");
    sandbox = clawt_agent_confine_build(
        clawt_config_get_agent(config, "boxed"), fixture->state, NULL, NULL,
        NULL, &error);
    if (left_out)
        g_test_assert_expected_messages();
    g_assert_no_error(error);
    g_assert_nonnull(sandbox);

    return clawt_sandbox_wrap_argv(sandbox, argv);
}

/*
 * A fake key outside every grant, named each way a server can name a
 * file.  All of them put it in the box before.
 */
static void
test_mcp_cannot_reach_out(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *home = NULL;
    g_autofree gchar *key = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *line = NULL;
    g_autofree gchar *up = NULL;
    g_autofree gchar *package = NULL;
    g_autofree gchar *inside = NULL;
    guint i;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    home = g_build_filename(fixture.base, "operator", NULL);
    g_assert_cmpint(g_mkdir(home, 0700), ==, 0);
    key = g_build_filename(home, "id_fake", NULL);
    write_executable(key, "FAKE KEY\n");
    link = g_build_filename(fixture.workspace, "link", NULL);
    g_assert_cmpint(symlink(key, link), ==, 0);
    script = g_build_filename(fixture.workspace, "server", NULL);
    line = g_strdup_printf("#!%s\n", key);
    write_executable(script, line);
    up = g_strdup("../operator/id_fake");
    package = g_build_filename(fixture.workspace, "node_modules", "p",
                               NULL);
    g_assert_cmpint(g_mkdir_with_parents(package, 0700), ==, 0);
    inside = g_build_filename(package, "cli.js", NULL);
    g_assert_cmpint(symlink(key, inside), ==, 0);

    {
        const gchar *const cases[][2] = {
            { "/bin/true", key },      /* an argument */
            { "/bin/true", home },     /* a directory */
            { "/bin/true", link },     /* a link in the workspace */
            { key, NULL },             /* the command */
            { link, NULL },
            { up, NULL },              /* relative, out of the workspace */
            { script, NULL },          /* the #! line of its own script */
            { inside, NULL }           /* a package of its own */
        };

        for (i = 0; i < G_N_ELEMENTS(cases); i++) {
            g_auto(GStrv) argv = box_with_server(&fixture, NULL, cases[i][0],
                                                 cases[i][1], TRUE);

            if (argv_mentions(argv, home))
                g_error("case %u put %s in the box", i, home);
        }
    }

    fixture_teardown(&fixture);
}

/*
 * Paths the operator named, inside a place the agent can write: the agent
 * swaps one for a link, or rewrites a script's first line, and the target
 * is no more its to have than if it had named it itself.
 */
static void
test_named_paths_are_not_redirected(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *home = NULL;
    g_autofree gchar *key = NULL;
    g_autofree gchar *line = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *shared = NULL;
    g_autofree gchar *inner = NULL;
    g_autofree gchar *kept = NULL;
    guint i;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    home = g_build_filename(fixture.base, "operator", NULL);
    g_assert_cmpint(g_mkdir(home, 0700), ==, 0);
    key = g_build_filename(home, "id_fake", NULL);
    write_executable(key, "FAKE KEY\n");
    link = g_build_filename(fixture.workspace, "data", NULL);
    g_assert_cmpint(symlink(home, link), ==, 0);
    script = g_build_filename(fixture.workspace, "server", NULL);
    line = g_strdup_printf("#!%s\n", key);
    write_executable(script, line);
    shared = g_build_filename(fixture.base, "shared", NULL);
    g_assert_cmpint(g_mkdir(shared, 0700), ==, 0);
    inner = g_build_filename(shared, "inner", NULL);
    g_assert_cmpint(symlink(home, inner), ==, 0);

    for (i = 0; i < 5; i++) {
        g_autoptr(ClawtConfig) config = NULL;
        g_autoptr(ClawtSandbox) sandbox = NULL;
        g_autoptr(GPtrArray) mounts =
            g_ptr_array_new_with_free_func((GDestroyNotify)clawt_mount_free);
        g_autofree gchar *top = NULL;
        g_autofree gchar *extra = NULL;
        g_auto(GStrv) argv = NULL;
        const gchar *command[] = { "libreclaw", NULL };

        top = g_strdup_printf(
            "integrations:\n"
            "  - name: theirs\n"
            "    type: mcp\n"
            "    scope: all\n"
            "    command: \"%s\"\n"
            "    args: [\"%s\"]\n",
            i == 0 ? script : "/bin/true", i == 1 ? link : "x");
        extra = g_strdup_printf("    runtime:\n      confine: bwrap\n"
                                "      confine_paths: [%s%s%s]\n",
                                i == 2 ? "\"" : "", i == 2 ? link : "",
                                i == 2 ? "\"" : "");
        config = load(&fixture, top, extra);

        /* A read-only mount inside a writable one, listed before it. */
        if (i == 3 || i == 4) {
            ClawtMount *in = clawt_mount_new(inner, "/mnt/in");
            ClawtMount *out = clawt_mount_new(shared, "/mnt/out");

            clawt_mount_set_mode(in, CLAWT_MOUNT_MODE_RO);
            clawt_mount_set_mode(out, CLAWT_MOUNT_MODE_RW);
            g_ptr_array_add(mounts, i == 3 ? in : out);
            g_ptr_array_add(mounts, i == 3 ? out : in);
        }

        g_test_expect_message("Clawtilla", G_LOG_LEVEL_WARNING,
                              "agent boxed: *left out*");
        sandbox = clawt_agent_confine_build(
            clawt_config_get_agent(config, "boxed"), fixture.state, mounts,
            NULL, NULL, &error);
        g_test_assert_expected_messages();
        g_assert_no_error(error);
        argv = clawt_sandbox_wrap_argv(sandbox, command);

        if (argv_mentions(argv, home))
            g_error("case %u put %s in the box", i, home);
    }

    /* A link outside every writable place is the operator's own. */
    kept = g_build_filename(fixture.base, "operators-link", NULL);
    g_assert_cmpint(symlink(home, kept), ==, 0);
    {
        g_autoptr(ClawtConfig) config = NULL;
        g_autoptr(ClawtSandbox) sandbox = NULL;
        g_autofree gchar *extra = g_strdup_printf(
            "    runtime:\n      confine: bwrap\n"
            "      confine_paths: [\"%s\"]\n", kept);
        g_auto(GStrv) argv = NULL;
        const gchar *command[] = { "libreclaw", NULL };

        config = load(&fixture, NULL, extra);
        sandbox = clawt_agent_confine_build(
            clawt_config_get_agent(config, "boxed"), fixture.state, NULL,
            NULL, NULL, &error);
        g_assert_no_error(error);
        argv = clawt_sandbox_wrap_argv(sandbox, command);
        g_assert_true(argv_mentions(argv, home));
    }

    fixture_teardown(&fixture);
}

/* What still works: PATH, the workspace, and what the operator named. */
static void
test_mcp_keeps_what_is_granted(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *data = NULL;
    g_autofree gchar *tool = NULL;
    g_autofree gchar *mine = NULL;
    g_autofree gchar *node = NULL;
    g_autofree gchar *extra = NULL;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    data = g_build_filename(fixture.tools, "data.db", NULL);
    g_assert_true(g_file_set_contents(data, "d", -1, NULL));
    tool = g_build_filename(fixture.bin, "sometool", NULL);
    write_executable(tool, "#!/bin/sh\n");
    node = g_build_filename(fixture.bin, "fakenode", NULL);
    write_executable(node, "#!/bin/sh\n");
    mine = g_build_filename(fixture.workspace, "server.js", NULL);
    write_executable(mine, "#!/usr/bin/env fakenode\n");
    extra = g_strdup_printf("      confine_paths: [\"%s\"]\n",
                            fixture.tools);

    {
        g_auto(GStrv) argv = box_with_server(&fixture, extra, "sometool",
                                             data, FALSE);

        g_assert_cmpint(find_pair(argv, "--ro-bind", tool), >=, 0);
        g_assert_true(argv_mentions(argv, fixture.tools));
    }
    {
        g_auto(GStrv) argv = box_with_server(&fixture, NULL, mine, mine,
                                             FALSE);

        /* Its own script, run by an interpreter from PATH. */
        g_assert_cmpint(find_pair(argv, "--ro-bind", node), >=, 0);
    }

    fixture_teardown(&fixture);
}

/*
 * Without an account the CLI's own login is the one copied -- the directory and
 * the file beside it, for Claude Code.
 */
static void
test_default_login_paths(void)
{
    g_auto(GStrv) claude = clawt_agent_confine_default_login_paths(NULL);
    g_auto(GStrv) codex = clawt_agent_confine_default_login_paths("codex");
    g_autofree gchar *dir = g_build_filename(g_get_home_dir(), ".claude",
                                             NULL);
    g_autofree gchar *file = g_build_filename(g_get_home_dir(),
                                              ".claude.json", NULL);
    g_autofree gchar *codex_dir = g_build_filename(g_get_home_dir(),
                                                   ".codex", NULL);

    g_assert_cmpstr(claude[0], ==, dir);
    g_assert_cmpstr(claude[1], ==, file);
    g_assert_null(claude[2]);
    g_assert_cmpstr(codex[0], ==, codex_dir);
}

/*
 * The integration broker: a confined agent's connector relay runs in its
 * box and reads the agent's own gateway key, so the box binds exactly
 * that file, read-only -- and nothing else of <state_dir>/broker, where
 * the key that decrypts every stored SaaS credential lives.  The daemon's
 * state directory is kept apart from the agent's here, or the agent's rw
 * grant would cover the key and the test could not tell.
 */
/*
 * A display agent's box (0.51.4) is not granted the X socket directory --
 * which holds the operator's own X server -- nor anything of the
 * display's directory, which holds gowl's control sockets and the logs
 * the unconfined daemon opens.  And that directory is not inside the
 * agent's state directory, which the box has writable.
 */
static void
test_display_box_has_no_screen_directories(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *daemon_state = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *agent_state = NULL;
    g_autofree gchar *display = NULL;
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "/bin/true", NULL };
    guint i;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    daemon_state = g_build_filename(fixture.base, "daemon", NULL);
    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s\"\n"
        "agents:\n"
        "  - id: painter\n"
        "    workspace: \"%s\"\n"
        "    computer:\n"
        "      type: display\n"
        "    runtime:\n"
        "      confine: bwrap\n",
        daemon_state, fixture.workspace);
    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    agent_state = clawt_config_agent_state_dir(config, "painter");
    display = clawt_config_display_dir(config, "painter");
    g_assert_false(clawt_path_is_within(display, agent_state));
    g_assert_true(clawt_path_is_within(display, daemon_state));

    sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
                                                               "painter"),
                                        agent_state, NULL, NULL, NULL,
                                        &error);
    g_assert_no_error(error);
    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    for (i = 0; wrapped[i] != NULL; i++) {
        g_assert_cmpstr(wrapped[i], !=, "/tmp/.X11-unix");
        g_assert_false(clawt_path_is_within(wrapped[i], display));
    }
    g_assert_false(clawt_sandbox_path_is_allowed(sandbox, display));
    fixture_teardown(&fixture);
}

static void
test_broker_key_is_bound_alone(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *daemon_state = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *key = NULL;
    g_autofree gchar *keys = NULL;
    g_autofree gchar *broker = NULL;
    g_autofree gchar *encryption = NULL;
    g_auto(GStrv) wrapped = NULL;
    const gchar *argv[] = { "/bin/true", NULL };
    guint i;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    daemon_state = g_build_filename(fixture.base, "daemon", NULL);
    yaml = g_strdup_printf(
        "daemon:\n"
        "  state_dir: \"%s\"\n"
        "broker:\n"
        "  enabled: true\n"
        "  type: jentic\n"
        "agents:\n"
        "  - id: boxed\n"
        "    workspace: \"%s\"\n"
        "    broker_server: boxed-in-jentic\n"
        "    runtime:\n"
        "      confine: bwrap\n",
        daemon_state, fixture.workspace);
    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    g_assert_true(clawt_broker_prepare_state(CLAWT_BROKER_JENTIC,
                                             daemon_state, &error));
    g_assert_no_error(error);

    broker = clawt_broker_dir(daemon_state);
    keys = g_build_filename(broker, "keys", NULL);
    key = clawt_broker_key_path(daemon_state, "boxed");
    encryption = g_build_filename(broker, "jentic-encryption-key", NULL);
    g_assert_cmpint(g_mkdir_with_parents(keys, 0700), ==, 0);
    g_assert_true(g_file_set_contents(key, "{\"access_token\":\"k\"}", -1,
                                      NULL));

    sandbox = clawt_agent_confine_build(clawt_config_get_agent(config,
                                                               "boxed"),
                                        fixture.state, NULL, NULL, NULL,
                                        &error);
    g_assert_no_error(error);
    wrapped = clawt_sandbox_wrap_argv(sandbox, argv);

    g_assert_cmpint(find_pair(wrapped, "--ro-bind", key), >=, 0);
    g_assert_cmpint(find_pair(wrapped, "--bind", key), <, 0);

    for (i = 0; wrapped[i] != NULL; i++) {
        g_assert_cmpstr(wrapped[i], !=, broker);
        g_assert_cmpstr(wrapped[i], !=, keys);
        g_assert_cmpstr(wrapped[i], !=, encryption);
    }

    fixture_teardown(&fixture);
}

/* ── What the runtime spawns ─────────────────────────────────────── */

static ClawtProcessRuntime *
confined_runtime(Fixture *fixture, ClawtConfig *config, GHashTable *env,
                 gchar **out_binary, gchar **out_config_path)
{
    ClawtAgentConfig *agent = clawt_config_get_agent(config, "boxed");
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    ClawtProcessRuntime *runtime;

    *out_binary = g_build_filename(fixture->tools, "libreclaw", NULL);
    *out_config_path = g_build_filename(fixture->state, "config.yaml",
                                        NULL);
    write_executable(*out_binary, "#!/bin/sh\nexit 0\n");
    g_assert_true(g_file_set_contents(*out_config_path, "", 0, NULL));

    runtime = clawt_process_runtime_new(agent, *out_config_path);
    clawt_process_runtime_set_binary(runtime, *out_binary);

    if (env != NULL)
        clawt_process_runtime_set_environment(runtime, env);

    sandbox = clawt_agent_confine_build(agent, fixture->state, NULL, NULL,
                                        NULL, &error);
    g_assert_no_error(error);
    clawt_process_runtime_set_sandbox(runtime, sandbox);

    return runtime;
}

/*
 * The display's sockets in the agent's own box (0.51.4): each bound by
 * itself, and a start after the screen moved binds the new one and not
 * the old -- the old number may be somebody else's screen by then.
 */
static void
test_prepare_binds_the_screen_socket_alone(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) first = NULL;
    g_auto(GStrv) first_env = NULL;
    g_auto(GStrv) second = NULL;
    g_auto(GStrv) second_env = NULL;
    g_autofree gchar *old_socket = NULL;
    g_autofree gchar *new_socket = NULL;
    g_autofree gchar *binary = NULL;
    g_autofree gchar *config_path = NULL;
    const gchar *old_binds[2] = { NULL, NULL };
    const gchar *new_binds[2] = { NULL, NULL };

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    old_socket = g_build_filename(fixture.base, "X41", NULL);
    new_socket = g_build_filename(fixture.base, "X42", NULL);
    g_assert_true(g_file_set_contents(old_socket, "", 0, NULL));
    g_assert_true(g_file_set_contents(new_socket, "", 0, NULL));
    old_binds[0] = old_socket;
    new_binds[0] = new_socket;

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");
    runtime = confined_runtime(&fixture, config, NULL, &binary,
                               &config_path);

    clawt_process_runtime_set_display_binds(runtime, old_binds);
    g_assert_true(clawt_process_runtime_prepare(runtime, &first, &first_env,
                                                &error));
    g_assert_no_error(error);
    g_assert_cmpint(find_pair(first, "--bind", old_socket), >=, 0);

    clawt_process_runtime_set_display_binds(runtime, new_binds);
    g_assert_true(clawt_process_runtime_prepare(runtime, &second,
                                                &second_env, &error));
    g_assert_no_error(error);
    g_assert_cmpint(find_pair(second, "--bind", new_socket), >=, 0);
    g_assert_cmpint(find_pair(second, "--bind", old_socket), <, 0);

    fixture_teardown(&fixture);
}

/*
 * The whole command as data: bwrap, the binds, then libreclaw with its
 * config -- and libreclaw itself bound, since in a checkout it lives
 * under $HOME where nothing else would bring it in.
 */
static void
test_prepare_wraps_libreclaw(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) argv = NULL;
    g_auto(GStrv) env = NULL;
    g_autofree gchar *binary = NULL;
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *bwrap = NULL;
    guint length;
    gint separator = -1;
    guint i;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");
    runtime = confined_runtime(&fixture, config, NULL, &binary,
                               &config_path);

    g_assert_true(clawt_process_runtime_prepare(runtime, &argv, &env,
                                                &error));
    g_assert_no_error(error);

    /* The resolved bwrap, not the bare name. */
    bwrap = g_find_program_in_path("bwrap");
    g_assert_cmpstr(argv[0], ==, bwrap);

    length = g_strv_length(argv);
    g_assert_cmpstr(argv[length - 3], ==, binary);
    g_assert_cmpstr(argv[length - 2], ==, "-c");
    g_assert_cmpstr(argv[length - 1], ==, config_path);

    for (i = 0; argv[i] != NULL; i++) {
        if (g_strcmp0(argv[i], "--") == 0) {
            separator = (gint)i;
            break;
        }
    }

    g_assert_cmpint(separator, ==, (gint)length - 4);
    g_assert_cmpint(find_pair(argv, "--ro-bind", binary), >=, 0);
    g_assert_cmpint(find_pair(argv, "--ro-bind", binary), <, separator);
    g_assert_cmpint(find_pair(argv, "--die-with-parent", "--unshare-pid"),
                    >=, 0);

    /* A second prepare does not bind libreclaw twice. */
    {
        g_auto(GStrv) again = NULL;
        g_auto(GStrv) again_env = NULL;
        guint binds = 0;

        g_assert_true(clawt_process_runtime_prepare(runtime, &again,
                                                    &again_env, NULL));

        for (i = 0; again[i] != NULL; i++) {
            if (g_strcmp0(again[i], "--ro-bind") == 0 &&
                g_strcmp0(again[i + 1], binary) == 0)
                binds++;
        }

        g_assert_cmpuint(binds, ==, 1);
    }

    fixture_teardown(&fixture);
}

/*
 * The agent's env: cannot point TMPDIR, HOME or XDG_* anywhere: inside
 * the box they are the box's.  Everything else it set still arrives.
 */
static void
test_prepare_owns_the_environment(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GHashTable) env_in = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, g_free);
    g_auto(GStrv) argv = NULL;
    g_auto(GStrv) env = NULL;
    g_autofree gchar *binary = NULL;
    g_autofree gchar *config_path = NULL;
    guint i;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    g_hash_table_insert(env_in, g_strdup("TMPDIR"), g_strdup("/srv/leak"));
    g_hash_table_insert(env_in, g_strdup("HOME"), g_strdup("/srv/leak"));
    g_hash_table_insert(env_in, g_strdup("XDG_CACHE_HOME"),
                        g_strdup("/srv/leak/cache"));
    g_hash_table_insert(env_in, g_strdup("XDG_RUNTIME_DIR"),
                        g_strdup("/srv/leak/run"));
    g_hash_table_insert(env_in, g_strdup("AGENT_FLAVOUR"),
                        g_strdup("salty"));

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");
    runtime = confined_runtime(&fixture, config, env_in, &binary,
                               &config_path);

    g_assert_true(clawt_process_runtime_prepare(runtime, &argv, &env, NULL));

    g_assert_cmpstr(env_value(env, "TMPDIR"), ==, "/tmp");
    g_assert_cmpstr(env_value(env, "XDG_CACHE_HOME"), ==,
                    g_get_user_cache_dir());
    g_assert_cmpstr(env_value(env, "XDG_RUNTIME_DIR"), ==,
                    g_get_user_runtime_dir());
    g_assert_cmpstr(env_value(env, "AGENT_FLAVOUR"), ==, "salty");

    for (i = 0; env[i] != NULL; i++)
        g_assert_null(strstr(env[i], "/srv/leak"));

    /*
     * And unconfined, the same agent keeps what it set -- the rule is
     * the sandbox's, not a change to every agent's environment.
     */
    {
        g_auto(GStrv) bare_argv = NULL;
        g_auto(GStrv) bare_env = NULL;

        clawt_process_runtime_set_sandbox(runtime, NULL);
        g_assert_true(clawt_process_runtime_prepare(runtime, &bare_argv,
                                                    &bare_env, NULL));
        g_assert_cmpstr(bare_argv[0], ==, binary);
        g_assert_cmpstr(env_value(bare_env, "TMPDIR"), ==, "/srv/leak");
    }

    fixture_teardown(&fixture);
}

/*
 * bubblewrap gone between load and start: refused, never spawned bare.
 */
static void
test_prepare_refuses_without_bwrap(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) argv = NULL;
    g_auto(GStrv) env = NULL;
    g_autofree gchar *binary = NULL;
    g_autofree gchar *config_path = NULL;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");
    runtime = confined_runtime(&fixture, config, NULL, &binary,
                               &config_path);

    without_bwrap(&fixture);

    g_assert_false(clawt_process_runtime_prepare(runtime, &argv, &env,
                                                 &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_assert_null(argv);
    g_assert_null(env);

    fixture_teardown(&fixture);
}

/*
 * A read-only bind of a file with a second name is refused before
 * anything is spawned -- the name it is bound under is not the only one
 * the agent can reach it by.
 */
static void
test_prepare_refuses_a_hardlinked_bind(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) argv = NULL;
    g_auto(GStrv) env = NULL;
    g_autofree gchar *binary = NULL;
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *file = NULL;
    g_autofree gchar *alias = NULL;
    g_autofree gchar *block = NULL;

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    file = g_build_filename(fixture.tools, "settings.json", NULL);
    alias = g_build_filename(fixture.workspace, "writable-alias", NULL);
    g_assert_true(g_file_set_contents(file, "{}", -1, NULL));
    g_assert_cmpint(link(file, alias), ==, 0);

    block = g_strdup_printf("    runtime:\n      confine: bwrap\n"
                            "      confine_paths: [\"%s\"]\n", file);
    config = load(&fixture, NULL, block);
    runtime = confined_runtime(&fixture, config, NULL, &binary,
                               &config_path);

    g_assert_false(clawt_process_runtime_prepare(runtime, &argv, &env,
                                                 &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_assert_nonnull(strstr(error->message, file));

    fixture_teardown(&fixture);
}

/* ── clawtilla_computer_exec gets the same checks ────────────────── */

/*
 * The host computer's bwrap box applies the hard-link refusal too, before
 * anything is spawned: a denied key with a second name was readable
 * through it while the agent was told the key was off-limits.  The stub
 * bwrap is enough, since the refusal comes first.
 */
static void
test_host_exec_refuses_a_hardlinked_deny(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(ClawtComputer) computer = NULL;
    g_autoptr(ClawtExecResult) result = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *key = NULL;
    g_autofree gchar *alias = NULL;
    const gchar *argv[] = { "true", NULL };

    fixture_setup(&fixture);
    with_bwrap(&fixture);

    key = g_build_filename(fixture.workspace, "id_ed25519", NULL);
    alias = g_build_filename(fixture.tools, "copy", NULL);
    g_assert_true(g_file_set_contents(key, "k", -1, NULL));
    g_assert_cmpint(link(key, alias), ==, 0);

    sandbox = clawt_sandbox_new(CLAWT_CONFINE_BWRAP, fixture.workspace);
    clawt_sandbox_add_deny_path(sandbox, key);
    computer = clawt_host_computer_new("boxed", sandbox);

    g_assert_true(clawt_computer_start(computer, &error));
    g_assert_no_error(error);

    result = clawt_computer_exec(computer, argv, NULL, 10, NULL, &error);
    g_assert_null(result);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_assert_nonnull(strstr(error->message, "hard links"));

    clawt_computer_stop(computer, NULL);
    fixture_teardown(&fixture);
}

/* ── What the clients say ────────────────────────────────────────── */

/*
 * The warning beside the setting is the same two refusals the validator
 * makes, worded once for all three clients.
 */
static void
test_notice(void)
{
    const gchar *missing = clawt_agent_confine_notice("bwrap", "process",
                                                      FALSE);
    const gchar *embedded = clawt_agent_confine_notice("bwrap", "embedded",
                                                       TRUE);

    g_assert_nonnull(missing);
    g_assert_nonnull(strstr(missing, "bubblewrap"));
    g_assert_nonnull(strstr(missing, "shadow"));
    g_assert_nonnull(embedded);
    g_assert_nonnull(strstr(embedded, "embedded"));

    g_assert_null(clawt_agent_confine_notice("bwrap", "process", TRUE));
    g_assert_null(clawt_agent_confine_notice("none", "embedded", FALSE));
    g_assert_null(clawt_agent_confine_notice(NULL, NULL, FALSE));

    g_assert_nonnull(strstr(clawt_agent_confine_label(), "bubblewrap"));
    g_assert_nonnull(strstr(clawt_agent_confine_explanation(), "shadow"));
}

/* ── A real box (CLAWT_TEST_INTEGRATION=1) ───────────────────────── */

/*
 * Starts a confined child under real bubblewrap and reads what it sees.
 *
 * The "libreclaw" here is /bin/sh: the runtime runs `<binary> -c
 * <config>`, so a script path as the config is a program that runs
 * inside the box.  It writes what it can and cannot reach into the
 * workspace, then waits for SIGTERM -- and the stop has to deliver that
 * signal to *it*, through bwrap, which forwards nothing.
 */
static void
check_real_box(gboolean by_dispose)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtProcessRuntime) runtime = NULL;
    g_autoptr(ClawtSandbox) sandbox = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GHashTable) env_in = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, g_free);
    g_autofree gchar *script = NULL;
    g_autofree gchar *report = NULL;
    g_autofree gchar *outside = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *body = NULL;
    g_autofree gchar *terminated = NULL;
    g_autofree gchar *real_path = NULL;
    g_autofree gchar *host_bwrap = NULL;
    guint waited;

    if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL) {
        g_test_skip("set CLAWT_TEST_INTEGRATION=1 to run a real bwrap");
        return;
    }

    real_path = g_strdup(g_getenv("PATH"));
    host_bwrap = g_find_program_in_path("bwrap");

    if (host_bwrap == NULL) {
        g_test_skip("bubblewrap is not installed");
        return;
    }

    fixture_setup(&fixture);

    outside = g_build_filename(fixture.tools, "not-yours", NULL);
    g_assert_true(g_file_set_contents(outside, "x", -1, NULL));
    report = g_build_filename(fixture.workspace, "report", NULL);
    terminated = g_build_filename(fixture.workspace, "terminated", NULL);
    script = g_build_filename(fixture.workspace, "probe.sh", NULL);

    body = g_strdup_printf(
        "#!/bin/sh\n"
        "trap 'echo yes > \"%s\"; exit 0' TERM\n"
        "{\n"
        "  echo \"tmpdir=$TMPDIR\"\n"
        "  echo \"home=$HOME\"\n"
        "  if [ -e \"%s\" ]; then echo outside=visible; "
        "else echo outside=absent; fi\n"
        "  if echo hi > /tmp/probe; then echo tmp=writable; fi\n"
        "  if touch \"$HOME/.probe\"; then echo home=writable; fi\n"
        "} > \"%s\"\n"
        "while :; do sleep 0.1; done\n",
        terminated, outside, report);
    write_executable(script, body);

    config = load(&fixture, NULL, "    runtime:\n      confine: bwrap\n");

    runtime = clawt_process_runtime_new(
        clawt_config_get_agent(config, "boxed"), script);
    clawt_process_runtime_set_binary(runtime, "/bin/sh");

    g_hash_table_insert(env_in, g_strdup("TMPDIR"),
                        g_strdup(fixture.tools));
    g_hash_table_insert(env_in, g_strdup("PATH"), g_strdup(real_path));
    clawt_process_runtime_set_environment(runtime, env_in);

    sandbox = clawt_agent_confine_build(
        clawt_config_get_agent(config, "boxed"), fixture.state, NULL, NULL,
        NULL, &error);
    g_assert_no_error(error);
    clawt_process_runtime_set_sandbox(runtime, sandbox);

    g_assert_true(clawt_agent_runtime_start(CLAWT_AGENT_RUNTIME(runtime),
                                            &error));
    g_assert_no_error(error);

    /* Bounded, so a box that never starts fails rather than hangs. */
    for (waited = 0; waited < 100 &&
                     !g_file_get_contents(report, &text, NULL, NULL);
         waited++)
        g_usleep(100 * 1000);

    g_usleep(300 * 1000);
    g_clear_pointer(&text, g_free);
    g_assert_true(g_file_get_contents(report, &text, NULL, NULL));

    g_assert_nonnull(strstr(text, "tmpdir=/tmp\n"));
    g_assert_nonnull(strstr(text, "outside=absent"));
    g_assert_nonnull(strstr(text, "tmp=writable"));
    g_assert_nonnull(strstr(text, "home=writable"));

    /* The pid reported is the payload's, not bwrap's. */
    {
        GPid pid = clawt_agent_runtime_get_pid(CLAWT_AGENT_RUNTIME(runtime));
        g_autofree gchar *comm_path =
            g_strdup_printf("/proc/%d/comm", (gint)pid);
        g_autofree gchar *comm = NULL;

        g_assert_cmpint(pid, >, 0);
        g_assert_true(g_file_get_contents(comm_path, &comm, NULL, NULL));
        g_assert_cmpstr(g_strstrip(comm), !=, "bwrap");
    }

    if (!by_dispose) {
        clawt_agent_runtime_stop(CLAWT_AGENT_RUNTIME(runtime));
    } else {
        /*
         * Dropped without a stop -- a daemon going away, an agent
         * removed (VENTURE #829); disposed explicitly, since the wait in
         * flight holds a reference.  Dispose sent SIGTERM to bwrap, which
         * forwards nothing: libreclaw died by --die-with-parent's SIGKILL
         * and never closed its channels.  Bounded, since nothing here
         * waits for the exit.
         */
        g_object_run_dispose(G_OBJECT(runtime));
        g_clear_object(&runtime);

        for (waited = 0; waited < 100 &&
                         !g_file_test(terminated, G_FILE_TEST_EXISTS);
             waited++)
            g_usleep(100 * 1000);
    }

    /* SIGTERM reached the payload, which bwrap alone would not do. */
    g_assert_true(g_file_test(terminated, G_FILE_TEST_EXISTS));

    fixture_teardown(&fixture);
}

static void
test_integration_real_box(void)
{
    check_real_box(FALSE);
}

static void
test_integration_real_box_dispose(void)
{
    check_real_box(TRUE);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/agent-confine/held-results-are-writable",
                    test_held_results_are_writable);
    g_test_add_func("/agent-confine/off-by-default",
                    test_off_by_default_and_fleet_default);
    g_test_add_func("/agent-confine/embedded-refused",
                    test_embedded_is_refused);
    g_test_add_func("/agent-confine/missing-bwrap-shadow",
                    test_missing_bwrap_is_a_shadow);
    g_test_add_func("/agent-confine/unknown-value",
                    test_unknown_value_is_a_shadow);
    g_test_add_func("/agent-confine/builder-grants", test_builder_grants);
    g_test_add_func("/agent-confine/bind-of-another-mode",
                    test_a_bind_of_another_mode_is_not_skipped);
    g_test_add_func("/agent-confine/a-reach-does-not-narrow",
                    test_a_reach_does_not_narrow);
    g_test_add_func("/agent-confine/mcp-cannot-reach-out",
                    test_mcp_cannot_reach_out);
    g_test_add_func("/agent-confine/named-paths-are-not-redirected",
                    test_named_paths_are_not_redirected);
    g_test_add_func("/agent-confine/mcp-keeps-what-is-granted",
                    test_mcp_keeps_what_is_granted);
    g_test_add_func("/agent-confine/connector-secrets",
                    test_connector_secrets);
    g_test_add_func("/agent-confine/default-logins",
                    test_default_login_paths);
    g_test_add_func("/agent-confine/prepare-wraps",
                    test_prepare_wraps_libreclaw);
    g_test_add_func("/agent-confine/prepare-env",
                    test_prepare_owns_the_environment);
    g_test_add_func("/agent-confine/prepare-no-bwrap",
                    test_prepare_refuses_without_bwrap);
    g_test_add_func("/agent-confine/prepare-hardlink",
                    test_prepare_refuses_a_hardlinked_bind);
    g_test_add_func("/agent-confine/host-exec-hardlink",
                    test_host_exec_refuses_a_hardlinked_deny);
    g_test_add_func("/agent-confine/notice", test_notice);
    g_test_add_func("/agent-confine/broker-key-alone",
                    test_broker_key_is_bound_alone);
    g_test_add_func("/agent-confine/display-box-has-no-screen-directories",
                    test_display_box_has_no_screen_directories);
    g_test_add_func("/agent-confine/prepare-binds-the-screen-socket-alone",
                    test_prepare_binds_the_screen_socket_alone);
    g_test_add_func("/agent-confine/integration-real-box-dispose",
                    test_integration_real_box_dispose);
    g_test_add_func("/agent-confine/integration-real-box",
                    test_integration_real_box);

    return g_test_run();
}
