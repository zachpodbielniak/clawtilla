/*
 * test-room-membership.c - An agent socket acts in the agent's own rooms
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #75: since #72 a request on an agent's own socket is known to
 * be that agent's, but a `room` in it was taken from the payload
 * unchecked.  So an agent could:
 *
 *   1. name another agent's room in tool.rpc, policy.check,
 *      connector.result_trimmed and connector.app -- acting as a turn in
 *      a conversation it is not in;
 *   2. escape a read-only routine run by naming no room (or another
 *      room), because the read-only lookup was exact on the room;
 *   3. grow the daemon's per-room step history without bound, one new
 *      room id per connector.result_trimmed;
 *   4. have a task's resume notice posted into a room its assignee is
 *      not in;
 *   5. read every decision of another conversation with decision.list
 *      room=, the operator's answers included.
 *
 * VENTURE #88 adds: a derived room the daemon has not made is refused to
 * the connector verbs; the steps of an unknown room belong to the agent
 * that opened them; and room.remove drops a room's steps.
 *
 * These run a scratch daemon with `alpha` (confined behind a stub bwrap,
 * write=ask, holding the `draw` connector) and `beta` (unconfined, no
 * rules), both on the fake libreclaw, as test-agent-socket.c does.  The
 * operator socket must still serve every room.  Hermetic: no real
 * bubblewrap runs and the network is never opened.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>

#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

/* A room neither alpha nor anybody it can name is in: beta's with gamma. */
#define FOREIGN_ROOM "dm:beta:gamma"

/* alpha's own room with beta. */
#define OWN_ROOM "dm:alpha:beta"

typedef struct {
    gchar        *dir;
    gchar        *config_path;
    gchar        *bin;
    gchar        *saved_path;
    ClawtDaemon  *daemon;
    GMainContext *context;
} Fixture;

static void
write_config(Fixture *fixture)
{
    g_autofree gchar *binary = g_build_filename(CLAWT_TEST_FIXTURES,
                                                "fake-libreclaw", NULL);
    g_autofree gchar *yaml = NULL;
    g_autoptr(GError) error = NULL;

    /*
     * As test-agent-socket.c, plus one connector every agent holds and
     * whose apps are shown in chat -- so connector.result_trimmed and
     * connector.app reach the code that posts into the room.
     *
     * beta's fake runtime stays up: read-only-needs-no-room marks turns
     * running on beta, and a runtime that exits clears them whenever the
     * daemon gets round to noticing -- which was sometimes in the middle
     * of that test.
     */
    yaml = g_strdup_printf(
        "daemon:\n"
        "  tailscale: false\n"
        "  state_dir: \"%s/state\"\n"
        "  socket: \"%s/daemon.sock\"\n"
        "  automation_dir: \"%s/pods\"\n"
        "secrets:\n  dir: \"%s/secrets\"\n"
        "skills:\n  dir: \"%s/skills\"\n"
        "defaults:\n"
        "  workspace_root: \"%s/agents\"\n"
        "  libreclaw_binary: \"%s\"\n"
        "connectors:\n  dir: \"%s/connectors.d\"\n"
        "integrations:\n"
        "  - name: draw\n"
        "    type: connector\n"
        "    provider: bearer\n"
        "    url: https://mcp.example.com/draw\n"
        "    show_apps: true\n"
        "    scope: all\n"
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
        "    env:\n"
        "      FAKE_LIBRECLAW_SLEEP: \"600\"\n"
        "    computer:\n"
        "      type: none\n",
        fixture->dir, fixture->dir, fixture->dir, fixture->dir,
        fixture->dir, fixture->dir, binary, fixture->dir);

    g_file_set_contents(fixture->config_path, yaml, -1, &error);
    g_assert_no_error(error);
}

