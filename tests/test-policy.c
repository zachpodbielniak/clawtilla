/*
 * test-policy.c - Action rules
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The rules themselves (parsing, first match, the fleet fallback, the
 * classes of the CLI's own tools); the gate on clawtilla's tools (deny
 * refuses at once, a waiting rule defers and runs only on a yes); the
 * daemon's ask loop end to end (a decision is posted, answering approve
 * releases the call, a deadline settles it DEFAULTED and refuses); and the
 * Claude hook's settings, read back by libreclaw's own parser.
 *
 * The daemon half includes core/clawt-daemon-private.h, as
 * test-turn-hygiene does, to drive the ask loop without a socket.
 */

#include "clawtilla.h"
#include "clawt-test-util.h"
#include "core/clawt-daemon-private.h"

#include <glib/gstdio.h>
#include <libreclaw.h>
#include <string.h>

/* ── The rules ────────────────────────────────────────────────────── */

static void
test_parse_rule(void)
{
    g_autofree gchar *match = NULL;
    g_autoptr(GError) error = NULL;
    ClawtPolicyMode mode = CLAWT_POLICY_ALLOW;

    g_assert_true(clawt_policy_parse_rule(" exec = ask ", &match, &mode, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(match, ==, "exec");
    g_assert_cmpint(mode, ==, CLAWT_POLICY_ASK);

    g_assert_false(clawt_policy_parse_rule("exec=maybe", NULL, NULL, &error));
    g_assert_nonnull(strstr(error->message, "hand_back"));   /* names the modes */
    g_clear_error(&error);

    g_assert_false(clawt_policy_parse_rule("exec", NULL, NULL, &error));
    g_clear_error(&error);
    g_assert_false(clawt_policy_parse_rule("=deny", NULL, NULL, &error));
}

static ClawtConfig *
load(const gchar *yaml)
{
    g_autoptr(GError) error = NULL;
    ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

    g_assert_no_error(error);
    return config;
}

static void
test_first_match_and_fallback(void)
{
    g_autoptr(ClawtConfig) config = load(
        "defaults:\n  policy:\n    rules: [\"delete=deny\"]\n"
        "agents:\n"
        "  - id: own\n"
        "    policy:\n      rules: [\"clawtilla_create_*=hand_back\", \"exec=ask\", \"exec=deny\"]\n"
        "  - id: fleet\n");
    ClawtAgentConfig *own = clawt_config_get_agent(config, "own");
    ClawtAgentConfig *fleet = clawt_config_get_agent(config, "fleet");
    g_autofree gchar *rule = NULL;

    /* First match wins: exec=ask, not exec=deny. */
    g_assert_cmpint(clawt_policy_mode_for(own, "Bash", CLAWT_ACTION_EXEC, &rule), ==,
                    CLAWT_POLICY_ASK);
    g_assert_cmpstr(rule, ==, "exec=ask");
    g_clear_pointer(&rule, g_free);

    /* A glob on the tool's name. */
    g_assert_cmpint(clawt_policy_mode_for(own, "clawtilla_create_agent",
                                          CLAWT_ACTION_FLEET_ADMIN, NULL), ==,
                    CLAWT_POLICY_HAND_BACK);

    /* The agent's list replaces the fleet's: no delete rule for `own`. */
    g_assert_cmpint(clawt_policy_mode_for(own, "x", CLAWT_ACTION_DELETE, NULL), ==,
                    CLAWT_POLICY_ALLOW);
    g_assert_cmpint(clawt_policy_mode_for(fleet, "x", CLAWT_ACTION_DELETE, NULL), ==,
                    CLAWT_POLICY_DENY);

    /* Nothing matches: allowed. */
    g_assert_cmpint(clawt_policy_mode_for(fleet, "Read", CLAWT_ACTION_READ, &rule), ==,
                    CLAWT_POLICY_ALLOW);
    g_assert_null(rule);
}

static void
test_bad_rule_shadows(void)
{
    g_autoptr(ClawtConfig) config = load(
        "agents:\n  - id: typo\n    policy:\n      rules: [\"exec=aks\"]\n");
    ClawtAgentConfig *agent = clawt_config_get_agent(config, "typo");

    g_assert_true(clawt_agent_config_is_shadow(agent));
    g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent), "policy.rules"));
}

/*
 * Only the four local reads may run with no daemon to ask.  A network
 * read, a shell, a write or a near-miss of a name must still fail closed.
 */
static void
test_local_reads_only(void)
{
    static const gchar *const yes[] = { "Read", "Glob", "Grep", "LS" };
    static const gchar *const no[] = {
        "Bash", "WebFetch", "WebSearch", "Write", "Edit", "Task",
        "TodoRead", "read", "Read ", "ReadX", "mcp__x__Read", ""
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(yes); i++)
        g_assert_true(clawt_policy_tool_reads_locally(yes[i]));
    for (i = 0; i < G_N_ELEMENTS(no); i++)
        g_assert_false(clawt_policy_tool_reads_locally(no[i]));
    g_assert_false(clawt_policy_tool_reads_locally(NULL));
}

/* An unknown tool is never read: the guess falls on the side that asks. */
static void
test_native_classes(void)
{
    GEnumClass *klass = g_type_class_ref(CLAWT_TYPE_ACTION_CLASS);

    g_assert_cmpint(clawt_policy_class_for_native_tool("Bash"), ==, CLAWT_ACTION_EXEC);
    g_assert_cmpint(clawt_policy_class_for_native_tool("Write"), ==, CLAWT_ACTION_WRITE);
    g_assert_cmpint(clawt_policy_class_for_native_tool("Read"), ==, CLAWT_ACTION_READ);
    g_assert_cmpint(clawt_policy_class_for_native_tool("mcp__github__create_issue"), ==,
                    CLAWT_ACTION_EXTERNAL);
    g_assert_cmpint(clawt_policy_class_for_native_tool("SomethingNew"), ==, CLAWT_ACTION_EXEC);
    g_assert_true(clawt_policy_native_is_clawtilla("mcp__clawtilla__clawtilla_list_agents"));
    g_assert_false(clawt_policy_native_is_clawtilla("mcp__github__x"));

    /* Every class nickname parses as a rule's match. */
    {
        guint i;

        for (i = 0; i < klass->n_values; i++) {
            g_autofree gchar *rule = g_strdup_printf("%s=deny", klass->values[i].value_nick);

            g_assert_true(clawt_policy_parse_rule(rule, NULL, NULL, NULL));
        }
    }
    g_type_class_unref(klass);
}

/* ── The gate on clawtilla's tools ────────────────────────────────── */

typedef struct {
    gchar             *dir;
    ClawtConfig       *config;
    ClawtAgentManager *agents;
    ClawtTaskManager  *tasks;
    ClawtLoopGuard    *guard;
    ClawtMcpTools     *tools;
    gboolean           approve;
    guint              asked;
    gchar             *asked_rule;
    gchar             *asked_summary;
    ClawtWaitManager  *waits;
} ToolsFixture;

static void
fake_policy(const gchar *agent_id, const gchar *tool, ClawtActionClass action,
            ClawtPolicyMode mode, const gchar *rule, const gchar *summary,
            ClawtPolicyReplyFunc reply, gpointer reply_data, gpointer user_data)
{
    ToolsFixture *fixture = user_data;

    (void)agent_id; (void)tool; (void)action; (void)mode;
    fixture->asked++;
    g_free(fixture->asked_summary);
    fixture->asked_summary = g_strdup(summary);
    g_free(fixture->asked_rule);
    fixture->asked_rule = g_strdup(rule);
    reply(fixture->approve, fixture->approve ? NULL : "the operator said no", reply_data);
}

static void
tools_setup(ToolsFixture *fixture, const gchar *rules, gboolean with_hook)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *yaml = NULL;

    fixture->dir = g_dir_make_tmp("clawt-policy-XXXXXX", NULL);
    yaml = g_strdup_printf("daemon:\n  state_dir: \"%s\"\n"
                           "defaults:\n  workspace_root: \"%s/agents\"\n"
                           "agents:\n  - id: chief\n    policy:\n      rules: [%s]\n",
                           fixture->dir, fixture->dir, rules);
    fixture->config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);
    fixture->agents = clawt_agent_manager_new(fixture->config);
    clawt_agent_manager_load(fixture->agents, NULL);
    fixture->tasks = clawt_task_manager_new();
    fixture->guard = clawt_loop_guard_new();
    fixture->tools = clawt_mcp_tools_new(fixture->agents, fixture->tasks, fixture->guard);
    if (with_hook)
        clawt_mcp_tools_set_policy_func(fixture->tools, fake_policy, fixture, NULL);
}

static void
tools_teardown(ToolsFixture *fixture)
{
    g_clear_object(&fixture->tools);
    g_clear_object(&fixture->waits);
    g_clear_object(&fixture->guard);
    g_clear_object(&fixture->tasks);
    g_clear_object(&fixture->agents);
    g_clear_object(&fixture->config);
    g_clear_pointer(&fixture->asked_rule, g_free);
    g_clear_pointer(&fixture->asked_summary, g_free);
    clawt_test_remove_tree(fixture->dir);
    g_clear_pointer(&fixture->dir, g_free);
}

static JsonNode *
request_for(const gchar *tool)
{
    g_autofree gchar *text = g_strdup_printf(
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":{}}}", tool);

    return json_from_string(text, NULL);
}

static const gchar *
text_of(JsonNode *response, gboolean *is_error)
{
    JsonObject *result = json_object_get_object_member(json_node_get_object(response), "result");

    *is_error = json_object_get_boolean_member_with_default(result, "isError", FALSE);
    return json_object_get_string_member(
        json_array_get_object_element(json_object_get_array_member(result, "content"), 0),
        "text");
}

