/*
 * test-agent-socket.c - An agent's own IPC socket, and nothing more
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #72: a bwrap-confined agent's box bound the operator's
 * daemon.sock read-write, so anything in it that could exec could send
 * any IPC verb as the operator -- answer its own policy ask, rewrite its
 * own rules and confinement, add a trigger, unblock anybody's task.
 *
 * These run a scratch daemon with one confined agent (`alpha`, behind a
 * stub bwrap, write=ask) and one unconfined (`beta`), both on the fake
 * libreclaw, and check four things:
 *
 *   a) every socket the box binds refuses the operator's verbs;
 *   b) the verbs clawtilla-mcp-server, the policy hook and the relays
 *      send still work there;
 *   c) alpha's socket cannot act as beta, whatever the payload says;
 *   d) the box clawt_agent_confine_build() produced binds no daemon.sock.
 *
 * (a) and (d) are read from the bwrap argv the daemon actually built, so
 * they say the same thing about the box the agent would really run in.
 * Hermetic: no real bubblewrap runs and the network is never opened.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <gio/gunixsocketaddress.h>
#include <string.h>
#include <sys/stat.h>

#include "clawt-test-util.h"

#include "core/clawt-daemon-private.h"
#include "core/daemon-matrix-verify.h"

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    gchar        *bin;          /* holds the stub bwrap */
    gchar        *saved_path;
    const gchar  *extra;        /* appended to the config, or NULL */
    ClawtDaemon  *daemon;
    GMainContext *context;
} Fixture;

static void
write_config(Fixture *fixture)
{
    g_autofree gchar *binary = g_build_filename(CLAWT_TEST_FIXTURES,
                                                "fake-libreclaw", NULL);
    g_autofree gchar *body = NULL;
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    /*
     * Everything pinned under the temporary directory, as in
     * test-daemon.c: the sockets, the state, the pods, the skills and
     * the workspaces, so nothing here reaches a real fleet.
     */
    body = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "  libreclaw_binary: \"%s\"\n"
        "agents:\n"
        "  - id: alpha\n"
        "    enabled: true\n"
        "    computer:\n"
        "      type: none\n"
        "    runtime:\n"
        "      confine: bwrap\n"
        "    policy:\n"
        "      rules: [\"write=ask\"]\n"
        "  - id: beta\n"
        "    enabled: true\n"
        "    computer:\n"
        "      type: none\n",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        fixture->dir, binary);

    if (fixture->extra != NULL)
        yaml = g_strconcat(body, fixture->extra, NULL);
    else
        yaml = g_steal_pointer(&body);

    g_file_set_contents(fixture->config_path, yaml, -1, &error);
    g_assert_no_error(error);
}

static void
fixture_setup(Fixture *fixture)
{
    g_autofree gchar *stub = NULL;
    g_autofree gchar *path = NULL;

    fixture->dir = g_dir_make_tmp("clawt-agentsock-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);
    fixture->bin = g_build_filename(fixture->dir, "bin", NULL);
    g_assert_cmpint(g_mkdir_with_parents(fixture->bin, 0700), ==, 0);

    /*
     * bubblewrap "installed": a stub first on PATH, which exits at once
     * when the runtime spawns it.  The box is read as the argv the
     * daemon built, never run.
     */
    stub = g_build_filename(fixture->bin, "bwrap", NULL);
    g_assert_true(g_file_set_contents(stub, "#!/bin/sh\nexit 0\n", -1,
                                      NULL));
    g_assert_cmpint(g_chmod(stub, 0755), ==, 0);

    /*
     * Not the runner's own agent id: ClawtClient puts CLAWTILLA_AGENT_ID
     * in every frame as acting_agent, and a suite run from inside an
     * agent's shell would otherwise be refused as that agent on alpha's
     * socket.  The test that wants it sets it itself.
     */
    g_unsetenv("CLAWTILLA_AGENT_ID");

    fixture->saved_path = g_strdup(g_getenv("PATH"));
    path = g_strdup_printf("%s:%s", fixture->bin,
                           fixture->saved_path != NULL ? fixture->saved_path
                                                       : "/usr/bin:/bin");
    g_setenv("PATH", path, TRUE);

    write_config(fixture);

    fixture->context = g_main_context_new();
    g_main_context_push_thread_default(fixture->context);
    fixture->daemon = clawt_daemon_new(fixture->config_path,
                                       fixture->context);
}

static void
fixture_teardown(Fixture *fixture)
{
    if (fixture->daemon != NULL) {
        clawt_daemon_stop(fixture->daemon);
        clawt_test_daemon_stopped();
        g_clear_object(&fixture->daemon);
    }

    /* Closing a listener finishes on the next iteration; see test-daemon.c. */
    while (g_main_context_iteration(fixture->context, FALSE))
        ;

    g_main_context_pop_thread_default(fixture->context);
    g_clear_pointer(&fixture->context, g_main_context_unref);

    if (fixture->saved_path != NULL)
        g_setenv("PATH", fixture->saved_path, TRUE);
    else
        g_unsetenv("PATH");

    clawt_test_remove_tree(fixture->dir);

    g_clear_pointer(&fixture->dir, g_free);
    g_clear_pointer(&fixture->config_path, g_free);
    g_clear_pointer(&fixture->bin, g_free);
    g_clear_pointer(&fixture->saved_path, g_free);
}

/* The daemon up, and both agents started through the daemon's own path. */
static void
start_fleet(Fixture *fixture)
{
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);

    g_assert_true(clawt_daemon_start_agent(fixture->daemon, "alpha",
                                           &error));
    g_assert_no_error(error);
    g_assert_true(clawt_daemon_start_agent(fixture->daemon, "beta",
                                           &error));
    g_assert_no_error(error);
}

static gchar *
operator_socket(Fixture *fixture)
{
    return g_build_filename(fixture->dir, "daemon.sock", NULL);
}

static gchar *
link_socket(Fixture *fixture)
{
    return g_build_filename(fixture->dir, "state", "agents.sock", NULL);
}

/* Where the daemon puts an agent's own socket: beside daemon.sock. */
static gchar *
agent_socket(Fixture *fixture, const gchar *agent_id)
{
    g_autofree gchar *name = g_strconcat(agent_id, ".sock", NULL);

    return g_build_filename(fixture->dir, "agent-sockets", name, NULL);
}

static gchar *
agent_token(Fixture *fixture, const gchar *agent_id)
{
    g_autofree gchar *path = g_build_filename(fixture->dir, "state",
                                              "agents", agent_id, "token",
                                              NULL);
    gchar *token = NULL;

    /*
     * Read once the render that minted it has landed: the daemon checks
     * the token it was handed then, not the file (VENTURE #421).
     */
    clawt_daemon_render_flush(fixture->daemon);
    g_assert_true(g_file_get_contents(path, &token, NULL, NULL));

    return g_strstrip(token);
}

/*
 * The bwrap argv the daemon built for @agent_id's box: the very sandbox
 * clawt_daemon_start_agent() handed its runtime, prepared as it would be
 * spawned.
 */
static GStrv
box_argv(Fixture *fixture, const gchar *agent_id)
{
    ClawtAgent *agent = clawt_agent_manager_get(
        clawt_daemon_get_agents(fixture->daemon), agent_id);
    ClawtAgentRuntime *runtime;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) env = NULL;
    GStrv argv = NULL;

    g_assert_nonnull(agent);
    runtime = clawt_agent_get_runtime(agent);
    g_assert_true(CLAWT_IS_PROCESS_RUNTIME(runtime));

    g_assert_true(clawt_process_runtime_prepare(
        CLAWT_PROCESS_RUNTIME(runtime), &argv, &env, &error));
    g_assert_no_error(error);
    g_assert_nonnull(argv);

    return argv;
}