static void
fixture_setup(Fixture *fixture)
{
    g_autofree gchar *stub = NULL;
    g_autofree gchar *path = NULL;

    fixture->dir = g_dir_make_tmp("clawt-roommember-XXXXXX", NULL);
    fixture->config_path = g_build_filename(fixture->dir, "config.yaml",
                                            NULL);
    fixture->bin = g_build_filename(fixture->dir, "bin", NULL);
    g_assert_cmpint(g_mkdir_with_parents(fixture->bin, 0700), ==, 0);

    /* bubblewrap "installed": a stub that exits at once. */
    stub = g_build_filename(fixture->bin, "bwrap", NULL);
    g_assert_true(g_file_set_contents(stub, "#!/bin/sh\nexit 0\n", -1,
                                      NULL));
    g_assert_cmpint(g_chmod(stub, 0755), ==, 0);

    /* The runner's own agent id would be sent as acting_agent. */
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

/* The daemon up, both agents started, and the two direct rooms made. */
static void
start_fleet(Fixture *fixture)
{
    g_autoptr(GError) error = NULL;
    ClawtRoomManager *rooms;

    g_assert_true(clawt_daemon_start(fixture->daemon, &error));
    g_assert_no_error(error);
    g_assert_true(clawt_daemon_start_agent(fixture->daemon, "alpha",
                                           &error));
    g_assert_no_error(error);
    g_assert_true(clawt_daemon_start_agent(fixture->daemon, "beta",
                                           &error));
    g_assert_no_error(error);

    rooms = clawt_daemon_get_rooms(fixture->daemon);
    g_assert_cmpstr(clawt_room_get_id(
        clawt_room_manager_get_direct(rooms, "beta", "gamma")), ==,
        FOREIGN_ROOM);
    g_assert_cmpstr(clawt_room_get_id(
        clawt_room_manager_get_direct(rooms, "alpha", "beta")), ==,
        OWN_ROOM);
}

static gchar *
agent_socket(Fixture *fixture, const gchar *agent_id)
{
    g_autofree gchar *name = g_strconcat(agent_id, ".sock", NULL);

    return g_build_filename(fixture->dir, "agent-sockets", name, NULL);
}

static gchar *
operator_socket(Fixture *fixture)
{
    return g_build_filename(fixture->dir, "daemon.sock", NULL);
}

static gchar *
agent_token(Fixture *fixture, const gchar *agent_id)
{
    g_autofree gchar *path = g_build_filename(fixture->dir, "state",
                                              "agents", agent_id, "token",
                                              NULL);
    gchar *token = NULL;

    g_assert_true(g_file_get_contents(path, &token, NULL, NULL));

    return g_strstrip(token);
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

/*
 * The five verbs that take a room, each naming @room as alpha.  The
 * `agent` member is set only for the operator socket, which has no
 * connection agent to fill it from; the agent socket fills it itself.
 */
static gchar *
room_request(const gchar *kind, const gchar *room, const gchar *token,
             gboolean name_agent)
{
    const gchar *agent = name_agent ? "\"agent\":\"alpha\"," : "";

    if (g_strcmp0(kind, "tool.rpc") == 0)
        return g_strdup_printf(
            "{%s\"token\":\"%s\",\"room\":\"%s\",\"request\":"
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
            agent, token, room);

    if (g_strcmp0(kind, "policy.check") == 0)
        return g_strdup_printf(
            "{%s\"tool\":\"Read\",\"summary\":\"Read x\",\"room\":\"%s\"}",
            agent, room);

    if (g_strcmp0(kind, "connector.result_trimmed") == 0)
        return g_strdup_printf(
            "{%s\"name\":\"draw\",\"tool\":\"render\",\"room\":\"%s\","
            "\"original_bytes\":100000,\"kept_bytes\":4096}",
            agent, room);

    if (g_strcmp0(kind, "connector.app") == 0)
        return g_strdup_printf(
            "{%s\"room\":\"%s\",\"app\":{\"connector\":\"draw\","
            "\"tool\":\"render\",\"title\":\"A drawing\"}}",
            agent, room);

    g_assert_cmpstr(kind, ==, "decision.list");
    return g_strdup_printf("{\"room\":\"%s\"}", room);
}

static const gchar *room_verbs[] = {
    "tool.rpc", "policy.check", "connector.result_trimmed",
    "connector.app", "decision.list"
};

/* How many steps the daemon keeps for @room_id. */
static guint
kept_steps(Fixture *fixture, const gchar *room_id)
{
    GPtrArray *history = g_hash_table_lookup(fixture->daemon->room_steps,
                                             room_id);

    return history != NULL ? history->len : 0;
}

/* ── 1 and 5: another agent's room ──────────────────────────────── */

/*
 * alpha naming beta's room is refused with AUTH on every verb that
 * takes a room, and nothing is posted there.  On b1b58817 each of the
 * five was served: tool.rpc listed tools for that turn, policy.check
 * answered, the connector verbs put a step into beta's room, and
 * decision.list returned its decisions.
 */
static void
test_foreign_room_refused(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *token = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    guint served = 0;
    guint i;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    own = agent_socket(&fixture, "alpha");
    token = agent_token(&fixture, "alpha");
    alpha = connect_to(own);

    for (i = 0; i < G_N_ELEMENTS(room_verbs); i++) {
        g_autofree gchar *payload = room_request(room_verbs[i],
                                                 FOREIGN_ROOM, token, FALSE);
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, room_verbs[i], payload,
                                        &error);

        if (reply != NULL || !g_error_matches(error, CLAWT_ERROR,
                                              CLAWT_ERROR_AUTH)) {
            g_test_message("%s naming %s: %s", room_verbs[i], FOREIGN_ROOM,
                           error != NULL ? error->message : "served");
            served++;
            continue;
        }

        g_assert_nonnull(strstr(error->message, FOREIGN_ROOM));
    }

    g_assert_cmpuint(served, ==, 0);

    /* Nothing was posted into beta's conversation. */
    g_assert_cmpuint(kept_steps(&fixture, FOREIGN_ROOM), ==, 0);

    fixture_teardown(&fixture);
}

/*
 * The same five, naming a room alpha is in, are served -- and from the
 * operator socket, naming beta's room for alpha, they still are.
 */
static void
test_own_room_and_operator_served(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *daemon_sock = NULL;
    g_autofree gchar *token = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    g_autoptr(ClawtClient) operator_client = NULL;
    guint i;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    own = agent_socket(&fixture, "alpha");
    daemon_sock = operator_socket(&fixture);
    token = agent_token(&fixture, "alpha");
    alpha = connect_to(own);
    operator_client = connect_to(daemon_sock);

    for (i = 0; i < G_N_ELEMENTS(room_verbs); i++) {
        g_autofree gchar *mine = room_request(room_verbs[i], OWN_ROOM,
                                              token, FALSE);
        g_autofree gchar *as_operator = room_request(room_verbs[i],
                                                     FOREIGN_ROOM, token,
                                                     TRUE);
        g_autoptr(GError) error = NULL;
        g_autoptr(GError) operator_error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, room_verbs[i], mine, &error);
        g_autoptr(JsonNode) operator_reply = ask(operator_client,
                                                 room_verbs[i], as_operator,
                                                 &operator_error);

        if (error != NULL)
            g_test_message("%s in %s: %s", room_verbs[i], OWN_ROOM,
                           error->message);
        g_assert_no_error(error);
        g_assert_nonnull(reply);

        if (operator_error != NULL)
            g_test_message("operator %s in %s: %s", room_verbs[i],
                           FOREIGN_ROOM, operator_error->message);
        g_assert_no_error(operator_error);
        g_assert_nonnull(operator_reply);
    }

    /* The two connector verbs each kept a step in alpha's own room. */
    g_assert_cmpuint(kept_steps(&fixture, OWN_ROOM), ==, 2);

    fixture_teardown(&fixture);
}