static void
test_deny_refuses_at_once(void)
{
    ToolsFixture fixture = { 0 };
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonNode) response = NULL;
    gboolean is_error = FALSE;

    tools_setup(&fixture, "\"read=deny\"", TRUE);
    request = request_for("clawtilla_list_agents");

    g_assert_false(clawt_mcp_tools_call_defers(fixture.tools, "chief", request));
    response = clawt_mcp_tools_call(fixture.tools, "chief", NULL, request);
    g_assert_nonnull(strstr(text_of(response, &is_error), "'read=deny'"));
    g_assert_true(is_error);
    g_assert_cmpuint(fixture.asked, ==, 0);

    tools_teardown(&fixture);
}

typedef struct {
    gboolean  arrived;
    JsonNode *response;
} Probe;

static void
on_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    Probe *probe = user_data;

    probe->response = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source), result);
    probe->arrived = TRUE;
}

static JsonNode *
call_deferred_in(ToolsFixture *fixture, const gchar *room, JsonNode *request)
{
    Probe probe = { FALSE, NULL };
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    clawt_mcp_tools_call_async(fixture->tools, "chief", room, request, on_done, &probe);
    while (!probe.arrived && g_get_monotonic_time() < deadline)
        g_main_context_iteration(NULL, FALSE);
    g_assert_true(probe.arrived);
    return probe.response;
}

static JsonNode *
call_deferred(ToolsFixture *fixture, JsonNode *request)
{
    return call_deferred_in(fixture, NULL, request);
}

/* A waiting rule defers even a tool that normally answers at once. */
static void
test_ask_defers_and_runs_on_yes(void)
{
    ToolsFixture fixture = { 0 };
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonNode) yes = NULL;
    g_autoptr(JsonNode) no = NULL;
    gboolean is_error = TRUE;

    tools_setup(&fixture, "\"read=ask\"", TRUE);
    request = request_for("clawtilla_list_agents");

    g_assert_true(clawt_mcp_tools_call_defers(fixture.tools, "chief", request));

    fixture.approve = TRUE;
    yes = call_deferred(&fixture, request);
    /* The tool's own answer, not a refusal: it ran. */
    g_assert_nonnull(strstr(text_of(yes, &is_error), "only agent in this fleet"));
    g_assert_false(is_error);
    g_assert_cmpstr(fixture.asked_rule, ==, "read=ask");

    fixture.approve = FALSE;
    no = call_deferred(&fixture, request);
    g_assert_cmpstr(text_of(no, &is_error), ==, "the operator said no");
    g_assert_true(is_error);
    g_assert_cmpuint(fixture.asked, ==, 2);

    /* And the route that cannot wait refuses rather than running unasked. */
    {
        g_autoptr(JsonNode) sync = clawt_mcp_tools_call(fixture.tools, "chief", NULL, request);

        g_assert_nonnull(strstr(text_of(sync, &is_error), "cannot wait"));
        g_assert_true(is_error);
    }

    tools_teardown(&fixture);
}

/* With nobody to ask, a rule that asks is a refusal, never a pass. */
static void
test_ask_without_inbox_refuses(void)
{
    ToolsFixture fixture = { 0 };
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonNode) response = NULL;
    gboolean is_error = FALSE;

    tools_setup(&fixture, "\"read=ask\"", FALSE);
    request = request_for("clawtilla_list_agents");
    response = call_deferred(&fixture, request);
    g_assert_nonnull(strstr(text_of(response, &is_error), "nobody here to ask"));
    g_assert_true(is_error);

    tools_teardown(&fixture);
}

static JsonNode *
request_with(const gchar *tool, const gchar *arguments)
{
    g_autofree gchar *text = g_strdup_printf(
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);
    JsonNode *node = json_from_string(text, NULL);

    g_assert_nonnull(node);
    return node;
}

static gboolean
no_routine(const gchar *verb, const gchar *id, JsonObject *payload,
           gpointer user_data, GError **error)
{
    (void)verb; (void)id; (void)payload; (void)user_data; (void)error;
    return TRUE;
}

/*
 * chief's own computer, the host confined to its directory, and what its
 * routine and wait tools need to be offered.
 */
static void
give_chief_a_computer(ToolsFixture *fixture)
{
    g_autofree gchar *waits_dir = g_build_filename(fixture->dir, "waits", NULL);
    ClawtAgent *agent = clawt_agent_manager_get(fixture->agents, "chief");
    g_autoptr(ClawtSandbox) sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE,
                                                        fixture->dir);
    g_autoptr(ClawtComputer) computer = clawt_host_computer_new("chief", sandbox);

    g_assert_true(clawt_computer_start(computer, NULL));
    clawt_agent_set_computer(agent, computer);

    clawt_mcp_tools_set_routine_func(fixture->tools, no_routine, NULL, NULL);
    fixture->waits = clawt_wait_manager_new(waits_dir, NULL);
    clawt_mcp_tools_set_waits(fixture->tools, fixture->waits);
}

/* Calls that carry a condition, with one that starts a process. */
static const struct {
    const gchar *tool;
    const gchar *process;
    const gchar *plain;
} condition_calls[] = {
    { "clawtilla_routine_add",
      "{\"id\":\"g\",\"instructions\":\"x\",\"kind\":\"conditional\","
      "\"every\":\"30m\",\"when\":{\"any\":[{\"kind\":\"file\","
      "\"path\":\"a\"},{\"kind\":\"command\",\"command\":\"true\"}]}}",
      "{\"id\":\"g\",\"instructions\":\"x\",\"schedule\":\"0 7 * * *\"}" },
    { "clawtilla_wait_until",
      "{\"label\":\"n\",\"kind\":\"command\",\"command\":\"true\"}",
      "{\"label\":\"n\",\"kind\":\"file\",\"path\":\"a\"}" }
};

/*
 * A condition that runs a program is a program the agent runs: the rule
 * on `exec` is the rule on it, whichever tool carries it in.
 */
static void
test_a_condition_s_command_is_exec(void)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS(condition_calls); i++) {
        ToolsFixture denied = { 0 };
        ToolsFixture asked = { 0 };
        g_autoptr(JsonNode) process = request_with(condition_calls[i].tool,
                                                   condition_calls[i].process);
        g_autoptr(JsonNode) plain = request_with(condition_calls[i].tool,
                                                 condition_calls[i].plain);
        g_autoptr(JsonNode) refused = NULL;
        g_autoptr(JsonNode) no = NULL;
        g_autofree gchar *why = NULL;
        gboolean is_error = FALSE;

        tools_setup(&denied, "\"exec=deny\"", TRUE);
        give_chief_a_computer(&denied);
        refused = clawt_mcp_tools_call(denied.tools, "chief", NULL, process);
        g_test_message("%s", text_of(refused, &is_error));
        g_assert_nonnull(strstr(text_of(refused, &is_error), "'exec=deny'"));
        g_assert_true(is_error);

        /* And at the moment one saved before the rule would run. */
        why = clawt_mcp_exec_refusal(denied.tools, "chief");
        g_assert_nonnull(why);
        tools_teardown(&denied);

        tools_setup(&asked, "\"exec=ask\"", TRUE);
        give_chief_a_computer(&asked);
        g_assert_true(clawt_mcp_tools_call_defers(asked.tools, "chief", process));
        g_assert_false(clawt_mcp_tools_call_defers(asked.tools, "chief", plain));
        no = call_deferred(&asked, process);
        g_assert_cmpstr(text_of(no, &is_error), ==, "the operator said no");
        g_assert_true(is_error);
        g_assert_cmpstr(asked.asked_rule, ==, "exec=ask");
        g_assert_cmpuint(asked.asked, ==, 1);
        tools_teardown(&asked);
    }
}

/* Counts what a check would have run. */
static gboolean
count_command(const gchar *agent_id, const gchar *const *argv,
              guint timeout_seconds, gboolean already_wrapped,
              GCancellable *cancellable, gint *out_exit, gchar **out_stdout,
              gpointer user_data, GError **error)
{
    (void)agent_id; (void)argv; (void)timeout_seconds; (void)already_wrapped;
    (void)cancellable; (void)error;

    g_atomic_int_inc((gint *)user_data);
    if (out_exit != NULL)
        *out_exit = 0;
    if (out_stdout != NULL)
        *out_stdout = g_strdup("");
    return TRUE;
}

/*
 * clawtilla_routine_test is a read, and the check it makes can run a
 * program: a rule on exec, a consultation and a read-only run each stop
 * it, for a tree in the call and for one already saved.  A check that
 * runs nothing is still a read.
 */