/* Whether @path is bound into the box by any flag at all. */
static gboolean
argv_binds(GStrv argv, const gchar *path)
{
    guint i;

    for (i = 0; argv[i] != NULL; i++) {
        if (g_str_has_suffix(argv[i], "bind") &&
            g_str_has_prefix(argv[i], "--") &&
            argv[i + 1] != NULL && g_strcmp0(argv[i + 1], path) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Every unix socket the box binds, other than the link (which speaks
 * libreclaw's own protocol and authenticates with the agent's token at
 * hello; test-link.c is its test).  These are the IPC sockets a process
 * inside the box can dial.
 */
static GPtrArray *
box_ipc_sockets(Fixture *fixture, GStrv argv)
{
    GPtrArray *found = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *link = link_socket(fixture);
    guint i;

    for (i = 0; argv[i] != NULL; i++) {
        GStatBuf info;

        if (!g_str_has_suffix(argv[i], "bind") || argv[i + 1] == NULL)
            continue;

        if (g_strcmp0(argv[i + 1], link) == 0 ||
            g_stat(argv[i + 1], &info) != 0 || !S_ISSOCK(info.st_mode))
            continue;

        g_ptr_array_add(found, g_strdup(argv[i + 1]));
    }

    return found;
}

static ClawtClient *
connect_to(const gchar *path)
{
    g_autoptr(GError) error = NULL;
    ClawtClient *client = clawt_client_new(path);

    g_assert_true(clawt_client_connect(client, &error));
    g_assert_no_error(error);

    return client;
}

static JsonNode *
parse(const gchar *json)
{
    g_autoptr(JsonParser) parser = json_parser_new();

    g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));

    return json_node_copy(json_parser_get_root(parser));
}

/* One request; the reply, or NULL with @error set. */
static JsonNode *
ask(ClawtClient *client, const gchar *kind, const gchar *payload_json,
    GError **error)
{
    return clawt_client_request(client, kind,
                                payload_json != NULL ? parse(payload_json)
                                                     : NULL,
                                error);
}

/* The value at @key in alpha's config, as the operator socket reads it. */
static gchar *
alpha_restart_policy(Fixture *fixture)
{
    ClawtConfig *config = clawt_daemon_get_config(fixture->daemon);
    ClawtAgentConfig *alpha = clawt_config_get_agent(config, "alpha");

    return g_strdup(clawt_enum_to_nick(
        CLAWT_TYPE_RESTART_POLICY,
        clawt_agent_config_get_enum(alpha, "runtime.restart")));
}

/* ── d) the box ──────────────────────────────────────────────────── */

/*
 * The confined box binds its link and its own socket, and never the
 * operator's daemon.sock.  On 0b2bf57a it bound daemon.sock read-write
 * (clawt-daemon.c: sockets[] = { link_socket, ipc_socket }).
 */
static void
test_box_has_no_operator_socket(void)
{
    Fixture fixture = { 0 };
    g_auto(GStrv) argv = NULL;
    g_autofree gchar *daemon_sock = NULL;
    g_autofree gchar *own = NULL;
    g_autofree gchar *link = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    argv = box_argv(&fixture, "alpha");
    daemon_sock = operator_socket(&fixture);
    own = agent_socket(&fixture, "alpha");
    link = link_socket(&fixture);

    g_assert_true(g_file_test(daemon_sock, G_FILE_TEST_EXISTS));
    g_assert_false(argv_binds(argv, daemon_sock));

    g_assert_true(argv_binds(argv, link));
    g_assert_true(argv_binds(argv, own));

    /* And nobody else's: beta's socket exists, and is not in alpha's box. */
    {
        g_autofree gchar *theirs = agent_socket(&fixture, "beta");

        g_assert_true(g_file_test(theirs, G_FILE_TEST_EXISTS));
        g_assert_false(argv_binds(argv, theirs));
    }

    fixture_teardown(&fixture);
}

/* ── a) the operator's verbs, from inside the box ────────────────── */

/*
 * From every IPC socket the box can dial, the operator's verbs are
 * refused -- by name, as a permission error, and without doing anything.
 * On 0b2bf57a the box's one IPC socket was daemon.sock, where agent.set
 * succeeded and changed alpha's own runtime.restart.
 */
static void
test_box_refuses_operator_verbs(void)
{
    static const struct {
        const gchar *kind;
        const gchar *payload;
    } operator_verbs[] = {
        { "agent.set",
          "{\"agent\":\"alpha\",\"key\":\"runtime.restart\","
          "\"value\":\"always\"}" },
        { "decision.answer",
          "{\"id\":\"policy-1\",\"answer\":\"approve\"}" },
        { "trigger.add",
          "{\"id\":\"t1\",\"agent\":\"alpha\",\"forge\":\"github\","
          "\"events\":[\"push\"]}" },
        { "task.unblock", "{\"id\":\"task-1\"}" },
        { "computer.exec",
          "{\"agent\":\"alpha\",\"argv\":[\"true\"]}" },
        { "control.subscribe", NULL },
        { "device.redeem", "{\"code\":\"123456\"}" },
        { "agent.restart", "{\"agent\":\"alpha\"}" },
        { "agent.stop", "{\"agent\":\"beta\"}" },
        { "task.cancel", "{\"id\":\"task-1\"}" },

        /* Nobody's voice is an agent's to listen to, start or cut off. */
        { "call.start", "{\"agent\":\"alpha\"}" },
        { "call.status", NULL },
        { "call.hangup", "{\"call\":\"call-1\"}" },
        { "call.mute", "{\"call\":\"call-1\",\"on\":true}" },
        { "call.check", NULL },
        { "routine.add",
          "{\"agent\":\"alpha\",\"id\":\"r1\",\"cron\":\"* * * * *\","
          "\"prompt\":\"x\"}" },

        /*
         * Matrix device verification is the operator's alone (VENTURE
         * #476): an agent neither starts one nor bootstraps its own
         * cross-signing, nor reads where its recovery key is kept.
         */
        { "matrix.verify.start",
          "{\"agent\":\"alpha\",\"user\":\"@zach:example.org\"}" },
        { "matrix.verify.bootstrap",
          "{\"agent\":\"alpha\",\"password\":\"x\"}" },
        { "matrix.verify.status", "{\"agent\":\"alpha\"}" },

        /*
         * Reads, refused because a reply can carry a secret or another
         * agent's conversations (Zach's decision ba0011f1: agents may
         * read fleet state, never secrets).
         */
        { "config.show", NULL },
        { "agent.show", "{\"agent\":\"beta\"}" },
        { "connector.list", NULL },
        { "room.history", "{\"room\":\"dm:beta\"}" },
        { "room.list", NULL },
        { "event.list", NULL },
        { "mailbox.list", "{\"agent\":\"beta\"}" }
    };
    Fixture fixture = { 0 };
    g_auto(GStrv) argv = NULL;
    g_autoptr(GPtrArray) sockets = NULL;
    g_autofree gchar *before = NULL;
    g_autofree gchar *after = NULL;
    guint i;
    guint j;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    argv = box_argv(&fixture, "alpha");
    sockets = box_ipc_sockets(&fixture, argv);

    /* The box has to be able to reach the daemon at all, or (b) fails. */
    g_assert_cmpuint(sockets->len, >=, 1);

    before = alpha_restart_policy(&fixture);

    for (i = 0; i < sockets->len; i++) {
        g_autoptr(ClawtClient) client =
            connect_to(g_ptr_array_index(sockets, i));

        for (j = 0; j < G_N_ELEMENTS(operator_verbs); j++) {
            g_autoptr(GError) error = NULL;
            g_autoptr(JsonNode) reply = ask(client, operator_verbs[j].kind,
                                            operator_verbs[j].payload,
                                            &error);

            if (reply != NULL || error == NULL ||
                !g_error_matches(error, CLAWT_ERROR,
                                 CLAWT_ERROR_PERMISSION_DENIED))
                g_test_message("%s on %s: %s",
                               operator_verbs[j].kind,
                               (const gchar *)g_ptr_array_index(sockets, i),
                               error != NULL ? error->message
                                             : "served");

            g_assert_null(reply);
            g_assert_error(error, CLAWT_ERROR,
                           CLAWT_ERROR_PERMISSION_DENIED);
            g_assert_nonnull(strstr(error->message,
                                    operator_verbs[j].kind));
        }
    }

    /* Nothing was done: the refused agent.set changed nothing. */
    after = alpha_restart_policy(&fixture);
    g_assert_cmpstr(before, ==, after);

    fixture_teardown(&fixture);
}

/* ── b) what the agent's own clients send ────────────────────────── */

/*
 * What clawtilla-mcp-server, the policy hook and the relays send, over
 * the agent's own socket, exactly as they send it.  The mcp-server's
 * tool.rpc with the token; the same without `agent` at all, which the
 * connection supplies; the hook's policy.check, which with write=ask is
 * deferred to a person and so is answered here only by being queued.
 */
static void
test_agent_verbs_are_served(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *token = NULL;
    g_autofree gchar *with_agent = NULL;
    g_autofree gchar *without_agent = NULL;
    g_autoptr(ClawtClient) client = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    own = agent_socket(&fixture, "alpha");
    token = agent_token(&fixture, "alpha");
    client = connect_to(own);

    with_agent = g_strdup_printf(
        "{\"agent\":\"alpha\",\"token\":\"%s\",\"request\":"
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
        token);
    without_agent = g_strdup_printf(
        "{\"token\":\"%s\",\"request\":"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}}",
        token);

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(client, "tool.rpc", with_agent,
                                        &error);
        JsonObject *response;

        g_assert_no_error(error);
        g_assert_nonnull(reply);
        response = json_object_get_object_member(json_node_get_object(reply),
                                                 "response");
        g_assert_true(json_object_has_member(response, "result"));
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(client, "tool.rpc", without_agent,
                                        &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    /* A read is allowed outright by the rules: answered at once. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            client, "policy.check",
            "{\"agent\":\"alpha\",\"tool\":\"Read\",\"summary\":\"Read x\"}",
            &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
        g_assert_true(json_object_get_boolean_member(
            json_node_get_object(reply), "allowed"));
    }

    /*
     * The relays' policy.check carries no token, and the connection
     * says who it is: still answered.
     */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            client, "policy.check",
            "{\"tool\":\"Grep\",\"class\":\"read\"}", &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    /*
     * Fleet state, read as the operator would read it (Zach's decision
     * ba0011f1): the roster and the task list.
     */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(client, "agent.list", NULL, &error);
        JsonArray *agents;

        g_assert_no_error(error);
        g_assert_nonnull(reply);
        agents = json_object_get_array_member(json_node_get_object(reply),
                                              "agents");
        g_assert_cmpuint(json_array_get_length(agents), ==, 2);
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(client, "task.list", NULL, &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    /* A relay may only speak for connectors its agent holds. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            client, "connector.tools_seen",
            "{\"name\":\"somebody-elses\",\"tools\":3}", &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    }

    fixture_teardown(&fixture);
}

/*
 * The files the agent's CLI is handed point its clients at its own
 * socket: the .mcp.json the CLI starts clawtilla-mcp-server from, and
 * the hook settings that run `clawtilla policy-hook`.
 */
static void
test_rendered_clients_dial_the_agent_socket(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *mcp_path = NULL;
    g_autofree gchar *mcp = NULL;
    g_autofree gchar *hook_path = NULL;
    g_autofree gchar *hook = NULL;
    g_autofree gchar *own = NULL;
    g_autofree gchar *daemon_sock = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    own = agent_socket(&fixture, "alpha");
    daemon_sock = operator_socket(&fixture);

    mcp_path = g_build_filename(fixture.dir, "agents", "alpha", ".mcp.json",
                                NULL);
    g_assert_true(g_file_get_contents(mcp_path, &mcp, NULL, NULL));
    g_assert_nonnull(strstr(mcp, own));
    g_assert_null(strstr(mcp, daemon_sock));

    hook_path = g_build_filename(fixture.dir, "state", "agents", "alpha",
                                 "claude-settings.json", NULL);
    g_assert_true(g_file_get_contents(hook_path, &hook, NULL, NULL));
    g_assert_nonnull(strstr(hook, own));
    g_assert_null(strstr(hook, daemon_sock));

    fixture_teardown(&fixture);
}

/* ── c) one agent cannot be another ──────────────────────────────── */

/*
 * alpha's socket acts as alpha only.  Naming beta in the payload is
 * refused -- with beta's own token too, so a token is not a way round it
 * -- and so is alpha's token on beta's socket, where the connection is
 * beta and the token does not match.
 */
static void
test_one_agent_cannot_act_as_another(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *alpha_sock = NULL;
    g_autofree gchar *beta_sock = NULL;
    g_autofree gchar *alpha_token = NULL;
    g_autofree gchar *beta_token = NULL;
    g_autofree gchar *as_beta = NULL;
    g_autofree gchar *alphas_token_on_beta = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    g_autoptr(ClawtClient) beta = NULL;
    static const gchar *naming_beta[] = {
        "policy.check", "computer.desktop", "computer.control",
        "connector.app", "connector.result_trimmed"
    };
    guint i;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    alpha_sock = agent_socket(&fixture, "alpha");
    beta_sock = agent_socket(&fixture, "beta");
    alpha_token = agent_token(&fixture, "alpha");
    beta_token = agent_token(&fixture, "beta");
    alpha = connect_to(alpha_sock);
    beta = connect_to(beta_sock);

    as_beta = g_strdup_printf(
        "{\"agent\":\"beta\",\"token\":\"%s\",\"request\":"
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
        beta_token);

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, "tool.rpc", as_beta, &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
    }

    for (i = 0; i < G_N_ELEMENTS(naming_beta); i++) {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            alpha, naming_beta[i],
            "{\"agent\":\"beta\",\"tool\":\"Bash\",\"name\":\"x\"}",
            &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
    }

    /* Not a string is not an agent id either. */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            alpha, "policy.check", "{\"agent\":[\"alpha\"],\"tool\":\"Read\"}",
            &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
    }

    /* beta's socket with alpha's token: the connection is beta. */
    alphas_token_on_beta = g_strdup_printf(
        "{\"token\":\"%s\",\"request\":"
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
        alpha_token);

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(beta, "tool.rpc",
                                        alphas_token_on_beta, &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
    }

    fixture_teardown(&fixture);
}