/*
 * A room the daemon does not have: an act is served (a channel's room
 * lives in libreclaw), a read is refused, and a room that is not a
 * string is no room id at all.
 */
static void
test_unknown_and_malformed_rooms(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autoptr(ClawtClient) alpha = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    own = agent_socket(&fixture, "alpha");
    alpha = connect_to(own);

    {
        g_autofree gchar *payload = room_request("connector.result_trimmed",
                                                 "matrix:!abc:example.org",
                                                 "", FALSE);
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, "connector.result_trimmed",
                                        payload, &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            alpha, "decision.list",
            "{\"room\":\"matrix:!abc:example.org\"}", &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            alpha, "policy.check", "{\"tool\":\"Read\",\"room\":7}", &error);

        g_assert_null(reply);
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH);
    }

    fixture_teardown(&fixture);
}

/* ── 2: a read-only run cannot be escaped by naming no room ─────── */

/* policy.check for Bash on @client: whether it is allowed. */
static gboolean
bash_allowed(ClawtClient *client, const gchar *room)
{
    g_autofree gchar *payload = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;

    if (room != NULL)
        payload = g_strdup_printf(
            "{\"tool\":\"Bash\",\"summary\":\"rm -rf x\",\"room\":\"%s\"}",
            room);
    else
        payload = g_strdup("{\"tool\":\"Bash\",\"summary\":\"rm -rf x\"}");

    reply = ask(client, "policy.check", payload, &error);
    g_assert_no_error(error);
    g_assert_nonnull(reply);

    return json_object_get_boolean_member(json_node_get_object(reply),
                                          "allowed");
}