static void
test_a_routine_test_is_exec_when_it_runs_one(void)
{
    static const gchar *const process[] = {
        "{\"when\":{\"kind\":\"command\",\"command\":\"true\"}}",
        "{\"id\":\"saved\"}"
    };
    static const struct {
        const gchar *rules;
        const gchar *room;
        const gchar *says;   /* the refusal, or NULL when it runs */
    } rows[] = {
        { "\"exec=deny\"", NULL,       "'exec=deny'" },
        { "\"exec=ask\"",  NULL,       "the operator said no" },
        { "",               "consult",  "consult" },
        { "",               "looking",  "read-only" },
        { "",               NULL,       NULL }
    };
    guint i;
    guint k;

    for (i = 0; i < G_N_ELEMENTS(rows); i++) {
        ToolsFixture fixture = { 0 };
        g_autofree gchar *state = NULL;
        g_autoptr(ClawtRoutineRunner) runner = NULL;
        g_autoptr(ClawtMailboxItem) asked = NULL;
        g_autoptr(JsonNode) tree = json_from_string(
            "{\"kind\":\"command\",\"command\":\"true\"}", NULL);
        g_autoptr(JsonNode) plain = request_with(
            "clawtilla_routine_test",
            "{\"when\":{\"kind\":\"file\",\"path\":\"a\"}}");
        g_autoptr(JsonNode) looked = NULL;
        ClawtRoutine *saved;
        ClawtAgent *chief;
        gboolean is_error = FALSE;
        gint ran = 0;

        tools_setup(&fixture, rows[i].rules, TRUE);
        give_chief_a_computer(&fixture);
        chief = clawt_agent_manager_get(fixture.agents, "chief");

        saved = clawt_config_add_routine(fixture.config, "saved", NULL);
        clawt_routine_set_string(saved, "agent", "chief");
        clawt_routine_set_string(saved, "kind", "conditional");
        clawt_routine_set_string(saved, "every", "30m");
        clawt_routine_set_json(saved, "when", tree);

        state = g_build_filename(fixture.dir, "routines.json", NULL);
        runner = clawt_routine_runner_new(fixture.config, state);
        clawt_routine_runner_set_command(runner, count_command, &ran);
        clawt_mcp_tools_set_routine_runner(fixture.tools, runner);

        asked = clawt_mailbox_item_new("lead", "chief", "is this sound?");
        clawt_mailbox_item_set_room(asked, "consult");
        clawt_mailbox_item_set_consult(asked, TRUE);
        clawt_agent_deliver_item(chief, asked, TRUE);
        clawt_agent_note_typing(chief, "consult", TRUE);
        clawt_agent_deliver_turn(chief, "dm:chief:user", 0, TRUE, "user", NULL);
        clawt_agent_note_typing(chief, "dm:chief:user", TRUE);
        clawt_mcp_tools_set_room_read_only(fixture.tools, "looking", TRUE);

        for (k = 0; k < G_N_ELEMENTS(process); k++) {
            g_autoptr(JsonNode) request = request_with("clawtilla_routine_test",
                                                       process[k]);
            g_autoptr(JsonNode) answer = call_deferred_in(
                &fixture, rows[i].room != NULL ? rows[i].room
                                               : "dm:chief:user", request);
            const gchar *text = text_of(answer, &is_error);

            g_test_message("%s %s %s: %s", rows[i].rules,
                           rows[i].room != NULL ? rows[i].room : "-",
                           process[k], text);
            g_assert_true(is_error == (rows[i].says != NULL));
            if (rows[i].says != NULL)
                g_assert_nonnull(strstr(text, rows[i].says));
            g_assert_cmpint(g_atomic_int_get(&ran), ==,
                            rows[i].says != NULL ? 0 : (gint)k + 1);
        }

        looked = call_deferred_in(&fixture, rows[i].room != NULL
                                  ? rows[i].room : "dm:chief:user", plain);
        (void)text_of(looked, &is_error);
        g_assert_false(is_error);

        clawt_mcp_tools_set_routine_runner(fixture.tools, NULL);
        g_clear_object(&runner);
        tools_teardown(&fixture);
    }
}

/*
 * The question the operator reads is cut between characters: a frame
 * with half of one is not UTF-8, and the client that got it dropped it.
 */
static void
test_a_long_question_stays_text(void)
{
    ToolsFixture fixture = { 0 };
    guint pad;

    tools_setup(&fixture, "\"exec=ask\"", TRUE);
    give_chief_a_computer(&fixture);

    for (pad = 0; pad < 4; pad++) {
        g_autoptr(GString) command = g_string_new("{\"command\":\"");
        g_autoptr(JsonNode) request = NULL;
        g_autoptr(JsonNode) no = NULL;
        guint i;

        for (i = 0; i < pad; i++)
            g_string_append_c(command, 'x');
        for (i = 0; i < 2000; i++)
            g_string_append(command, "\xf0\x9f\xa6\x89");
        g_string_append(command, "\"}");

        request = request_with("clawtilla_computer_exec", command->str);
        no = call_deferred(&fixture, request);
        g_assert_nonnull(no);
        g_assert_nonnull(fixture.asked_summary);
        g_assert_true(g_utf8_validate(fixture.asked_summary, -1, NULL));
        g_assert_cmpuint(strlen(fixture.asked_summary), <, 4000);
    }

    tools_teardown(&fixture);
}

static ClawtPolicyMode
fake_cap(const gchar *agent_id, const gchar *room_id, const gchar *tool,
         ClawtActionClass action, gpointer user_data)
{
    (void)agent_id; (void)tool; (void)action; (void)user_data;

    return g_strcmp0(room_id, "fed:lab:chief:atlas") == 0 ? CLAWT_POLICY_ASK
                                                           : CLAWT_POLICY_ALLOW;
}

/*
 * A linked fleet's cap is on a conversation, so whether a call waits is
 * a question about the conversation too.  Judged without it, the call was
 * sent down the route that cannot wait and refused there.
 */
static void
test_deferral_is_judged_in_the_room(void)
{
    ToolsFixture fixture = { 0 };
    ClawtMcpFederationHooks hooks = { 0 };
    g_autoptr(JsonNode) request = request_for("clawtilla_list_agents");

    tools_setup(&fixture, "", TRUE);
    hooks.cap = fake_cap;
    clawt_mcp_tools_set_federation_hooks(fixture.tools, &hooks, NULL, NULL);

    g_assert_true(clawt_mcp_tools_call_defers_in_room(
        fixture.tools, "chief", "fed:lab:chief:atlas", request));
    g_assert_false(clawt_mcp_tools_call_defers_in_room(
        fixture.tools, "chief", "dm:chief:user", request));
    g_assert_false(clawt_mcp_tools_call_defers(fixture.tools, "chief", request));

    tools_teardown(&fixture);
}

typedef struct {
    ClawtTaskManager *tasks;
    guint             sent;
    guint             delegated;
} Remote;

static gchar *
fake_send(const gchar *agent_id, const gchar *ref, const gchar *body,
          gboolean *is_error, gpointer user_data)
{
    (void)agent_id; (void)ref; (void)body; (void)is_error;
    ((Remote *)user_data)->sent++;
    return g_strdup("sent");
}

static gchar *
fake_delegate(const gchar *agent_id, const gchar *ref, const gchar *work,
              const gchar *title, const gchar *reason, const gchar *turn_room,
              gboolean *is_error, gpointer user_data)
{
    Remote *remote = user_data;

    (void)title; (void)reason; (void)turn_room; (void)is_error;

    /* The proxy, as the daemon's own hook makes it. */
    g_assert_nonnull(clawt_task_manager_create(remote->tasks, agent_id, ref,
                                               work, NULL, NULL));
    remote->delegated++;
    return g_strdup("delegated");
}

static gboolean
fake_deliver(const gchar *from, const gchar *target, const gchar *body,
             const gchar *task_id, gint depth, ClawtPriority priority,
             gpointer user_data, GError **error)
{
    (void)from; (void)target; (void)body; (void)task_id; (void)depth;
    (void)priority; (void)user_data; (void)error;
    return TRUE;
}

/*
 * An option the link does not carry is refused by name, and nothing is
 * sent.  Dropped, a consultation arrived as work and work that was to
 * wait began at once, both reported as done.
 */
static void
test_another_fleet_is_not_given_what_it_is_not_told(void)
{
    static const struct {
        const gchar *tool;
        const gchar *option;    /* one more member */
        const gchar *names;     /* what the refusal says, or NULL: it goes */
    } rows[] = {
        { "clawtilla_message_agent", "\"reply\":\"none\"",    "reply: none" },
        { "clawtilla_message_agent", "\"consult\":true",      "consult" },
        { "clawtilla_message_agent", "\"priority\":\"high\"", "priority" },
        { "clawtilla_message_agent", "\"task_id\":\"task-1\"", "task_id" },
        { "clawtilla_message_agent", "\"priority\":\"normal\"", NULL },
        { "clawtilla_message_agent", "\"task_id\":\"\"",    NULL },
        { "clawtilla_ask_agent",     "\"consult\":true",      "consult" },
        { "clawtilla_delegate", "\"after\":\"task-1\"",       "after" },
        { "clawtilla_delegate", "\"mode\":\"consult\"",       "mode: consult" },
        { "clawtilla_delegate", "\"thread\":\"new\"",         "thread: new" },
        { "clawtilla_delegate", "\"model\":\"m\"",            "model" },
        { "clawtilla_delegate", "\"review\":\"delegator\"",   "review" },
        { "clawtilla_delegate", "\"repo\":\"/src/x\"",        "repo" },
        { "clawtilla_delegate", "\"base\":\"main\"",          "base" },
        { "clawtilla_delegate", "\"project\":\"p\"",          "project" },
        { "clawtilla_delegate", "\"parent\":\"this\"",        "parent" },
        { "clawtilla_delegate", "\"ticket\":12",              "ticket" },
        { "clawtilla_delegate",
          "\"mode\":\"work\",\"thread\":\"standing\",\"review\":\"none\","
          "\"tags\":\"fix\"",
          NULL }
    };
    ToolsFixture fixture = { 0 };
    ClawtMcpFederationHooks hooks = { 0 };
    Remote remote = { NULL, 0, 0 };
    g_autoptr(GPtrArray) made = NULL;
    guint went = 0;
    guint i;

    tools_setup(&fixture, "", FALSE);
    remote.tasks = fixture.tasks;
    hooks.send = fake_send;
    hooks.delegate = fake_delegate;
    clawt_mcp_tools_set_federation_hooks(fixture.tools, &hooks, &remote, NULL);
    clawt_mcp_tools_set_deliver_func(fixture.tools, fake_deliver, NULL, NULL);
    clawt_agent_config_set_boolean(
        clawt_agent_get_config(clawt_agent_manager_get(fixture.agents, "chief")),
        "tools.federation", TRUE);
    clawt_agent_config_set_boolean(
        clawt_agent_get_config(clawt_agent_manager_get(fixture.agents, "chief")),
        "chief_of_staff", TRUE);

    for (i = 0; i < G_N_ELEMENTS(rows); i++) {
        g_autofree gchar *arguments = g_strdup_printf(
            "{\"agent_id\":\"atlas@lab\",\"task\":\"look\","
            "\"body\":\"look\",\"message\":\"look\",%s}", rows[i].option);
        g_autoptr(JsonNode) request = request_with(rows[i].tool, arguments);
        g_autoptr(JsonNode) response = clawt_mcp_tools_call(
            fixture.tools, "chief", NULL, request);
        gboolean is_error = FALSE;
        const gchar *text = text_of(response, &is_error);

        g_test_message("%s %s: %s", rows[i].tool, rows[i].option, text);

        if (rows[i].names == NULL) {
            g_assert_false(is_error);
            went++;
        } else {
            g_assert_true(is_error);
            g_assert_nonnull(strstr(text, rows[i].names));
            g_assert_nonnull(strstr(text, "Nothing was sent"));
        }

        g_assert_cmpuint(remote.sent + remote.delegated, ==, went);
    }

    /* Tags are ours, so they are kept on the proxy. */
    made = clawt_task_manager_list(fixture.tasks, NULL, TRUE);
    g_assert_cmpuint(made->len, ==, 1);
    g_assert_nonnull(clawt_task_get_tags(g_ptr_array_index(made, 0)));
    g_assert_cmpstr(clawt_task_get_tags(g_ptr_array_index(made, 0))[0], ==,
                    "fix");

    tools_teardown(&fixture);
}