/*
 * The frame's `acting_agent` (the CLI sets it from CLAWTILLA_AGENT_ID)
 * says who a save is credited to.  On alpha's socket a frame naming beta
 * is refused before anything runs -- a read and an act alike -- so it is
 * never credited to beta; naming alpha, or nobody, is served.  On the
 * head before this, the frame was served and the daemon credited beta.
 */
static void
test_acting_agent_is_the_connection(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *token = NULL;
    g_autofree gchar *call = NULL;
    g_autofree gchar *saved = g_strdup(g_getenv("CLAWTILLA_AGENT_ID"));
    g_autoptr(ClawtClient) client = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    own = agent_socket(&fixture, "alpha");
    token = agent_token(&fixture, "alpha");
    client = connect_to(own);
    call = g_strdup_printf(
        "{\"token\":\"%s\",\"request\":"
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
        token);

    /* As a CLI run with beta's id in its environment would send it. */
    g_setenv("CLAWTILLA_AGENT_ID", "beta", TRUE);

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(client, "agent.list", NULL, &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
        g_assert_nonnull(strstr(error->message, "acting_agent"));
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(client, "tool.rpc", call, &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
    }

    /* Naming the connection's own agent is served. */
    g_setenv("CLAWTILLA_AGENT_ID", "alpha", TRUE);

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(client, "tool.rpc", call, &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    if (saved != NULL)
        g_setenv("CLAWTILLA_AGENT_ID", saved, TRUE);
    else
        g_unsetenv("CLAWTILLA_AGENT_ID");

    fixture_teardown(&fixture);
}

/* ── The socket itself ───────────────────────────────────────────── */

/*
 * 0600 in a 0700 directory, gone when the agent stops and when the
 * daemon does, and a stale one a crashed daemon left is cleared at the
 * next start.  The operator socket is unchanged throughout: agent.set
 * still works there.
 */
static void
test_socket_lifecycle(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *stale = NULL;
    g_autofree gchar *daemon_sock = NULL;
    GStatBuf info;

    fixture_setup(&fixture);

    /* A stale socket, as a daemon killed with -9 leaves one. */
    dir = g_build_filename(fixture.dir, "agent-sockets", NULL);
    stale = g_build_filename(dir, "ghost.sock", NULL);
    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    {
        g_autoptr(GSocket) socket = g_socket_new(G_SOCKET_FAMILY_UNIX,
                                                 G_SOCKET_TYPE_STREAM,
                                                 G_SOCKET_PROTOCOL_DEFAULT,
                                                 NULL);
        g_autoptr(GSocketAddress) address = g_unix_socket_address_new(stale);

        g_assert_nonnull(socket);
        g_assert_true(g_socket_bind(socket, address, FALSE, NULL));
        g_socket_close(socket, NULL);
    }
    g_assert_true(g_file_test(stale, G_FILE_TEST_EXISTS));

    start_fleet(&fixture);
    g_assert_false(g_file_test(stale, G_FILE_TEST_EXISTS));

    own = agent_socket(&fixture, "alpha");
    g_assert_cmpint(g_stat(own, &info), ==, 0);
    g_assert_true(S_ISSOCK(info.st_mode));
    g_assert_cmpint(info.st_mode & 0777, ==, 0600);
    g_assert_cmpint(g_stat(dir, &info), ==, 0);
    g_assert_cmpint(info.st_mode & 0777, ==, 0700);

    /* The operator socket still serves the operator. */
    daemon_sock = operator_socket(&fixture);
    {
        g_autoptr(ClawtClient) operator = connect_to(daemon_sock);
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            operator, "agent.set",
            "{\"agent\":\"beta\",\"key\":\"runtime.restart\","
            "\"value\":\"always\"}", &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    clawt_daemon_stop_agent(fixture.daemon, "alpha", FALSE);
    g_assert_false(g_file_test(own, G_FILE_TEST_EXISTS));

    /* Back with the next start, and gone with the daemon. */
    {
        g_autoptr(GError) error = NULL;

        g_assert_true(clawt_daemon_start_agent(fixture.daemon, "alpha",
                                               &error));
        g_assert_no_error(error);
    }
    g_assert_true(g_file_test(own, G_FILE_TEST_EXISTS));

    clawt_daemon_stop(fixture.daemon);
    clawt_test_daemon_stopped();
    g_assert_false(g_file_test(own, G_FILE_TEST_EXISTS));

    fixture_teardown(&fixture);
}

/*
 * routine.list on the agent socket used to copy every routine's `when`,
 * and that tree is the command, the script, the crispy source and the
 * URL.  Alpha may see its own tree and beta's schedule.  It may not see
 * beta's tree.  The operator socket still has both.
 */
static const gchar WHEN_ROUTINES[] =
    "routines:\n"
    "  - id: alpha-watch\n"
    "    agent: alpha\n"
    "    instructions: \"Watch alpha.\"\n"
    "    kind: conditional\n"
    "    every: 1m\n"
    "    when:\n"
    "      kind: command\n"
    "      command: \"alpha-secret-cmd\"\n"
    "      expect_exit: 0\n"
    "  - id: beta-watch\n"
    "    agent: beta\n"
    "    instructions: \"Watch beta.\"\n"
    "    kind: conditional\n"
    "    every: 1m\n"
    "    when:\n"
    "      kind: command\n"
    "      command: \"beta-secret-cmd\"\n"
    "      expect_exit: 0\n";

static JsonObject *
listed_routine(JsonNode *reply, const gchar *id)
{
    JsonArray *routines;
    guint i;

    g_assert_nonnull(reply);
    g_assert_true(JSON_NODE_HOLDS_OBJECT(reply));
    routines = json_object_get_array_member(json_node_get_object(reply),
                                            "routines");
    g_assert_nonnull(routines);

    for (i = 0; i < json_array_get_length(routines); i++) {
        JsonObject *one = json_array_get_object_element(routines, i);

        if (g_strcmp0(json_object_get_string_member(one, "id"), id) == 0)
            return one;
    }

    return NULL;
}

static gchar *
reply_text(JsonNode *reply)
{
    g_autoptr(JsonGenerator) generator = json_generator_new();

    json_generator_set_root(generator, reply);

    return json_generator_to_data(generator, NULL);
}

static void
test_routine_list_hides_another_agents_when(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *operator_path = NULL;
    g_autofree gchar *alpha_path = NULL;
    g_autofree gchar *beta_path = NULL;
    g_autoptr(ClawtClient) operator = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    g_autoptr(ClawtClient) beta = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) as_operator = NULL;
    g_autoptr(JsonNode) as_alpha = NULL;
    g_autoptr(JsonNode) as_beta = NULL;
    g_autofree gchar *operator_text = NULL;
    g_autofree gchar *alpha_text = NULL;
    g_autofree gchar *beta_text = NULL;
    JsonObject *row;

    fixture.extra = WHEN_ROUTINES;
    fixture_setup(&fixture);
    start_fleet(&fixture);

    operator_path = operator_socket(&fixture);
    alpha_path = agent_socket(&fixture, "alpha");
    beta_path = agent_socket(&fixture, "beta");
    operator = connect_to(operator_path);
    alpha = connect_to(alpha_path);
    beta = connect_to(beta_path);

    as_operator = ask(operator, "routine.list", NULL, &error);
    g_assert_no_error(error);
    as_alpha = ask(alpha, "routine.list", NULL, &error);
    g_assert_no_error(error);
    as_beta = ask(beta, "routine.list", NULL, &error);
    g_assert_no_error(error);

    operator_text = reply_text(as_operator);
    alpha_text = reply_text(as_alpha);
    beta_text = reply_text(as_beta);

    g_assert_nonnull(strstr(operator_text, "alpha-secret-cmd"));
    g_assert_nonnull(strstr(operator_text, "beta-secret-cmd"));

    row = listed_routine(as_alpha, "alpha-watch");
    g_assert_nonnull(row);
    g_assert_true(json_object_has_member(row, "when"));
    row = listed_routine(as_alpha, "beta-watch");
    g_assert_nonnull(row);
    g_assert_false(json_object_has_member(row, "when"));
    g_assert_nonnull(strstr(alpha_text, "alpha-secret-cmd"));
    g_assert_null(strstr(alpha_text, "beta-secret-cmd"));

    row = listed_routine(as_beta, "beta-watch");
    g_assert_nonnull(row);
    g_assert_true(json_object_has_member(row, "when"));
    row = listed_routine(as_beta, "alpha-watch");
    g_assert_nonnull(row);
    g_assert_false(json_object_has_member(row, "when"));
    g_assert_nonnull(strstr(beta_text, "beta-secret-cmd"));
    g_assert_null(strstr(beta_text, "alpha-secret-cmd"));

    fixture_teardown(&fixture);
}

/*
 * A Matrix verification card shows a short authentication string while
 * the operator compares it, so no agent reads one (VENTURE #476, round
 * 2): every verb an agent's socket serves is asked, and no answer names
 * a card, its emoji or its numbers -- while the operator's decision.list
 * still has both cards.
 */
static void
inject_card(Fixture *fixture, const gchar *agent_id)
{
    g_autoptr(JsonParser) parser = json_parser_new();

    g_assert_true(json_parser_load_from_data(parser,
        "{\"id\":\"0f3c1d2e-aaaa-bbbb-cccc-000000000009\",\"state\":\"sas\","
        "\"other_user\":\"@zach:example.org\",\"other_device\":\"DEVXYZ\","
        "\"we_started\":false,"
        "\"emoji\":[{\"symbol\":\"\\ud83d\\udc36\",\"name\":\"Zebrafinch\"},"
        "{\"symbol\":\"\\ud83d\\udc31\",\"name\":\"Zebrafinch\"},"
        "{\"symbol\":\"\\ud83e\\udd81\",\"name\":\"Zebrafinch\"},"
        "{\"symbol\":\"\\ud83d\\udc0e\",\"name\":\"Zebrafinch\"},"
        "{\"symbol\":\"\\ud83e\\udd84\",\"name\":\"Zebrafinch\"},"
        "{\"symbol\":\"\\ud83d\\udc37\",\"name\":\"Zebrafinch\"},"
        "{\"symbol\":\"\\ud83d\\udc18\",\"name\":\"Zebrafinch\"}],"
        "\"decimals\":[4321,8765,9012]}", -1, NULL));
    clawt_daemon_on_matrix_verification(NULL, agent_id,
        json_node_get_object(json_parser_get_root(parser)),
        fixture->daemon);
}

static void
assert_no_card(const gchar *verb, const gchar *text)
{
    if (text == NULL)
        return;

    if (strstr(text, "mxv-") != NULL || strstr(text, "Zebrafinch") != NULL ||
        strstr(text, "4321") != NULL || strstr(text, "DEVXYZ") != NULL)
        g_error("%s on an agent socket showed a verification card: %s",
                verb, text);
}

static void
on_policy_reply(gboolean allowed, const gchar *refusal, gpointer data)
{
    (void)allowed;
    (void)refusal;
    (void)data;
}

/*
 * More open questions than one answer holds: what did not fit is counted.
 * They were left out without a word.
 */
static void
test_open_decisions_past_one_frame(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *path = NULL;
    g_autofree gchar *big = g_strnfill(600 * 1024, 'x');
    g_autoptr(ClawtClient) operator = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autoptr(GError) error = NULL;
    GLogLevelFlags fatal;
    JsonObject *root;
    guint shown;
    guint i;

    fixture_setup(&fixture);
    start_fleet(&fixture);
    for (i = 0; i < 20; i++) {
        g_autofree gchar *text = g_strdup_printf("Bash call-%u %s", i, big);

        clawt_daemon_policy_request(fixture.daemon, "alpha", "Bash",
            CLAWT_ACTION_EXEC, CLAWT_POLICY_ASK, "exec=ask", text,
            on_policy_reply, NULL);
    }

    path = operator_socket(&fixture);
    operator = connect_to(path);
    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    reply = ask(operator, "decision.list", NULL, &error);
    g_log_set_always_fatal(fatal);
    g_assert_no_error(error);
    root = json_node_get_object(reply);
    shown = json_array_get_length(
        json_object_get_array_member(root, "decisions"));
    g_test_message("%u shown", shown);
    g_assert_cmpuint(shown, >, 0);
    g_assert_cmpuint(shown, <, 20);
    g_assert_cmpint(json_object_get_int_member(root, "open"), ==, 20);
    g_assert_cmpint(json_object_get_int_member(root, "open_left_out"), ==,
                    20 - shown);

    g_clear_object(&operator);
    fixture_teardown(&fixture);
}

/*
 * An agent's decision.list has the calls it asked about itself and no
 * other agent's, counted the same way; and what a card masks is nobody's
 * but the operator's, its own asker included (#1034).
 */
static void
test_agent_reads_its_own_decisions(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *operator_path = NULL;
    g_autofree gchar *alpha_path = NULL;
    g_autofree gchar *mine = NULL;
    g_autofree gchar *ask_for = NULL;
    g_autoptr(ClawtClient) operator = NULL;
    g_autoptr(ClawtClient) alpha = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);
    clawt_daemon_policy_request_masked(fixture.daemon, "alpha", "Bash",
        CLAWT_ACTION_EXEC, CLAWT_POLICY_ASK, "exec=ask",
        "Bash alphas-call [REDACTED]", "Bash alphas-call hunter2x",
        on_policy_reply, NULL);
    clawt_daemon_policy_request_masked(fixture.daemon, "beta", "Bash",
        CLAWT_ACTION_EXEC, CLAWT_POLICY_ASK, "exec=ask",
        "Bash betas-call [REDACTED]", "Bash betas-call hunter2x",
        on_policy_reply, NULL);

    operator_path = operator_socket(&fixture);
    alpha_path = agent_socket(&fixture, "alpha");
    operator = connect_to(operator_path);
    alpha = connect_to(alpha_path);

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, "decision.list", NULL, &error);
        g_autofree gchar *text = NULL;
        JsonArray *list;

        g_assert_no_error(error);
        text = reply_text(reply);
        g_assert_nonnull(strstr(text, "alphas-call"));
        g_assert_null(strstr(text, "betas-call"));
        g_assert_null(strstr(text, "hunter2x"));
        g_assert_cmpint(json_object_get_int_member(
            json_node_get_object(reply), "open"), ==, 1);
        list = json_object_get_array_member(json_node_get_object(reply),
                                            "decisions");
        g_assert_cmpuint(json_array_get_length(list), ==, 1);
        mine = g_strdup(json_object_get_string_member(
            json_array_get_object_element(list, 0), "id"));
        ask_for = g_strdup_printf("{\"decision\":\"%s\"}", mine);
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, "decision.reveal",
            ask_for, &error);

        g_assert_null(reply);
        g_assert_nonnull(error);
        g_test_message("%s", error->message);
        g_assert_null(strstr(error->message, "hunter2x"));
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) all = ask(operator, "decision.list", NULL,
                                      &error);
        g_autoptr(JsonNode) reply = NULL;
        g_autofree gchar *text = NULL;

        g_assert_no_error(error);
        text = reply_text(all);
        g_assert_nonnull(strstr(text, "betas-call"));
        g_assert_null(strstr(text, "hunter2x"));
        reply = ask(operator, "decision.reveal",
                    ask_for, &error);
        g_assert_no_error(error);
        g_assert_cmpstr(json_object_get_string_member(
            json_node_get_object(reply), "text"), ==,
            "Bash alphas-call hunter2x");
    }

    g_clear_object(&alpha);
    g_clear_object(&operator);
    fixture_teardown(&fixture);
}