/* How many tools tools/list offers on @client for @room (NULL: none). */
static guint
listed_tools(ClawtClient *client, const gchar *token, const gchar *room)
{
    g_autofree gchar *payload = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = NULL;
    JsonObject *response;
    JsonObject *result;

    if (room != NULL)
        payload = g_strdup_printf(
            "{\"token\":\"%s\",\"room\":\"%s\",\"request\":"
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
            token, room);
    else
        payload = g_strdup_printf(
            "{\"token\":\"%s\",\"request\":"
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}}",
            token);

    reply = ask(client, "tool.rpc", payload, &error);
    g_assert_no_error(error);
    g_assert_nonnull(reply);

    response = json_object_get_object_member(json_node_get_object(reply),
                                             "response");
    result = json_object_get_object_member(response, "result");

    return json_array_get_length(json_object_get_array_member(result,
                                                              "tools"));
}

/*
 * beta has a read-only routine turn running.  A call that names that
 * room is refused Bash, as it always was; one that names no room, or an
 * empty one, is now refused too, and is offered only the read tools.
 * On b1b58817 both were allowed and offered everything.  A call naming
 * a room with a writable turn of beta's running in it is that turn's and
 * still allowed; with the read-only turn over, no room is allowed again.
 */
static void
test_read_only_needs_no_room(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *token = NULL;
    g_autofree gchar *read_only_room = NULL;
    g_autoptr(ClawtClient) beta = NULL;
    ClawtAgent *agent;
    ClawtRoom *routine;
    guint read_only_tools;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    own = agent_socket(&fixture, "beta");
    token = agent_token(&fixture, "beta");
    beta = connect_to(own);

    /* What clawt_daemon_run_routine() does for a read-only routine. */
    routine = clawt_room_manager_get_routine(
        clawt_daemon_get_rooms(fixture.daemon), "sweep", "beta");
    g_assert_nonnull(routine);
    read_only_room = g_strdup(clawt_room_get_id(routine));
    clawt_mcp_tools_set_room_read_only(
        clawt_daemon_get_mcp_tools(fixture.daemon), read_only_room, TRUE);

    agent = clawt_agent_manager_get(clawt_daemon_get_agents(fixture.daemon),
                                    "beta");
    g_assert_nonnull(agent);

    /* Nothing running yet: no room is beta's ordinary policy. */
    g_assert_true(bash_allowed(beta, NULL));

    clawt_agent_note_typing(agent, read_only_room, TRUE);

    g_assert_false(bash_allowed(beta, read_only_room));
    read_only_tools = listed_tools(beta, token, read_only_room);

    /* The escape: no room, and an empty one. */
    g_assert_false(bash_allowed(beta, NULL));
    g_assert_false(bash_allowed(beta, ""));
    g_assert_cmpuint(listed_tools(beta, token, NULL), ==, read_only_tools);

    /* A writable turn of beta's own, named, is that turn's. */
    clawt_agent_note_typing(agent, OWN_ROOM, TRUE);
    g_assert_true(bash_allowed(beta, OWN_ROOM));
    g_assert_cmpuint(listed_tools(beta, token, OWN_ROOM), >,
                     read_only_tools);
    clawt_agent_note_typing(agent, OWN_ROOM, FALSE);

    /* The read-only turn over: no room is ordinary again. */
    clawt_agent_note_typing(agent, read_only_room, FALSE);
    g_assert_true(bash_allowed(beta, NULL));

    fixture_teardown(&fixture);
}

/* ── 3: step history for rooms the daemon does not have ─────────── */

/*
 * Two hundred made-up rooms, one connector.result_trimmed each from
 * alpha: the daemon keeps steps for at most 64 of them.  On b1b58817 it
 * kept all two hundred, and would have kept as many as were sent.  The
 * cap is alpha's alone: beta's step in a made-up room of its own is
 * still kept after alpha has spent its allowance, and a room the daemon
 * has keeps its steps past the cap.
 */