static JsonArray *
one_bot(const gchar *agent_id, gpointer user_data)
{
    JsonArray *bots = json_array_new();
    JsonObject *bot = json_object_new();

    (void)agent_id; (void)user_data;
    json_object_set_string_member(bot, "name", "scout");
    json_array_add_object_element(bots, bot);
    return bots;
}

static void
count_dispatch(const gchar *agent_id, const gchar *turn_room,
               const gchar *task_id, gint depth, JsonObject *arguments,
               ClawtMcpGrokReply reply, gpointer reply_data, gpointer user_data)
{
    (void)agent_id; (void)turn_room; (void)task_id; (void)depth;
    (void)arguments;
    (*(guint *)user_data)++;
    reply("queued", FALSE, reply_data);
}

/* A Grok job is a job: the options of a message are refused there too. */
static void
test_a_bot_is_not_given_what_it_is_not_told(void)
{
    static const struct {
        const gchar *option;
        gboolean     goes;
    } rows[] = {
        { "\"consult\":true",      FALSE },
        { "\"reply\":\"none\"",    FALSE },
        { "\"priority\":\"high\"", FALSE },
        { "\"reply\":\"answer\"",  TRUE }
    };
    ToolsFixture fixture = { 0 };
    ClawtMcpGrokHooks hooks = { 0 };
    guint dispatched = 0;
    guint i;

    tools_setup(&fixture, "", FALSE);
    hooks.bots = one_bot;
    hooks.dispatch = count_dispatch;
    clawt_mcp_tools_set_grok_hooks(fixture.tools, &hooks, &dispatched, NULL);
    clawt_mcp_tools_set_deliver_func(fixture.tools, fake_deliver, NULL, NULL);

    for (i = 0; i < G_N_ELEMENTS(rows); i++) {
        g_autofree gchar *arguments = g_strdup_printf(
            "{\"agent_id\":\"grok:scout\",\"body\":\"look\",%s}",
            rows[i].option);
        g_autoptr(JsonNode) request = request_with("clawtilla_message_agent",
                                                   arguments);
        g_autoptr(JsonNode) response = clawt_mcp_tools_call(
            fixture.tools, "chief", NULL, request);
        gboolean is_error = FALSE;

        g_test_message("%s: %s", rows[i].option, text_of(response, &is_error));
        g_assert_true(is_error != rows[i].goes);
        g_assert_cmpuint(dispatched, ==, rows[i].goes ? 1 : 0);
    }

    tools_teardown(&fixture);
}

/* ── The daemon's ask loop ────────────────────────────────────────── */

typedef struct {
    gchar        *dir;
    GMainContext *context;
    ClawtDaemon  *daemon;
} DaemonFixture;

static void
daemon_setup(DaemonFixture *fixture)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *yaml = NULL;

    fixture->dir = g_dir_make_tmp("clawt-policy-d-XXXXXX", NULL);
    path = g_build_filename(fixture->dir, "config.yaml", NULL);
    yaml = g_strdup_printf("daemon:\n  tailscale: false\n  state_dir: \"%s/state\"\n"
                           "  socket: \"%s/d.sock\"\n  automation_dir: \"%s/pods\"\n"
                           "defaults:\n  workspace_root: \"%s/agents\"\n"
                           "  policy:\n    ask_timeout_seconds: 1\n"
                           "    reviewer: ollama\n"
                           "agents:\n  - id: worker\n    runtime:\n      autostart: false\n",
                           fixture->dir, fixture->dir, fixture->dir, fixture->dir);
    g_assert_true(g_file_set_contents(path, yaml, -1, &error));
    fixture->context = g_main_context_new();
    fixture->daemon = clawt_daemon_new(path, fixture->context);
    g_assert_true(clawt_daemon_start(fixture->daemon, NULL));
}

static void
daemon_teardown(DaemonFixture *fixture)
{
    clawt_daemon_stop(fixture->daemon);
    clawt_test_daemon_stopped();
    g_clear_object(&fixture->daemon);
    while (g_main_context_iteration(fixture->context, FALSE))
        ;
    g_clear_pointer(&fixture->context, g_main_context_unref);
    clawt_test_remove_tree(fixture->dir);
    g_free(fixture->dir);
}

typedef struct {
    gboolean  replied;
    gboolean  allowed;
    gchar    *refusal;
} Reply;

static void
on_reply(gboolean allowed, const gchar *refusal, gpointer data)
{
    Reply *reply = data;

    reply->replied = TRUE;
    reply->allowed = allowed;
    reply->refusal = g_strdup(refusal);
}

/* The only open decision's id, which the ask loop generated. */
static gchar *
open_decision_id(ClawtDaemon *daemon)
{
    g_autoptr(GPtrArray) open = clawt_decision_store_list(daemon->decisions, TRUE);

    g_assert_cmpuint(open->len, ==, 1);
    return g_strdup(clawt_decision_get_id(g_ptr_array_index(open, 0)));
}

static void
test_daemon_ask_answered(void)
{
    DaemonFixture fixture = { 0 };
    Reply reply = { FALSE, FALSE, NULL };
    g_autofree gchar *id = NULL;
    g_autofree gchar *payload = NULL;
    g_autoptr(JsonNode) frame = NULL;
    g_autoptr(JsonNode) answered = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();

    daemon_setup(&fixture);
    clawt_daemon_policy_request(fixture.daemon, "worker", "Bash", CLAWT_ACTION_EXEC,
                                CLAWT_POLICY_ASK, "exec=ask", "Bash {\"command\":\"ls\"}",
                                on_reply, &reply);
    g_assert_false(reply.replied);

    id = open_decision_id(fixture.daemon);
    g_assert_true(g_str_has_prefix(id, "policy-"));

    payload = g_strdup_printf("{\"decision\":\"%s\",\"answer\":\"approve\"}", id);
    g_assert_true(json_parser_load_from_data(parser, payload, -1, NULL));
    frame = clawt_ipc_request_new("decision.answer", "t1");
    clawt_ipc_frame_set_payload(frame, json_node_copy(json_parser_get_root(parser)));
    answered = clawt_daemon_handle_request(fixture.daemon, frame);

    g_assert_true(reply.replied);
    g_assert_true(reply.allowed);
    g_assert_null(reply.refusal);

    daemon_teardown(&fixture);
}

/* Nobody answers: DEFAULTED, not answered, and the call is refused. */
static void
test_daemon_ask_defaults(void)
{
    DaemonFixture fixture = { 0 };
    Reply reply = { FALSE, FALSE, NULL };
    g_autofree gchar *id = NULL;
    g_autoptr(ClawtDecision) settled = NULL;

    daemon_setup(&fixture);
    clawt_daemon_policy_request(fixture.daemon, "worker", "Bash", CLAWT_ACTION_EXEC,
                                CLAWT_POLICY_ASK, "exec=ask", "Bash", on_reply, &reply);
    id = open_decision_id(fixture.daemon);

    g_usleep(2100 * 1000);            /* past the one-second deadline */
    clawt_daemon_policy_tick(fixture.daemon);

    g_assert_true(reply.replied);
    g_assert_false(reply.allowed);
    g_assert_nonnull(strstr(reply.refusal, "Nobody answered"));

    settled = clawt_decision_store_get(fixture.daemon->decisions, id);
    g_assert_cmpint(clawt_decision_get_state(settled), ==, CLAWT_DECISION_DEFAULTED);
    g_assert_cmpstr(clawt_decision_get_answer(settled), ==, "deny");

    g_free(reply.refusal);
    daemon_teardown(&fixture);
}

/*
 * A turn that ends without the ask being answered -- interrupted, stopped
 * -- takes its ask with it: dismissed, the waiter told no. Two agents,
 * because it is keyed: the other agent's ask stays open. Found live, with
 * an Approve button still offered on a turn that had been stopped.
 */