static void
test_agent_reads_no_verification_card(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *operator_path = NULL;
    g_autofree gchar *alpha_path = NULL;
    g_autoptr(ClawtClient) operator = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    guint i;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    inject_card(&fixture, "alpha");
    inject_card(&fixture, "beta");

    operator_path = operator_socket(&fixture);
    alpha_path = agent_socket(&fixture, "alpha");
    operator = connect_to(operator_path);
    alpha = connect_to(alpha_path);

    /* the operator sees both, and counts them */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(operator, "decision.list", NULL,
                                        &error);
        g_autofree gchar *text = NULL;

        g_assert_no_error(error);
        text = reply_text(reply);
        g_assert_cmpuint(clawt_test_count_substrings(text, "\"mxv-"), ==, 2);
        g_assert_nonnull(strstr(text, "Zebrafinch"));
        g_assert_cmpint(json_object_get_int_member(
            json_node_get_object(reply), "open"), >=, 2);
    }

    /* the agent's decision.list: none, and none counted */
    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, "decision.list", NULL, &error);
        g_autofree gchar *text = NULL;

        g_assert_no_error(error);
        text = reply_text(reply);
        assert_no_card("decision.list", text);
        g_assert_cmpint(json_object_get_int_member(
            json_node_get_object(reply), "open"), ==, 0);
    }

    /* and nothing else an agent may ask shows one either */
    for (i = 0; clawt_daemon_agent_verb_nth(i) != NULL; i++) {
        const gchar *verb = clawt_daemon_agent_verb_nth(i);
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = NULL;
        g_autofree gchar *text = NULL;

        /* the ones that act, not read, are covered by their own tests */
        if (g_strcmp0(verb, "tool.rpc") == 0 ||
            g_strcmp0(verb, "policy.check") == 0 ||
            g_strcmp0(verb, "view.rpc") == 0 ||
            g_str_has_prefix(verb, "connector.") ||
            g_str_has_prefix(verb, "computer.") ||
            g_str_has_prefix(verb, "rehearsal."))
            continue;

        reply = ask(alpha, verb, NULL, &error);
        text = (reply != NULL) ? reply_text(reply) : NULL;
        assert_no_card(verb, text);
        if (error != NULL)
            assert_no_card(verb, error->message);
    }

    fixture_teardown(&fixture);
}