static void
test_unknown_room_steps_capped_per_agent(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    GHashTableIter iter;
    gpointer key;
    guint made_up = 0;
    guint i;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    own = agent_socket(&fixture, "alpha");
    alpha = connect_to(own);

    for (i = 0; i < 200; i++) {
        g_autofree gchar *room = g_strdup_printf("made-up:%u", i);
        g_autofree gchar *payload = room_request("connector.result_trimmed",
                                                 room, "", FALSE);
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, "connector.result_trimmed",
                                        payload, &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    g_hash_table_iter_init(&iter, fixture.daemon->room_steps);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        if (g_str_has_prefix(key, "made-up:"))
            made_up++;
    }

    g_test_message("rooms keeping steps that the daemon does not have: %u",
                   made_up);
    g_assert_cmpuint(made_up, <=, 64);

    /* beta has an allowance of its own. */
    {
        g_autofree gchar *beta_sock = agent_socket(&fixture, "beta");
        g_autoptr(ClawtClient) beta = connect_to(beta_sock);
        g_autofree gchar *payload = room_request("connector.result_trimmed",
                                                 "betas-channel:1", "",
                                                 FALSE);
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(beta, "connector.result_trimmed",
                                        payload, &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
        g_assert_cmpuint(kept_steps(&fixture, "betas-channel:1"), ==, 1);
    }

    /* A known room is not held to it. */
    {
        g_autofree gchar *payload = room_request("connector.result_trimmed",
                                                 OWN_ROOM, "", FALSE);
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(alpha, "connector.result_trimmed",
                                        payload, &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
        g_assert_cmpuint(kept_steps(&fixture, OWN_ROOM), ==, 1);
    }

    fixture_teardown(&fixture);
}

/* ── 4: a resumed task's notice ─────────────────────────────────── */

/* Whether any message in @room_id says the wait on @task_id is over. */
static gboolean
room_has_resume_notice(Fixture *fixture, const gchar *room_id,
                       const gchar *task_id)
{
    ClawtRoom *room = clawt_room_manager_get(
        clawt_daemon_get_rooms(fixture->daemon), room_id);
    g_autoptr(GPtrArray) history = NULL;
    guint i;

    if (room == NULL)
        return FALSE;

    history = clawt_room_get_history(room, 0);

    for (i = 0; history != NULL && i < history->len; i++) {
        const gchar *body = clawt_message_get_body(
            g_ptr_array_index(history, i));

        if (body != NULL && strstr(body, task_id) != NULL &&
            strstr(body, "no longer waits on") != NULL)
            return TRUE;
    }

    return FALSE;
}

/*
 * A task beta handed alpha, whose room is one alpha is not in (beta's
 * with gamma: the room beta's turn named when it delegated).  When its
 * wait ends, the notice goes to the room alpha shares with beta, not
 * into beta's conversation with gamma.  On b1b58817 it was posted into
 * dm:beta:gamma -- where it reached nobody, since alpha is not a member,
 * and sat in that conversation's transcript.
 */
static void
test_resume_notice_in_assignees_room(void)
{
    Fixture fixture = { 0 };
    g_autoptr(GError) error = NULL;
    ClawtTaskManager *tasks;
    ClawtTask *task;
    g_autofree gchar *task_id = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);

    tasks = clawt_daemon_get_tasks(fixture.daemon);
    task = clawt_task_manager_create(tasks, "beta", "alpha",
                                     "draw the thing", NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(task);
    task_id = g_strdup(clawt_task_get_id(task));
    clawt_task_set_room(task, FOREIGN_ROOM);

    clawt_task_manager_start(tasks, task_id);
    g_assert_true(clawt_task_manager_wait_on(tasks, task_id,
                                             "external:venture", NULL,
                                             "waiting on VENTURE", 0,
                                             &error));
    g_assert_no_error(error);

    g_assert_cmpuint(clawt_task_manager_resume(tasks, task_id, NULL,
                                               "operator"), ==, 1);

    g_assert_false(room_has_resume_notice(&fixture, FOREIGN_ROOM, task_id));
    g_assert_true(room_has_resume_notice(&fixture, OWN_ROOM, task_id));

    fixture_teardown(&fixture);
}

/* ── VENTURE #88: derived rooms, openers and removal ────────────── */

/* A channel of libreclaw's own: unknown to the daemon, not derived. */
#define CHANNEL_ROOM "matrix:!abc:example.org"

static const gchar *const connector_verbs[] = {
    "connector.result_trimmed", "connector.app"
};

/* @client sends @kind naming @room; it must be served. */
static void
send_connector(ClawtClient *client, const gchar *kind, const gchar *room)
{
    g_autofree gchar *payload = room_request(kind, room, "", FALSE);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) reply = ask(client, kind, payload, &error);

    g_assert_no_error(error);
    g_assert_nonnull(reply);
}

/*
 * An unknown id of a derived kind is refused to both connector verbs and
 * keeps nothing.  On 40b4b001 each was served and kept a step there.
 */
static void
test_connector_derived_room_refused(void)
{
    static const gchar *const rooms[] = {
        "dm:beta:delta", "routine:nightly", "trigger:push", "task:task-x",
        "inbox:beta:mail", "skill-test:tidy", "incidents:+fleet",
        "fed:peer:beta:remote", "fedroom:peer:ops"
    };
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    guint served = 0;
    guint i;
    guint v;

    fixture_setup(&fixture);
    start_fleet(&fixture);
    own = agent_socket(&fixture, "alpha");
    alpha = connect_to(own);

    for (i = 0; i < G_N_ELEMENTS(rooms); i++) {
        g_assert_null(clawt_room_manager_get(
            clawt_daemon_get_rooms(fixture.daemon), rooms[i]));

        for (v = 0; v < G_N_ELEMENTS(connector_verbs); v++) {
            g_autofree gchar *payload = room_request(connector_verbs[v],
                                                     rooms[i], "", FALSE);
            g_autoptr(GError) error = NULL;
            g_autoptr(JsonNode) reply = ask(alpha, connector_verbs[v],
                                            payload, &error);

            if (reply != NULL || !g_error_matches(error, CLAWT_ERROR,
                                                  CLAWT_ERROR_AUTH)) {
                g_test_message("%s naming %s: %s", connector_verbs[v],
                               rooms[i],
                               error != NULL ? error->message : "served");
                served++;
            }
        }

        g_assert_cmpuint(kept_steps(&fixture, rooms[i]), ==, 0);
    }

    g_assert_cmpuint(served, ==, 0);

    fixture_teardown(&fixture);
}

/*
 * A channel's id is still served and stored.  This one holds on
 * 40b4b001 too: it says the refusal above did not take channels with it.
 */
static void
test_connector_channel_room_stored(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autoptr(ClawtClient) alpha = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);
    own = agent_socket(&fixture, "alpha");
    alpha = connect_to(own);

    send_connector(alpha, "connector.result_trimmed", CHANNEL_ROOM);
    send_connector(alpha, "connector.app", CHANNEL_ROOM);

    g_assert_cmpuint(kept_steps(&fixture, CHANNEL_ROOM), ==, 2);

    fixture_teardown(&fixture);
}