static void
test_ask_withdrawn_when_turn_ends(void)
{
    DaemonFixture fixture = { 0 };
    Reply mine = { FALSE, FALSE, NULL };
    Reply theirs = { FALSE, FALSE, NULL };
    g_autoptr(GPtrArray) open = NULL;

    daemon_setup(&fixture);
    clawt_daemon_policy_request(fixture.daemon, "worker", "Bash", CLAWT_ACTION_EXEC,
                                CLAWT_POLICY_ASK, "exec=ask", "Bash", on_reply, &mine);
    clawt_daemon_policy_request(fixture.daemon, "other", "Bash", CLAWT_ACTION_EXEC,
                                CLAWT_POLICY_ASK, "exec=ask", "Bash", on_reply, &theirs);
    open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);
    g_assert_cmpuint(open->len, ==, 2);
    g_clear_pointer(&open, g_ptr_array_unref);

    clawt_daemon_turn_settle(fixture.daemon, "worker");

    g_assert_true(mine.replied);
    g_assert_false(mine.allowed);
    g_assert_false(theirs.replied);
    open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);
    g_assert_cmpuint(open->len, ==, 1);
    g_assert_cmpstr(clawt_decision_get_agent(g_ptr_array_index(open, 0)), ==, "other");

    g_free(mine.refusal);
    daemon_teardown(&fixture);
    g_free(theirs.refusal);
}

/*
 * A reviewer that answers when the test says, whatever became of the call:
 * a verdict already on the wire is not stopped by a cancel.
 */
typedef struct {
    GObject    parent;
    GPtrArray *asked;   /* GTasks, in the order asked */
} SlowDecider;
typedef struct { GObjectClass parent_class; } SlowDeciderClass;

static GType slow_decider_get_type(void);

static void
slow_decide_async(AiDecider *decider, AiDecisionRequest *request,
                  GCancellable *cancellable, GAsyncReadyCallback callback,
                  gpointer data)
{
    GTask *task = g_task_new(decider, cancellable, callback, data);

    g_task_set_check_cancellable(task, FALSE);
    g_task_set_task_data(task, g_object_ref(request), g_object_unref);
    g_ptr_array_add(((SlowDecider *)decider)->asked, task);
}

static AiDecisionResponse *
slow_decide_finish(AiDecider *decider, GAsyncResult *result, GError **error)
{
    (void)decider;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
slow_decider_iface(AiDeciderInterface *iface)
{
    iface->decide_async = slow_decide_async;
    iface->decide_finish = slow_decide_finish;
}

G_DEFINE_TYPE_WITH_CODE(SlowDecider, slow_decider, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_DECIDER,
                                              slow_decider_iface))

static void
slow_decider_init(SlowDecider *self)
{
    self->asked = g_ptr_array_new_with_free_func(g_object_unref);
}

static void
slow_decider_finalize(GObject *object)
{
    g_ptr_array_unref(((SlowDecider *)object)->asked);
    G_OBJECT_CLASS(slow_decider_parent_class)->finalize(object);
}

static void
slow_decider_class_init(SlowDeciderClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = slow_decider_finalize;
}

/* The verdict on call @i: how well it fits. */
static void
slow_decider_answer(SlowDecider *self, guint i, const gchar *fits)
{
    GTask *task = g_ptr_array_index(self->asked, i);
    g_autofree gchar *json = g_strdup_printf(
        "{\"model\":\"test\",\"answers\":{\"fits\":"
        "{\"type\":\"noul\",\"noul\":%s}}}", fits);
    g_autoptr(GError) error = NULL;
    AiDecisionResponse *response = ai_decision_response_new_from_json(
        g_task_get_task_data(task), json, 1.0, &error);

    g_assert_no_error(error);
    g_task_return_pointer(task, response, g_object_unref);
}

/* Whether any file under @dir holds @needle; sockets are passed over. */
static gboolean
tree_holds(const gchar *dir, const gchar *needle)
{
    g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
    const gchar *name;

    while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
        g_autofree gchar *path = g_build_filename(dir, name, NULL);
        g_autofree gchar *text = NULL;
        gsize length = 0;

        if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
            if (tree_holds(path, needle))
                return TRUE;
        } else if (g_file_test(path, G_FILE_TEST_IS_REGULAR) &&
                   g_file_get_contents(path, &text, &length, NULL) &&
                   memmem(text, length, needle, strlen(needle)) != NULL) {
            return TRUE;
        }
    }

    return FALSE;
}

/* decision.reveal of @id: the text, or %NULL when it is refused. */
static gchar *
reveal(DaemonFixture *fixture, const gchar *id)
{
    g_autoptr(JsonNode) frame = clawt_ipc_request_new("decision.reveal", "r");
    g_autoptr(JsonNode) reply = NULL;

    clawt_ipc_frame_set_payload(frame,
                                clawt_ipc_payload_new("decision", id, NULL));
    reply = clawt_daemon_handle_request(fixture->daemon, frame);
    if (clawt_ipc_frame_is_error(reply))
        return NULL;
    return g_strdup(json_object_get_string_member(
        clawt_ipc_frame_get_payload(reply), "text"));
}

/*
 * A call with a value masked in it (#1034): the reviewer is not asked, a
 * person is, and is told so.  What was masked is the operator's to see
 * while the call waits, and is nowhere on disk and nowhere afterwards.
 */
static void
test_a_masked_call_goes_to_a_person(void)
{
    DaemonFixture fixture = { 0 };
    Reply reply = { FALSE, FALSE, NULL };
    Reply other = { FALSE, FALSE, NULL };
    SlowDecider *reviewer = g_object_new(slow_decider_get_type(), NULL);
    g_autoptr(JsonObject) arguments = json_object_new();
    g_autofree gchar *plain = NULL;
    g_autofree gchar *summary = NULL;
    g_autofree gchar *id = NULL;
    g_autofree gchar *shown = NULL;
    g_autofree gchar *after = NULL;
    g_autoptr(ClawtDecision) asked = NULL;

    json_object_set_string_member(arguments, "command",
                                  "curl -u bob:hunter2x https://example.org");
    summary = clawt_policy_describe_call_full("Bash", arguments, &plain);
    g_assert_nonnull(plain);
    g_assert_null(strstr(summary, "hunter2x"));

    daemon_setup(&fixture);
    fixture.daemon->policy_decider = g_object_ref(G_OBJECT(reviewer));
    clawt_daemon_policy_request_masked(fixture.daemon, "worker", "Bash",
        CLAWT_ACTION_EXEC, CLAWT_POLICY_REVIEW, "exec=review", summary, plain,
        on_reply, &reply);

    g_assert_cmpuint(reviewer->asked->len, ==, 0);
    g_assert_false(reply.replied);
    id = open_decision_id(fixture.daemon);
    asked = clawt_decision_store_get(fixture.daemon->decisions, id);
    g_test_message("%s", clawt_decision_get_question(asked));
    g_assert_nonnull(strstr(clawt_decision_get_question(asked),
                            CLAWT_POLICY_MASKED_NOTICE));
    g_assert_true(clawt_decision_is_masked(asked));
    g_assert_true(clawt_decision_can_reveal(asked));

    shown = reveal(&fixture, id);
    g_assert_cmpstr(shown, ==, plain);
    g_assert_null(reveal(&fixture, "policy-none"));
    g_assert_false(tree_holds(fixture.dir, "hunter2x"));

    /* One whose caller said nothing of a mask is known by the text. */
    clawt_daemon_policy_request(fixture.daemon, "other", "Bash",
        CLAWT_ACTION_EXEC, CLAWT_POLICY_REVIEW, "exec=review", summary,
        on_reply, &other);
    g_assert_cmpuint(reviewer->asked->len, ==, 0);
    clawt_daemon_policy_abandon(fixture.daemon, "other");

    /* Settled: gone, with the wait that held it. */
    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("decision.answer",
                                                          "a");
        g_autoptr(JsonNode) answered = NULL;

        clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
            "decision", id, "answer", "approve", NULL));
        answered = clawt_daemon_handle_request(fixture.daemon, frame);
        g_assert_false(clawt_ipc_frame_is_error(answered));
    }
    g_assert_true(reply.allowed);
    after = reveal(&fixture, id);
    g_assert_null(after);
    g_assert_false(tree_holds(fixture.dir, "hunter2x"));

    g_free(reply.refusal);
    g_free(other.refusal);
    daemon_teardown(&fixture);
    g_object_unref(reviewer);
}

/*
 * A secret the card shows, since what follows it could run, is not for the
 * reviewer either, and is gone from the store's file once it is answered
 * (#1034).  A call with none still goes to the reviewer.
 */