/* alpha's tool.rpc and policy.check, as turns in @room. */
static void
ask_in_room(ClawtClient *client, const gchar *token, const gchar *room,
            gboolean served)
{
    g_autofree gchar *rpc = g_strdup_printf(
        "{\"token\":\"%s\",\"room\":\"%s\",\"request\":"
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
        token, room);
    g_autofree gchar *check = g_strdup_printf(
        "{\"tool\":\"Grep\",\"class\":\"read\",\"room\":\"%s\"}",
        room);
    const gchar *verbs[] = { "tool.rpc", "policy.check" };
    const gchar *payloads[] = { rpc, check };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(verbs); i++) {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(client, verbs[i], payloads[i],
                                        &error);

        if (served) {
            g_assert_no_error(error);
            g_assert_nonnull(reply);
        } else {
            g_assert_null(reply);
            g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
        }
    }
}

/*
 * An id of a kind the daemon derives, for a room it has not made yet,
 * is refused even for an act (VENTURE #87): naming it would plant it.
 */
static void
test_unknown_derived_room_is_refused(void)
{
    static const gchar *rooms[] = {
        "dm:beta:user", "routine:nightly", "trigger:push", "task:task-x",
        "inbox:mail", "skill-test:tidy", "incidents:+fleet"
    };
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *token = NULL;
    g_autoptr(ClawtClient) client = NULL;
    guint i;

    fixture_setup(&fixture);
    start_fleet(&fixture);
    own = agent_socket(&fixture, "alpha");
    token = agent_token(&fixture, "alpha");
    client = connect_to(own);

    for (i = 0; i < G_N_ELEMENTS(rooms); i++) {
        g_assert_null(clawt_room_manager_get(
            clawt_daemon_get_rooms(fixture.daemon), rooms[i]));
        ask_in_room(client, token, rooms[i], FALSE);
    }

    fixture_teardown(&fixture);
}