/* How many steps kept for @room_id are @agent_id's. */
static guint
kept_steps_of(Fixture *fixture, const gchar *room_id, const gchar *agent_id)
{
    GPtrArray *history = g_hash_table_lookup(fixture->daemon->room_steps,
                                             room_id);
    guint count = 0;
    guint i;

    for (i = 0; history != NULL && i < history->len; i++) {
        if (g_strcmp0(clawt_turn_step_get_agent_id(
                          g_ptr_array_index(history, i)), agent_id) == 0)
            count++;
    }

    return count;
}

/*
 * alpha opens a channel room and fills it to the ring's size.  beta,
 * knowing the id, can neither add a step nor push alpha's oldest out;
 * alpha still can.  On 40b4b001 each of beta's was stored and dropped
 * one of alpha's.
 */
static void
test_unknown_room_kept_to_its_opener(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *alpha_sock = NULL;
    g_autofree gchar *beta_sock = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    g_autoptr(ClawtClient) beta = NULL;
    g_autofree gchar *oldest = NULL;
    GPtrArray *history;
    guint i;
    guint v;

    fixture_setup(&fixture);
    start_fleet(&fixture);
    alpha_sock = agent_socket(&fixture, "alpha");
    beta_sock = agent_socket(&fixture, "beta");
    alpha = connect_to(alpha_sock);
    beta = connect_to(beta_sock);

    send_connector(alpha, "connector.result_trimmed", CHANNEL_ROOM);

    /* ROOM_STEP_HISTORY is 500: fill the rest of it. */
    for (i = 1; i < 500; i++) {
        g_autofree gchar *text = g_strdup_printf("step %u", i);
        g_autoptr(ClawtTurnStep) step = clawt_turn_step_new(
            CLAWT_STEP_STATUS, "alpha", CHANNEL_ROOM, text, NULL, NULL,
            FALSE);

        clawt_daemon_note_step(fixture.daemon, step);
    }

    history = g_hash_table_lookup(fixture.daemon->room_steps, CHANNEL_ROOM);
    g_assert_nonnull(history);
    g_assert_cmpuint(history->len, ==, 500);
    oldest = g_strdup(clawt_turn_step_get_text(
        g_ptr_array_index(history, 0)));

    for (v = 0; v < G_N_ELEMENTS(connector_verbs); v++)
        send_connector(beta, connector_verbs[v], CHANNEL_ROOM);

    g_assert_cmpuint(kept_steps_of(&fixture, CHANNEL_ROOM, "beta"), ==, 0);
    g_assert_cmpuint(kept_steps_of(&fixture, CHANNEL_ROOM, "alpha"), ==, 500);
    g_assert_cmpstr(clawt_turn_step_get_text(
        g_ptr_array_index(history, 0)), ==, oldest);

    /* The opener still adds, and its own oldest makes way. */
    send_connector(alpha, "connector.result_trimmed", CHANNEL_ROOM);
    g_assert_cmpuint(history->len, ==, 500);
    g_assert_cmpstr(clawt_turn_step_get_text(
        g_ptr_array_index(history, 0)), !=, oldest);

    fixture_teardown(&fixture);
}