static void
test_a_shown_secret_goes_to_a_person(void)
{
    DaemonFixture fixture = { 0 };
    Reply reply = { FALSE, FALSE, NULL };
    Reply other = { FALSE, FALSE, NULL };
    SlowDecider *reviewer = g_object_new(slow_decider_get_type(), NULL);
    g_autoptr(JsonObject) arguments = json_object_new();
    g_autofree gchar *plain = NULL;
    g_autofree gchar *summary = NULL;
    g_autofree gchar *id = NULL;
    g_autoptr(ClawtDecision) asked = NULL;
    g_autoptr(ClawtDecision) settled = NULL;

    json_object_set_string_member(arguments, "command",
        "export API_TOKEN=hunter2hunter2; curl -H \"X: $API_TOKEN\" h");
    summary = clawt_policy_describe_call_full("Bash", arguments, &plain);
    g_assert_null(plain);
    g_assert_nonnull(strstr(summary, "hunter2hunter2"));

    daemon_setup(&fixture);
    fixture.daemon->policy_decider = g_object_ref(G_OBJECT(reviewer));
    clawt_daemon_policy_request_masked(fixture.daemon, "worker", "Bash",
        CLAWT_ACTION_EXEC, CLAWT_POLICY_REVIEW, "exec=review", summary, NULL,
        on_reply, &reply);
    g_assert_cmpuint(reviewer->asked->len, ==, 0);
    g_assert_false(reply.replied);
    id = open_decision_id(fixture.daemon);
    asked = clawt_decision_store_get(fixture.daemon->decisions, id);
    g_assert_nonnull(strstr(clawt_decision_get_question(asked),
                            "hunter2hunter2"));

    {
        g_autoptr(JsonNode) frame = clawt_ipc_request_new("decision.answer",
                                                          "a");
        g_autoptr(JsonNode) answered = NULL;

        clawt_ipc_frame_set_payload(frame, clawt_ipc_payload_new(
            "decision", id, "answer", "approve", NULL));
        answered = clawt_daemon_handle_request(fixture.daemon, frame);
        g_assert_false(clawt_ipc_frame_is_error(answered));
    }
    g_assert_true(reply.allowed);
    settled = clawt_decision_store_get(fixture.daemon->decisions, id);
    g_test_message("%s", clawt_decision_get_question(settled));
    g_assert_null(strstr(clawt_decision_get_question(settled),
                         "hunter2hunter2"));
    g_assert_nonnull(strstr(clawt_decision_get_question(settled), "API_TOKEN"));

    clawt_daemon_policy_request(fixture.daemon, "other", "Bash",
        CLAWT_ACTION_EXEC, CLAWT_POLICY_REVIEW, "exec=review", "Bash: ls -l",
        on_reply, &other);
    g_assert_cmpuint(reviewer->asked->len, ==, 1);
    slow_decider_answer(reviewer, 0, "0.99");
    /* asked outside the daemon's loop, so answered on the default one */
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_true(other.allowed);
    g_ptr_array_set_size(reviewer->asked, 0);

    g_free(reply.refusal);
    g_free(other.refusal);
    daemon_teardown(&fixture);
    g_object_unref(reviewer);
}

/*
 * A review is withdrawn with the turn too, and what the reviewer says
 * afterwards neither runs the call nor asks a person about it.  Another
 * agent's review goes on, and a daemon that stops answers what is left.
 */
static void
test_review_withdrawn_when_turn_ends(void)
{
    static const gchar *const agents[] = { "worker", "worker", "other",
                                           "other" };
    DaemonFixture fixture = { 0 };
    Reply replies[4] = { { FALSE, FALSE, NULL } };
    SlowDecider *reviewer = g_object_new(slow_decider_get_type(), NULL);
    g_autoptr(GPtrArray) open = NULL;
    guint i;

    daemon_setup(&fixture);
    fixture.daemon->policy_decider = g_object_ref(G_OBJECT(reviewer));
    g_main_context_push_thread_default(fixture.context);
    for (i = 0; i < G_N_ELEMENTS(agents); i++)
        clawt_daemon_policy_request(fixture.daemon, agents[i], "Bash",
                                    CLAWT_ACTION_EXEC, CLAWT_POLICY_REVIEW,
                                    "exec=review", "Bash", on_reply,
                                    &replies[i]);
    g_main_context_pop_thread_default(fixture.context);
    g_assert_cmpuint(reviewer->asked->len, ==, 4);

    clawt_daemon_turn_settle(fixture.daemon, "worker");
    for (i = 0; i < 2; i++) {
        g_assert_true(replies[i].replied);
        g_assert_false(replies[i].allowed);
        g_assert_nonnull(strstr(replies[i].refusal, "turn that asked ended"));
        g_assert_true(g_cancellable_is_cancelled(g_task_get_cancellable(
            g_ptr_array_index(reviewer->asked, i))));
        replies[i].replied = FALSE;
    }
    g_assert_false(replies[2].replied);

    /* one yes and one doubt too late, and one yes in time */
    slow_decider_answer(reviewer, 0, "0.99");
    slow_decider_answer(reviewer, 1, "0.10");
    slow_decider_answer(reviewer, 2, "0.99");
    while (g_main_context_iteration(fixture.context, FALSE))
        ;
    g_assert_false(replies[0].replied);
    g_assert_false(replies[1].replied);
    g_assert_true(replies[2].allowed);
    open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);
    g_assert_cmpuint(open->len, ==, 0);

    clawt_daemon_stop(fixture.daemon);
    clawt_test_daemon_stopped();
    g_assert_true(replies[3].replied);
    g_assert_false(replies[3].allowed);
    slow_decider_answer(reviewer, 3, "0.10");
    while (g_main_context_iteration(fixture.context, FALSE))
        ;

    for (i = 0; i < G_N_ELEMENTS(replies); i++)
        g_free(replies[i].refusal);
    /* each task holds the reviewer that keeps it */
    g_ptr_array_set_size(reviewer->asked, 0);
    g_object_unref(reviewer);
    daemon_teardown(&fixture);
}

/*
 * An ask outlives the daemon that posted it -- decisions are on disk --
 * but its waiter does not. The next daemon dismisses it rather than
 * showing an Approve nothing would act on. Found live, by restarting a
 * daemon with an ask open.
 */
static void
test_ask_dismissed_after_restart(void)
{
    DaemonFixture fixture = { 0 };
    Reply reply = { FALSE, FALSE, NULL };
    g_autofree gchar *id = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(ClawtDecision) stopped = NULL;
    g_autoptr(ClawtDecision) after = NULL;

    daemon_setup(&fixture);
    clawt_daemon_policy_request(fixture.daemon, "worker", "Bash", CLAWT_ACTION_EXEC,
                                CLAWT_POLICY_ASK, "exec=ask",
                                "Bash: export API_TOKEN=hunter2hunter2; x",
                                on_reply, &reply);
    id = open_decision_id(fixture.daemon);
    g_assert_true(tree_holds(fixture.dir, "hunter2hunter2"));

    /*
     * Settled by the daemon that stops, and out of its files while the
     * store is still open: the next start may be long in coming (#1034).
     */
    clawt_daemon_stop(fixture.daemon);
    clawt_test_daemon_stopped();
    g_assert_true(reply.replied);
    stopped = clawt_decision_store_get(fixture.daemon->decisions, id);
    g_assert_cmpint(clawt_decision_get_state(stopped), ==,
                    CLAWT_DECISION_DISMISSED);
    g_assert_false(tree_holds(fixture.dir, "hunter2hunter2"));
    g_clear_object(&fixture.daemon);

    /* The same state directory, a new daemon, and one ask left by a kill. */
    {
        g_autofree gchar *db = g_build_filename(fixture.dir, "state",
                                                "decisions.db", NULL);
        g_autoptr(ClawtDecisionStore) store = clawt_decision_store_new(db,
                                                                       NULL);
        g_autoptr(ClawtDecision) left = clawt_decision_new(id, "worker",
            "Bash: export API_TOKEN=hunter2hunter2; x");
        g_autofree gchar *posted = clawt_decision_store_post(store, left,
                                                             NULL);

        g_assert_nonnull(posted);
    }
    g_assert_true(tree_holds(fixture.dir, "hunter2hunter2"));
    path = g_build_filename(fixture.dir, "config.yaml", NULL);
    fixture.daemon = clawt_daemon_new(path, fixture.context);
    g_assert_true(clawt_daemon_start(fixture.daemon, NULL));

    after = clawt_decision_store_get(fixture.daemon->decisions, id);
    g_assert_nonnull(after);
    g_assert_cmpint(clawt_decision_get_state(after), ==, CLAWT_DECISION_DISMISSED);
    g_assert_false(tree_holds(fixture.dir, "hunter2hunter2"));

    g_free(reply.refusal);
    daemon_teardown(&fixture);
}

/* A decision an agent asked for itself defaults too, and is said to have. */
static void
test_agent_decision_defaults(void)
{
    DaemonFixture fixture = { 0 };
    g_autoptr(ClawtDecision) question = clawt_decision_new(NULL, "worker", "Which?");
    g_autofree gchar *id = NULL;
    g_autoptr(ClawtDecision) settled = NULL;
    static const gchar * const options[] = { "a", "b", NULL };

    daemon_setup(&fixture);
    clawt_decision_set_options(question, options);
    clawt_decision_set_default(question, "a", "the safer one");
    clawt_decision_set_reversible_until(question, g_get_real_time() / G_USEC_PER_SEC - 1);
    id = clawt_decision_store_post(fixture.daemon->decisions, question, NULL);

    clawt_daemon_policy_tick(fixture.daemon);
    settled = clawt_decision_store_get(fixture.daemon->decisions, id);
    g_assert_cmpint(clawt_decision_get_state(settled), ==, CLAWT_DECISION_DEFAULTED);
    g_assert_cmpstr(clawt_decision_get_answer(settled), ==, "a");

    daemon_teardown(&fixture);
}

static void
test_hand_back_refuses_and_files(void)
{
    DaemonFixture fixture = { 0 };
    Reply reply = { FALSE, FALSE, NULL };
    g_autoptr(GPtrArray) open = NULL;

    daemon_setup(&fixture);
    clawt_daemon_policy_request(fixture.daemon, "worker", "clawtilla_create_agent",
                                CLAWT_ACTION_FLEET_ADMIN, CLAWT_POLICY_HAND_BACK,
                                "fleet_admin=hand_back", "clawtilla_create_agent {}",
                                on_reply, &reply);
    g_assert_true(reply.replied);
    g_assert_false(reply.allowed);
    g_assert_nonnull(strstr(reply.refusal, "Handed to the operator"));

    open = clawt_decision_store_list(fixture.daemon->decisions, TRUE);
    g_assert_cmpuint(open->len, ==, 1);

    g_free(reply.refusal);
    daemon_teardown(&fixture);
}

/* ── The hook's settings ──────────────────────────────────────────── */