/* A channel of libreclaw's own is still served for an act. */
static void
test_unknown_channel_room_is_served(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *token = NULL;
    g_autoptr(ClawtClient) client = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);
    own = agent_socket(&fixture, "alpha");
    token = agent_token(&fixture, "alpha");
    client = connect_to(own);

    ask_in_room(client, token, "!abc123:matrix.example", TRUE);
    ask_in_room(client, token, "console", TRUE);

    fixture_teardown(&fixture);
}

/*
 * Owners for rooms nothing has made: a fresh daemon with the
 * configuration loaded is what a turn redelivered straight after a
 * restart finds.
 */
static const gchar OWNED_ROOMS[] =
    "routines:\n"
    "  - id: alpha-brief\n"
    "    agent: alpha\n"
    "    instructions: \"Brief.\"\n"
    "    isolate: true\n"
    "    every: 1h\n"
    "triggers:\n"
    "  - id: alpha-hook\n"
    "    agent: alpha\n"
    "    isolate: true\n"
    "    instructions: 'Go'\n"
    "  - id: shared-hook\n"
    "    agent: beta\n"
    "    agents: [alpha]\n"
    "    isolate: true\n"
    "    instructions: 'Go'\n";

static const gchar *const alphas_rooms[] = {
    "routine:alpha-brief", "trigger:alpha-hook",
    "trigger:shared-hook:alpha", "inbox:alpha:work"
};

#define SCRATCH_ID "skill-test-0000beef"

/* The skill under test, in the library before the daemon reads it. */
static void
write_tidy_skill(Fixture *fixture)
{
    g_autofree gchar *dir = g_build_filename(fixture->dir, "skills", "tidy",
                                             NULL);
    g_autofree gchar *file = g_build_filename(dir, "SKILL.md", NULL);

    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(
        file, "---\nname: tidy\ndescription: Tidy up\n---\n\nTidy.\n",
        -1, NULL));
}

/* A scratch agent testing the skill `tidy`, made as a test run makes one. */
static void
start_scratch(Fixture *fixture)
{
    g_autofree gchar *workspace = g_build_filename(fixture->dir, "scratch",
                                                   NULL);
    g_autoptr(GError) error = NULL;

    g_assert_cmpint(g_mkdir_with_parents(workspace, 0700), ==, 0);
    g_assert_nonnull(clawt_config_add_scratch_agent(
        clawt_daemon_get_config(fixture->daemon), SCRATCH_ID, "beta",
        "tidy", workspace, &error));
    g_assert_no_error(error);
    clawt_agent_manager_load(clawt_daemon_get_agents(fixture->daemon), NULL);
    g_assert_true(clawt_daemon_start_agent(fixture->daemon, SCRATCH_ID,
                                           &error));
    g_assert_no_error(error);
}

/* @agent_id's socket names @room, which the daemon has not made. */
static void
ask_as(Fixture *fixture, const gchar *agent_id, const gchar *room,
       gboolean served)
{
    g_autofree gchar *path = agent_socket(fixture, agent_id);
    g_autofree gchar *token = agent_token(fixture, agent_id);
    g_autoptr(ClawtClient) client = connect_to(path);

    g_assert_null(clawt_room_manager_get(
        clawt_daemon_get_rooms(fixture->daemon), room));
    ask_in_room(client, token, room, served);
}

/* An agent's own not-yet-made rooms are served to it. */
static void
test_own_unmade_rooms_are_served(void)
{
    Fixture fixture = { 0 };
    guint i;

    fixture.extra = OWNED_ROOMS;
    fixture_setup(&fixture);
    write_tidy_skill(&fixture);
    start_fleet(&fixture);
    start_scratch(&fixture);

    for (i = 0; i < G_N_ELEMENTS(alphas_rooms); i++)
        ask_as(&fixture, "alpha", alphas_rooms[i], TRUE);

    ask_as(&fixture, "beta", "trigger:shared-hook", TRUE);
    ask_as(&fixture, SCRATCH_ID, "skill-test:tidy", TRUE);

    fixture_teardown(&fixture);
}

/* The same ids are refused to everybody else. */
static void
test_anothers_unmade_rooms_are_refused(void)
{
    Fixture fixture = { 0 };
    guint i;

    fixture.extra = OWNED_ROOMS;
    fixture_setup(&fixture);
    write_tidy_skill(&fixture);
    start_fleet(&fixture);
    start_scratch(&fixture);

    for (i = 0; i < G_N_ELEMENTS(alphas_rooms); i++)
        ask_as(&fixture, "beta", alphas_rooms[i], FALSE);

    ask_as(&fixture, "alpha", "trigger:shared-hook", FALSE);
    ask_as(&fixture, "alpha", "skill-test:tidy", FALSE);
    ask_as(&fixture, "beta", "skill-test:tidy", FALSE);
    ask_as(&fixture, SCRATCH_ID, "skill-test:other", FALSE);

    fixture_teardown(&fixture);
}

/* A linked fleet's rooms are the daemon's to make as well. */
static void
test_unknown_federation_room_is_refused(void)
{
    Fixture fixture = { 0 };

    fixture_setup(&fixture);
    start_fleet(&fixture);

    ask_as(&fixture, "alpha", "fed:peer:beta:remote", FALSE);
    ask_as(&fixture, "alpha", "fedroom:peer:ops", FALSE);

    fixture_teardown(&fixture);
}

/*
 * VENTURE #973, through the daemon's own start, rename and removal: the
 * box has the agent's copy of its login, a token refreshed in it reaches
 * the live one, and the copy follows the agent and goes with it.
 */