/*
 * A channel id alpha has steps under is then made as a room and removed:
 * the steps and the opener go with it.  On 40b4b001 both stayed.
 */
static void
test_room_remove_drops_steps(void)
{
    Fixture fixture = { 0 };
    g_autofree gchar *own = NULL;
    g_autofree gchar *daemon_sock = NULL;
    g_autoptr(ClawtClient) alpha = NULL;
    g_autoptr(ClawtClient) operator_client = NULL;

    fixture_setup(&fixture);
    start_fleet(&fixture);
    own = agent_socket(&fixture, "alpha");
    daemon_sock = operator_socket(&fixture);
    alpha = connect_to(own);
    operator_client = connect_to(daemon_sock);

    send_connector(alpha, "connector.result_trimmed", "ops");
    g_assert_cmpuint(kept_steps(&fixture, "ops"), ==, 1);
    g_assert_true(g_hash_table_contains(fixture.daemon->room_steps_opener,
                                        "ops"));

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(
            operator_client, "room.create",
            "{\"room\":\"ops\",\"members\":\"alpha,beta\"}", &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    {
        g_autoptr(GError) error = NULL;
        g_autoptr(JsonNode) reply = ask(operator_client, "room.remove",
                                        "{\"room\":\"ops\"}", &error);

        g_assert_no_error(error);
        g_assert_nonnull(reply);
    }

    g_assert_false(g_hash_table_contains(fixture.daemon->room_steps, "ops"));
    g_assert_false(g_hash_table_contains(fixture.daemon->room_steps_opener,
                                         "ops"));

    fixture_teardown(&fixture);
}

int
main(int argc, char **argv)
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/room-membership/foreign-room-refused",
                    test_foreign_room_refused);
    g_test_add_func("/room-membership/own-room-and-operator-served",
                    test_own_room_and_operator_served);
    g_test_add_func("/room-membership/unknown-and-malformed-rooms",
                    test_unknown_and_malformed_rooms);
    g_test_add_func("/room-membership/read-only-needs-no-room",
                    test_read_only_needs_no_room);
    g_test_add_func("/room-membership/unknown-room-steps-capped-per-agent",
                    test_unknown_room_steps_capped_per_agent);
    g_test_add_func("/room-membership/resume-notice-in-assignees-room",
                    test_resume_notice_in_assignees_room);
    g_test_add_func("/room-membership/connector-derived-room-refused",
                    test_connector_derived_room_refused);
    g_test_add_func("/room-membership/connector-channel-room-stored",
                    test_connector_channel_room_stored);
    g_test_add_func("/room-membership/unknown-room-kept-to-its-opener",
                    test_unknown_room_kept_to_its_opener);
    g_test_add_func("/room-membership/room-remove-drops-steps",
                    test_room_remove_drops_steps);

    return g_test_run();
}