static void
test_hook_settings_follow_rules(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-policy-h-XXXXXX", NULL);
    g_autofree gchar *yaml = g_strdup_printf(
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "agents:\n  - id: ruled\n    policy:\n      rules: [\"exec=ask\"]\n"
        "  - id: free\n    model:\n      provider: codex-cli\n",
        dir);
    g_autoptr(ClawtConfig) config = load(yaml);
    g_autofree gchar *state = g_build_filename(dir, "state", NULL);
    g_autofree gchar *settings = clawt_workspace_claude_settings_path(state);
    g_autofree gchar *contents = NULL;
    g_autofree gchar *rendered = NULL;
    g_autofree gchar *rendered_path = g_build_filename(dir, "rendered.yaml", NULL);
    g_autoptr(LcConfig) parsed = lc_config_new();
    ClawtAgentConfig *ruled = clawt_config_get_agent(config, "ruled");
    ClawtAgentConfig *free_agent = clawt_config_get_agent(config, "free");

    g_assert_true(clawt_workspace_scaffold(ruled, &error));
    clawt_workspace_write_mcp_config(config, ruled, "/run/d.sock", state, &error);
    g_assert_no_error(error);
    g_assert_true(g_file_get_contents(settings, &contents, NULL, NULL));
    g_assert_nonnull(strstr(contents, "\"PreToolUse\""));
    g_assert_nonnull(strstr(contents, "policy-hook --agent 'ruled'"));

    rendered = clawt_config_render_agent(config, ruled, "/tmp/s.sock", state, NULL);
    g_assert_true(g_file_set_contents(rendered_path, rendered, -1, NULL));
    g_assert_true(lc_config_load_from_path(parsed, rendered_path, &error));
    g_assert_cmpstr(lc_config_get_ai_claude_settings(parsed), ==, settings);

    /*
     * No rules: no file, no setting. The free agent pays nothing per call.
     * Not Claude Code, so not given the background-task switch either:
     * see test_claude_settings_turn_off_background_tasks().
     */
    g_assert_true(clawt_workspace_scaffold(free_agent, &error));
    g_assert_true(clawt_workspace_write_mcp_config(config, free_agent, "/run/d.sock", state,
                                                   &error));
    g_assert_false(g_file_test(settings, G_FILE_TEST_EXISTS));
    g_clear_pointer(&rendered, g_free);
    rendered = clawt_config_render_agent(config, free_agent, "/tmp/s.sock", state, NULL);
    g_assert_null(strstr(rendered, "settings_path"));

    clawt_test_remove_tree(dir);
}

/*
 * Every agent that runs Claude Code gets settings, rules or not, and the
 * settings turn the CLI's background tasks off.
 *
 * A background job keeps the CLI's turn open after its `result`: the run
 * reads on, for up to background_wait_ms, and nothing else reaches that
 * session meanwhile -- the largest single cause of late messages on a
 * real fleet (#36).  CLAUDE_CODE_DISABLE_BACKGROUND_TASKS takes
 * `run_in_background` off Bash and the sub-agent tools and stops the CLI
 * moving a slow command to the background at its timeout.  It goes in the
 * settings' `env`, which Claude Code applies at start, so it reaches the
 * CLI under either runtime.  A CLI that is not Claude Code is left alone.
 */
static JsonObject *
settings_root(JsonParser *parser, const gchar *path)
{
    g_autoptr(GError) error = NULL;

    g_assert_true(json_parser_load_from_file(parser, path, &error));
    g_assert_no_error(error);
    return json_node_get_object(json_parser_get_root(parser));
}

static void
test_claude_settings_turn_off_background_tasks(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-policy-b-XXXXXX", NULL);
    g_autofree gchar *yaml = g_strdup_printf(
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "agents:\n"
        "  - id: plain\n"
        "  - id: ruled\n    policy:\n      rules: [\"exec=ask\"]\n"
        "  - id: other\n    model:\n      provider: codex-cli\n",
        dir);
    g_autoptr(ClawtConfig) config = load(yaml);
    const gchar *ids[] = { "plain", "ruled" };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(ids); i++) {
        g_autofree gchar *state = g_build_filename(dir, "state", ids[i], NULL);
        g_autofree gchar *settings = clawt_workspace_claude_settings_path(state);
        g_autofree gchar *rendered_path = g_build_filename(state, "rendered.yaml", NULL);
        g_autofree gchar *rendered = NULL;
        g_autoptr(JsonParser) parser = json_parser_new();
        g_autoptr(LcConfig) parsed = lc_config_new();
        ClawtAgentConfig *agent = clawt_config_get_agent(config, ids[i]);
        JsonObject *root;
        JsonObject *env;

        g_assert_true(clawt_workspace_scaffold(agent, &error));
        g_assert_true(clawt_workspace_write_mcp_config(config, agent, "/run/d.sock",
                                                       state, &error));
        g_assert_no_error(error);

        /* Failed before the fix for "plain": no rules, so no file at all. */
        g_assert_true(g_file_test(settings, G_FILE_TEST_EXISTS));
        root = settings_root(parser, settings);
        g_assert_true(json_object_has_member(root, "env"));
        env = json_object_get_object_member(root, "env");
        g_assert_cmpstr(json_object_get_string_member(env,
                            "CLAUDE_CODE_DISABLE_BACKGROUND_TASKS"), ==, "1");

        /* The hook still follows the rules alone. */
        g_assert_cmpint(json_object_has_member(root, "hooks"), ==,
                        g_strcmp0(ids[i], "ruled") == 0);

        /* And the CLI is told where the settings are. */
        rendered = clawt_config_render_agent(config, agent, "/tmp/s.sock", state, NULL);
        g_assert_true(g_file_set_contents(rendered_path, rendered, -1, NULL));
        g_assert_true(lc_config_load_from_path(parsed, rendered_path, &error));
        g_assert_no_error(error);
        g_assert_cmpstr(lc_config_get_ai_claude_settings(parsed), ==, settings);

        /* The safety net stays: 0 would mean no limit in ai-glib. */
        g_assert_cmpint(lc_config_get_ai_background_wait_ms(parsed), ==, 1800000);
    }

    /* Not Claude Code, no rules: no file, no setting, as before. */
    {
        g_autofree gchar *state = g_build_filename(dir, "state", "other", NULL);
        g_autofree gchar *settings = clawt_workspace_claude_settings_path(state);
        g_autofree gchar *rendered = NULL;
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "other");

        g_assert_true(clawt_workspace_scaffold(agent, &error));
        g_assert_true(clawt_workspace_write_mcp_config(config, agent, "/run/d.sock",
                                                       state, &error));
        g_assert_no_error(error);
        g_assert_false(g_file_test(settings, G_FILE_TEST_EXISTS));
        rendered = clawt_config_render_agent(config, agent, "/tmp/s.sock", state, NULL);
        g_assert_null(strstr(rendered, "settings_path"));
    }

    clawt_test_remove_tree(dir);
}

/*
 * The settings carry --offline-reads only for an agent whose rules
 * already allow every local read, so the hook's answer with no daemon to
 * ask is the one the daemon would have given.  A rule on reads, a rule on
 * one of them by name, or federation -- whose caps only the daemon knows
 * -- leave the flag off, and the hook fails closed as before.
 */
static gchar *
hook_command_for(const gchar *yaml_tail, const gchar *agent_id)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-policy-o-XXXXXX", NULL);
    g_autofree gchar *yaml = g_strdup_printf(
        "defaults:\n  workspace_root: \"%s/agents\"\n%s", dir, yaml_tail);
    g_autoptr(ClawtConfig) config = load(yaml);
    g_autofree gchar *state = g_build_filename(dir, "state", agent_id, NULL);
    g_autofree gchar *settings = clawt_workspace_claude_settings_path(state);
    ClawtAgentConfig *agent = clawt_config_get_agent(config, agent_id);
    gchar *contents = NULL;

    g_assert_nonnull(agent);
    g_assert_true(clawt_workspace_scaffold(agent, &error));
    g_assert_true(clawt_workspace_write_mcp_config(config, agent, "/run/d.sock",
                                                   state, &error));
    g_assert_no_error(error);
    g_assert_true(g_file_get_contents(settings, &contents, NULL, NULL));

    clawt_test_remove_tree(dir);
    return contents;
}

static void
test_hook_reads_offline_only_when_rules_allow(void)
{
    const gchar *agents =
        "agents:\n"
        "  - id: plain\n    policy:\n      rules: [\"exec=ask\"]\n"
        "  - id: careful\n    policy:\n      rules: [\"read=ask\"]\n"
        "  - id: no-grep\n    policy:\n      rules: [\"Grep=deny\", \"exec=ask\"]\n"
        "  - id: web-only\n    policy:\n      rules: [\"WebFetch=deny\"]\n";
    g_autofree gchar *plain = hook_command_for(agents, "plain");
    g_autofree gchar *careful = hook_command_for(agents, "careful");
    g_autofree gchar *no_grep = hook_command_for(agents, "no-grep");
    g_autofree gchar *web_only = hook_command_for(agents, "web-only");
    g_autofree gchar *federated_yaml = g_strdup_printf(
        "federation:\n  enabled: true\n  name: \"here\"\n  owner: \"Owner\"\n%s",
        agents);
    g_autofree gchar *federated = hook_command_for(federated_yaml, "plain");

    g_assert_nonnull(strstr(plain, "policy-hook --agent 'plain'"));
    g_assert_nonnull(strstr(plain, "--offline-reads"));

    /* A rule on a network read is not a rule on a local one. */
    g_assert_nonnull(strstr(web_only, "--offline-reads"));

    g_assert_nonnull(strstr(careful, "policy-hook --agent 'careful'"));
    g_assert_null(strstr(careful, "--offline-reads"));
    g_assert_null(strstr(no_grep, "--offline-reads"));

    g_assert_nonnull(strstr(federated, "policy-hook --agent 'plain'"));
    g_assert_null(strstr(federated, "--offline-reads"));
}