static void
test_confined_login_through_the_daemon(void)
{
    Fixture fixture = { 0 };
    g_autoptr(ClawtClient) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) stopped = NULL;
    g_autoptr(JsonNode) renamed = NULL;
    g_autoptr(JsonNode) removed = NULL;
    g_autofree gchar *base = g_dir_make_tmp("clawt-agentlogin-XXXXXX", NULL);
    g_autofree gchar *live = clawt_canonicalize_missing(base);
    g_autofree gchar *credential = g_build_filename(live,
                                                    ".credentials.json",
                                                    NULL);
    g_autofree gchar *extra = NULL;
    g_autofree gchar *mine = NULL;
    g_autofree gchar *copy = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *operator_path = NULL;
    g_autofree gchar *old_root = NULL;
    g_autofree gchar *new_root = NULL;
    g_auto(GStrv) argv = NULL;

    g_assert_true(g_file_set_contents(
        credential, "{\"claudeAiOauth\":{\"accessToken\":\"fake-1\"}}", -1,
        NULL));
    extra = g_strdup_printf(
        "  - id: gamma\n"
        "    enabled: true\n"
        "    model:\n"
        "      provider: claude-code\n"
        "      account: work\n"
        "    computer:\n"
        "      type: none\n"
        "    runtime:\n"
        "      confine: bwrap\n"
        "accounts:\n"
        "  - id: work\n"
        "    provider: claude-code\n"
        "    config_dir: \"%s\"\n", live);
    fixture.extra = extra;
    fixture_setup(&fixture);
    start_fleet(&fixture);
    g_assert_true(clawt_daemon_start_agent(fixture.daemon, "gamma",
                                           &error));
    g_assert_no_error(error);

    mine = clawt_login_private_path(fixture.daemon->config, "gamma", 0,
                                    live);
    argv = box_argv(&fixture, "gamma");
    g_assert_true(argv_binds(argv, mine));
    g_assert_false(argv_binds(argv, live));

    copy = g_build_filename(mine, ".credentials.json", NULL);
    g_assert_true(g_file_test(copy, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_set_contents(
        copy, "{\"claudeAiOauth\":{\"accessToken\":\"fake-2\"}}", -1,
        NULL));
    g_assert_nonnull(fixture.daemon->login_sync);
    clawt_login_sync_unwatch(fixture.daemon->login_sync, "nobody");
    g_assert_true(g_file_get_contents(credential, &text, NULL, NULL));
    g_assert_nonnull(strstr(text, "fake-2"));

    operator_path = operator_socket(&fixture);
    client = connect_to(operator_path);
    stopped = ask(client, "agent.stop", "{\"agent\":\"gamma\"}", &error);
    g_assert_no_error(error);
    renamed = ask(client, "agent.rename",
                  "{\"from\":\"gamma\",\"to\":\"delta\"}", &error);
    g_assert_no_error(error);
    old_root = clawt_login_private_root(fixture.daemon->config, "gamma");
    new_root = clawt_login_private_root(fixture.daemon->config, "delta");
    g_assert_false(g_file_test(old_root, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(new_root, G_FILE_TEST_IS_DIR));

    removed = ask(client, "agent.remove",
                  "{\"agent\":\"delta\",\"remove_files\":true}", &error);
    g_assert_no_error(error);
    clawt_store_writer_flush();
    g_assert_false(g_file_test(new_root, G_FILE_TEST_EXISTS));
    /* The live login is nobody's to remove. */
    g_assert_true(g_file_test(credential, G_FILE_TEST_EXISTS));

    g_clear_object(&client);
    fixture_teardown(&fixture);
    clawt_test_remove_tree(base);
}

/* ── The socket in a container (computer.agent_socket, #1042) ────── */

/*
 * gamma has a container that is not started until something runs in it, so
 * its start does everything the daemon does and asks podman for nothing.
 */
#define GAMMA_YAML \
    "  - id: gamma\n" \
    "    enabled: true\n" \
    "    computer:\n" \
    "      type: container\n" \
    "      start: on_first_use\n"

static gchar *
container_socket(Fixture *fixture)
{
    return g_build_filename(fixture->dir, "computer-sockets", "gamma",
                            "daemon.sock", NULL);
}

static void
start_gamma(Fixture *fixture)
{
    g_autoptr(GError) error = NULL;

    g_assert_true(clawt_daemon_start_agent(fixture->daemon, "gamma",
                                           &error));
    g_assert_no_error(error);
}

/*
 * Every verb in the table, on both of gamma's sockets: what reads is served
 * the same on each, and what acts is refused in the container by name.  So
 * is a verb of the operator's, and being told what happens in the fleet.
 */
static void
test_container_reads_and_no_more(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *path = NULL;
    g_autofree gchar *own = NULL;
    g_autoptr(ClawtClient) inside = NULL;
    g_autoptr(ClawtClient) outside = NULL;
    static const gchar *const never[] = {
        "decision.answer", "agent.set", "task.cancel", "control.subscribe",
        "config.show", "msg.send"
    };
    const gchar *verb;
    guint acts = 0;
    guint reads = 0;
    guint i;

    fixture.extra = GAMMA_YAML "      agent_socket: read\n";
    fixture_setup(&fixture);
    start_fleet(&fixture);
    start_gamma(&fixture);

    path = container_socket(&fixture);
    own = agent_socket(&fixture, "gamma");
    inside = connect_to(path);
    outside = connect_to(own);

    for (i = 0; (verb = clawt_daemon_agent_verb_nth(i)) != NULL; i++) {
        g_autoptr(GError) error = NULL;
        g_autoptr(GError) usual = NULL;
        g_autoptr(JsonNode) reply = ask(inside, verb, NULL, &error);
        g_autoptr(JsonNode) there = NULL;

        if (error != NULL &&
            strstr(error->message, "is not served in the container") != NULL) {
            g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
            acts++;
            continue;
        }

        /* Served: whatever the agent's own socket says, this one says. */
        there = ask(outside, verb, NULL, &usual);
        g_assert_cmpint(reply != NULL, ==, there != NULL);
        if (error != NULL)
            g_assert_cmpstr(error->message, ==, usual->message);
        reads++;
    }

    /* tool.rpc, policy.check, view.rpc, 5 connector.*, 2 computer.*, 1. */
    g_assert_cmpuint(acts, ==, 11);
    g_assert_cmpuint(reads, >=, 10);

    for (i = 0; i < G_N_ELEMENTS(never); i++) {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(inside, never[i], NULL, &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
    }

    /* A tool call with the agent's own token is still a tool call. */
    {
        g_autofree gchar *token = agent_token(&fixture, "gamma");
        g_autofree gchar *call = g_strdup_printf(
            "{\"token\":\"%s\",\"request\":"
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
            token);
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(inside, "tool.rpc", call, &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
        g_assert_nonnull(strstr(error->message, "tool.rpc"));
    }

    fixture_teardown(&fixture);
}

typedef struct {
    gchar    *out;
    gchar    *err;
    gboolean  done;
} Ran;

static void
on_ran(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Ran *ran = user_data;

    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
                                         &ran->out, &ran->err, NULL);
    ran->done = TRUE;
}

/*
 * Runs @program from beside the test's own directory against the daemon
 * this thread serves.  The exit status; what it wrote is in @out or @err.
 */
static gint
run_client(Fixture *fixture, const gchar *program, const gchar *socket,
           const gchar *command, gchar **out, gchar **err)
{
    g_autofree gchar *exe = g_file_read_link("/proc/self/exe", NULL);
    g_autofree gchar *tests = g_path_get_dirname(exe);
    g_autofree gchar *above = g_path_get_dirname(tests);
    g_autofree gchar *path = g_build_filename(above, program, NULL);
    g_autofree gchar *line = g_strdup_printf("'%s' --socket '%s' %s", path,
                                             socket, command);
    g_auto(GStrv) argv = NULL;
    g_autoptr(GSubprocess) child = NULL;
    g_autoptr(GError) error = NULL;
    Ran ran = { 0 };
    gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

    g_assert_true(g_shell_parse_argv(line, NULL, &argv, &error));
    child = g_subprocess_newv((const gchar * const *)argv,
                              G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                              G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    g_assert_no_error(error);
    g_subprocess_communicate_utf8_async(child, NULL, NULL, on_ran, &ran);

    while (!ran.done && g_get_monotonic_time() < deadline) {
        if (!g_main_context_iteration(fixture->context, FALSE))
            g_usleep(1000);
    }
    g_assert_true(ran.done);

    if (out != NULL)
        *out = g_steal_pointer(&ran.out);
    if (err != NULL)
        *err = g_steal_pointer(&ran.err);
    g_free(ran.out);
    g_free(ran.err);

    return g_subprocess_get_exit_status(child);
}

/*
 * The container's client prints, to the byte, what the host's CLI prints:
 * a hook written for one runs with the other.  And says why when it is
 * refused, with a status a hook can act on.
 */
static void
test_container_client_matches_the_cli(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *inside = NULL;
    g_autofree gchar *operator_path = NULL;
    g_autofree gchar *show = NULL;
    ClawtTask *task;
    ClawtTask *second;
    g_autoptr(GError) error = NULL;
    const gchar *commands[4];
    guint i;

    fixture.extra = GAMMA_YAML "      agent_socket: read\n";
    fixture_setup(&fixture);
    start_fleet(&fixture);
    start_gamma(&fixture);

    inside = container_socket(&fixture);
    operator_path = operator_socket(&fixture);

    task = clawt_task_manager_create(
        clawt_daemon_get_tasks(fixture.daemon), "user", "gamma",
        "Say \"h\303\251llo\"\n\tand a \\ too { [ \"x\" ], }", NULL,
        &error);
    g_assert_no_error(error);
    g_assert_nonnull(task);

    /* A second one, so that a page of one has a next. */
    second = clawt_task_manager_create(
        clawt_daemon_get_tasks(fixture.daemon), "user", "gamma", "Another",
        NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(second);

    show = g_strdup_printf("task show %s --json", clawt_task_get_id(task));
    commands[0] = show;
    commands[1] = "task list --history --agent gamma --json";
    commands[2] = "task list --history --limit 1 --json";
    commands[3] = "task list --agent nobody-at-all --json";

    for (i = 0; i < G_N_ELEMENTS(commands); i++) {
        g_autofree gchar *here = NULL;
        g_autofree gchar *there = NULL;
        g_autofree gchar *aside = NULL;
        g_autofree gchar *theirs = NULL;

        g_assert_cmpint(run_client(&fixture, "clawtilla-reader", inside,
                                   commands[i], &here, &aside), ==, 0);
        g_assert_cmpint(run_client(&fixture, "clawtilla", operator_path,
                                   commands[i], &there, &theirs), ==, 0);
        g_assert_cmpstr(here, ==, there);
        g_assert_cmpstr(aside, ==, theirs);
        g_assert_cmpuint(strlen(here), >=, 2);
    }

    /* Refused by the daemon, not there, and mistyped. */
    {
        g_autofree gchar *why = NULL;
        g_autofree gchar *none = NULL;
        g_autofree gchar *typo = NULL;
        g_autofree gchar *out = NULL;

        g_assert_cmpint(run_client(&fixture, "clawtilla-reader", inside,
                                   "request tool.rpc", &out, &why), ==, 1);
        g_assert_cmpstr(out, ==, "");
        g_assert_nonnull(strstr(why, "is not served in the container"));

        g_assert_cmpint(run_client(&fixture, "clawtilla-reader",
                                   "/nonexistent/x.sock",
                                   "request agent.list", NULL, &none), ==, 1);
        g_assert_nonnull(strstr(none, "/nonexistent/x.sock"));

        g_assert_cmpint(run_client(&fixture, "clawtilla-reader", inside,
                                   "task show a b", NULL, &typo), ==, 2);
        g_assert_nonnull(strstr(typo, "Usage:"));
    }

    fixture_teardown(&fixture);
}

/*
 * Off by default, there once it is on, gone again when it is turned off,
 * and gone with the agent.  Nobody else's is made along with it.
 */
static void
test_container_socket_follows_the_setting(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *path = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *above = NULL;
    g_autofree gchar *alphas = NULL;
    g_autoptr(ClawtClient) operator = NULL;
    static const gchar *const steps[] = { "read", "none", "read" };
    guint i;

    fixture.extra = GAMMA_YAML;
    fixture_setup(&fixture);
    start_fleet(&fixture);
    start_gamma(&fixture);

    path = container_socket(&fixture);
    dir = g_path_get_dirname(path);
    above = g_path_get_dirname(dir);
    alphas = g_build_filename(above, "alpha", NULL);
    g_assert_false(g_file_test(above, G_FILE_TEST_EXISTS));

    for (i = 0; i < G_N_ELEMENTS(steps); i++) {
        ClawtAgentConfig *gamma = clawt_config_get_agent(
            clawt_daemon_get_config(fixture.daemon), "gamma");
        gboolean on = g_strcmp0(steps[i], "read") == 0;
        GStatBuf info;

        g_assert_true(clawt_agent_config_set_string(
            gamma, "computer.agent_socket", steps[i]));
        g_assert_true(clawt_daemon_stop_agent(fixture.daemon, "gamma",
                                              FALSE));
        start_gamma(&fixture);

        g_assert_cmpint(g_file_test(path, G_FILE_TEST_EXISTS), ==, on);
        if (on) {
            g_assert_cmpint(g_lstat(path, &info), ==, 0);
            g_assert_true(S_ISSOCK(info.st_mode));
            g_assert_cmpuint(info.st_mode & 0777, ==, 0600);
            g_assert_cmpint(g_lstat(dir, &info), ==, 0);
            g_assert_cmpuint(info.st_mode & 0777, ==, 0700);
        }
    }

    g_assert_false(g_file_test(alphas, G_FILE_TEST_EXISTS));

    clawt_daemon_agent_socket_close(fixture.daemon, "gamma");
    g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));

    fixture_teardown(&fixture);
}

/* Why gamma, as @yaml has it, cannot run; %NULL when it can. */
static gchar *
gamma_refusal(const gchar *computer, const gchar *computers)
{
    g_autofree gchar *yaml = g_strdup_printf(
        "agents:\n  - id: gamma\n    computer:\n%s"
        "      agent_socket: read\n%s", computer, computers);
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *gamma;

    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);
    gamma = clawt_config_get_agent(config, "gamma");

    return g_strdup(clawt_agent_config_get_shadow_reason(gamma));
}

/* Only in a container, only one agent's, and never by a mount. */
static void
test_container_socket_is_refused_elsewhere(void)
{
    g_autofree gchar *fine = gamma_refusal("      type: container\n", "");
    g_autofree gchar *vm = gamma_refusal("      type: vm\n", "");
    g_autofree gchar *shared = gamma_refusal(
        "      use: box\n",
        "computers:\n  - id: box\n    type: container\n");
    g_autoptr(ClawtConfig) config = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *above = NULL;
    g_autofree gchar *sock = NULL;

    g_assert_cmpstr(fine, ==, NULL);
    g_assert_nonnull(vm);
    g_assert_nonnull(strstr(vm, "computer.type: container"));
    g_assert_nonnull(shared);
    g_assert_nonnull(strstr(shared, "'box'"));

    config = clawt_config_load_from_string(
        "daemon:\n  socket: /run/user/9/clawtilla/daemon.sock\n", NULL);
    dir = clawt_config_computer_socket_dir(config, "beta");
    above = g_path_get_dirname(dir);
    sock = g_build_filename(dir, "daemon.sock", NULL);
    g_assert_cmpstr(dir, ==,
                    "/run/user/9/clawtilla/computer-sockets/beta");
    g_assert_true(clawt_mount_exposes_sockets(sock, config, NULL));
    g_assert_true(clawt_mount_exposes_sockets(dir, config, NULL));
    g_assert_true(clawt_mount_exposes_sockets(above, config, NULL));
    g_assert_false(clawt_mount_exposes_sockets(
        "/run/user/9/clawtilla/clients", config, NULL));
}

int
main(int argc, char *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/agent-socket/box-has-no-operator-socket",
                    test_box_has_no_operator_socket);
    g_test_add_func("/agent-socket/box-refuses-operator-verbs",
                    test_box_refuses_operator_verbs);
    g_test_add_func("/agent-socket/agent-verbs-are-served",
                    test_agent_verbs_are_served);
    g_test_add_func("/agent-socket/open-decisions-past-one-frame",
                    test_open_decisions_past_one_frame);
    g_test_add_func("/agent-socket/own-decisions-only",
                    test_agent_reads_its_own_decisions);
    g_test_add_func("/agent-socket/no-verification-card-for-agents",
                    test_agent_reads_no_verification_card);
    g_test_add_func("/agent-socket/rendered-clients-dial-it",
                    test_rendered_clients_dial_the_agent_socket);
    g_test_add_func("/agent-socket/one-agent-cannot-act-as-another",
                    test_one_agent_cannot_act_as_another);
    g_test_add_func("/agent-socket/acting-agent-is-the-connection",
                    test_acting_agent_is_the_connection);
    g_test_add_func("/agent-socket/lifecycle", test_socket_lifecycle);
    g_test_add_func("/agent-socket/unknown-derived-room-is-refused",
                    test_unknown_derived_room_is_refused);
    g_test_add_func("/agent-socket/own-unmade-rooms-are-served",
                    test_own_unmade_rooms_are_served);
    g_test_add_func("/agent-socket/anothers-unmade-rooms-are-refused",
                    test_anothers_unmade_rooms_are_refused);
    g_test_add_func("/agent-socket/unknown-federation-room-is-refused",
                    test_unknown_federation_room_is_refused);
    g_test_add_func("/agent-socket/unknown-channel-room-is-served",
                    test_unknown_channel_room_is_served);
    g_test_add_func("/agent-socket/confined-login",
                    test_confined_login_through_the_daemon);
    g_test_add_func("/agent-socket/routine-list-when",
                    test_routine_list_hides_another_agents_when);
    g_test_add_func("/agent-socket/container/reads-and-no-more",
                    test_container_reads_and_no_more);
    g_test_add_func("/agent-socket/container/client-matches-the-cli",
                    test_container_client_matches_the_cli);
    g_test_add_func("/agent-socket/container/follows-the-setting",
                    test_container_socket_follows_the_setting);
    g_test_add_func("/agent-socket/container/refused-elsewhere",
                    test_container_socket_is_refused_elsewhere);

    return g_test_run();
}