/*
 * The hook's own deadline and Claude Code's timeout, as rendered.
 *
 * Claude Code kills the hook at `timeout` and runs the tool after a
 * killed hook unless `onFailure` says block, so the deadline the hook is
 * given on its command line must fall before it -- for the default ask
 * timeout and for a configured one -- and both must come from the one
 * helper pair the daemon's ask timeout uses.
 */
static void
check_rendered_clocks(const gchar *settings, gint configured)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GError) error = NULL;
    g_autoptr(GRegex) regex = g_regex_new("--deadline ([0-9]+)", 0, 0, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    g_autofree gchar *digits = NULL;
    JsonObject *root;
    JsonArray *pre;
    JsonObject *handler;
    const gchar *command;
    gint64 deadline;
    gint64 timeout;

    g_assert_true(json_parser_load_from_data(parser, settings, -1, &error));
    g_assert_no_error(error);
    root = json_node_get_object(json_parser_get_root(parser));
    pre = json_object_get_array_member(json_object_get_object_member(root, "hooks"),
                                       "PreToolUse");
    handler = json_array_get_object_element(
        json_object_get_array_member(json_array_get_object_element(pre, 0), "hooks"), 0);

    command = json_object_get_string_member(handler, "command");
    timeout = json_object_get_int_member(handler, "timeout");
    g_assert_true(g_regex_match(regex, command, 0, &match));
    digits = g_match_info_fetch(match, 1);
    deadline = g_ascii_strtoll(digits, NULL, 10);

    g_assert_cmpint(deadline, ==, clawt_policy_hook_deadline_seconds(configured));
    g_assert_cmpint(timeout, ==, clawt_policy_hook_timeout_seconds(configured));
    g_assert_cmpint(deadline, <, timeout);

    /* Long enough for a person, and for the daemon's own refusal. */
    g_assert_cmpint(deadline, >, clawt_policy_ask_timeout_seconds(configured) +
                                 CLAWT_POLICY_DEFAULT_TICK_SECONDS);

    /* A hook that fails anyway blocks the call instead of running it. */
    g_assert_cmpstr(json_object_get_string_member(handler, "onFailure"), ==, "block");
}

static void
test_hook_deadline_below_timeout(void)
{
    const gchar *agents =
        "agents:\n"
        "  - id: quick\n    policy:\n      rules: [\"exec=ask\"]\n"
        "      ask_timeout_seconds: 1\n"
        "  - id: plain\n    policy:\n      rules: [\"exec=ask\"]\n";
    g_autofree gchar *quick = hook_command_for(agents, "quick");
    g_autofree gchar *plain = hook_command_for(agents, "plain");
    static const gint configured[] = { -5, 0, 1, 600, 86400, G_MAXINT - 1, G_MAXINT };
    gsize i;

    check_rendered_clocks(quick, 1);
    check_rendered_clocks(plain, 0);

    /* The documented defaults: 630 seconds to answer, killed at 660. */
    g_assert_cmpint(clawt_policy_hook_deadline_seconds(0), ==, 630);
    g_assert_cmpint(clawt_policy_hook_timeout_seconds(0), ==, 660);

    /* The order holds everywhere, overflow included. */
    for (i = 0; i < G_N_ELEMENTS(configured); i++) {
        gint ask = clawt_policy_ask_timeout_seconds(configured[i]);

        g_assert_cmpint(ask, >, 0);
        g_assert_cmpint(clawt_policy_hook_deadline_seconds(configured[i]), >, ask);
        g_assert_cmpint(clawt_policy_hook_deadline_seconds(configured[i]), <,
                        clawt_policy_hook_timeout_seconds(configured[i]));
    }
}

/*
 * A relay that reached the daemon runs a call on a yes and on nothing
 * else (VENTURE #861).  It used to treat every failure but a timeout as
 * an absent daemon and let the call through -- and the agent socket
 * answers policy.check with AUTH for a room the agent has left, so an
 * agent removed from a room mid-turn had every connector call allowed.
 */
static JsonNode *
verdict_reply(const gchar *text)
{
    g_autoptr(JsonParser) parser = json_parser_new();

    g_assert_true(json_parser_load_from_data(parser, text, -1, NULL));

    return json_node_copy(json_parser_get_root(parser));
}

static void
test_relay_verdict_allows_only_a_yes(void)
{
    g_autoptr(GError) auth = g_error_new_literal(CLAWT_ERROR, CLAWT_ERROR_AUTH,
                                                 "not a room of yours");
    g_autoptr(GError) dropped = g_error_new_literal(CLAWT_ERROR,
                                                    CLAWT_ERROR_NOT_CONNECTED,
                                                    "connection lost");
    g_autoptr(JsonNode) yes = verdict_reply("{\"allowed\":true}");
    g_autoptr(JsonNode) no = verdict_reply("{\"allowed\":false,"
                                           "\"reason\":\"a deny rule\"}");
    g_autoptr(JsonNode) silent = verdict_reply("{}");
    g_autoptr(JsonNode) stringly = verdict_reply("{\"allowed\":\"true\"}");
    g_autoptr(JsonNode) array = verdict_reply("[true]");
    gchar *refusal = NULL;

    g_assert_true(clawt_policy_relay_verdict(yes, NULL, "create_issue",
                                             &refusal));
    g_assert_null(refusal);

    g_assert_false(clawt_policy_relay_verdict(no, NULL, "create_issue",
                                              &refusal));
    g_assert_cmpstr(refusal, ==, "a deny rule");
    g_clear_pointer(&refusal, g_free);

    g_assert_false(clawt_policy_relay_verdict(NULL, auth, "create_issue",
                                              &refusal));
    g_assert_nonnull(strstr(refusal, "not a room of yours"));
    g_assert_nonnull(strstr(refusal, "create_issue"));
    g_clear_pointer(&refusal, g_free);

    g_assert_false(clawt_policy_relay_verdict(NULL, dropped, "create_issue",
                                              &refusal));
    g_clear_pointer(&refusal, g_free);

    g_assert_false(clawt_policy_relay_verdict(NULL, NULL, "create_issue",
                                              &refusal));
    g_clear_pointer(&refusal, g_free);

    g_assert_false(clawt_policy_relay_verdict(silent, NULL, "create_issue",
                                              &refusal));
    g_assert_nonnull(refusal);
    g_clear_pointer(&refusal, g_free);

    g_assert_false(clawt_policy_relay_verdict(stringly, NULL, "create_issue",
                                              &refusal));
    g_clear_pointer(&refusal, g_free);

    g_assert_false(clawt_policy_relay_verdict(array, NULL, "create_issue",
                                              NULL));
}

gint
main(gint argc, gchar *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/policy/parse-rule", test_parse_rule);
    g_test_add_func("/policy/local-reads-only", test_local_reads_only);
    g_test_add_func("/policy/hook-reads-offline-only-when-rules-allow",
                    test_hook_reads_offline_only_when_rules_allow);
    g_test_add_func("/policy/first-match-and-fallback", test_first_match_and_fallback);
    g_test_add_func("/policy/bad-rule-shadows", test_bad_rule_shadows);
    g_test_add_func("/policy/native-classes", test_native_classes);
    g_test_add_func("/policy/tools/deny-refuses-at-once", test_deny_refuses_at_once);
    g_test_add_func("/policy/tools/ask-defers-and-runs-on-yes", test_ask_defers_and_runs_on_yes);
    g_test_add_func("/policy/tools/ask-without-inbox-refuses", test_ask_without_inbox_refuses);
    g_test_add_func("/policy/tools/a-condition-s-command-is-exec",
                    test_a_condition_s_command_is_exec);
    g_test_add_func("/policy/tools/a-routine-test-is-exec-when-it-runs-one",
                    test_a_routine_test_is_exec_when_it_runs_one);
    g_test_add_func("/policy/tools/a-long-question-stays-text",
                    test_a_long_question_stays_text);
    g_test_add_func("/policy/tools/deferral-is-judged-in-the-room",
                    test_deferral_is_judged_in_the_room);
    g_test_add_func("/policy/tools/another-fleet-is-not-given-what-it-is-not-told",
                    test_another_fleet_is_not_given_what_it_is_not_told);
    g_test_add_func("/policy/tools/a-bot-is-not-given-what-it-is-not-told",
                    test_a_bot_is_not_given_what_it_is_not_told);
    g_test_add_func("/policy/daemon/ask-answered", test_daemon_ask_answered);
    g_test_add_func("/policy/daemon/ask-defaults", test_daemon_ask_defaults);
    g_test_add_func("/policy/daemon/ask-withdrawn-when-turn-ends",
                    test_ask_withdrawn_when_turn_ends);
    g_test_add_func("/policy/daemon/masked-goes-to-a-person",
                    test_a_masked_call_goes_to_a_person);
    g_test_add_func("/policy/daemon/shown-secret-goes-to-a-person",
                    test_a_shown_secret_goes_to_a_person);
    g_test_add_func("/policy/daemon/review-withdrawn-when-turn-ends",
                    test_review_withdrawn_when_turn_ends);
    g_test_add_func("/policy/daemon/ask-dismissed-after-restart",
                    test_ask_dismissed_after_restart);
    g_test_add_func("/policy/daemon/agent-decision-defaults", test_agent_decision_defaults);
    g_test_add_func("/policy/daemon/hand-back", test_hand_back_refuses_and_files);
    g_test_add_func("/policy/hook-settings-follow-rules", test_hook_settings_follow_rules);
    g_test_add_func("/policy/claude-settings-turn-off-background-tasks",
                    test_claude_settings_turn_off_background_tasks);
    g_test_add_func("/policy/hook-deadline-below-timeout", test_hook_deadline_below_timeout);
    g_test_add_func("/policy/relay-verdict-allows-only-a-yes",
                    test_relay_verdict_allows_only_a_yes);

    return g_test_run();
}
