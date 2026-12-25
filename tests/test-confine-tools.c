/*
 * test-confine-tools.c - computer.confine_tools and the computer's file tools
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * VENTURE #431.  An agent with computer.confine_tools on has its CLI's
 * own shell and file tools taken away and works through
 * clawtilla_computer_read / _write / _edit / _glob / _grep, which run
 * inside its computer.  These tests pin, without a network, podman or a
 * real CLI:
 *
 *   - the key, its fleet default, and that it stays the agent's own on a
 *     shared machine;
 *   - the fail-closed refusals (a CLI or a fallback that cannot confine,
 *     no computer, distrobox, ssh, no workspace mount), as a shadow;
 *   - what is rendered: ai.confine_tools, the prompt that replaces the
 *     "your tools run on the host" one, and the Claude settings' deny
 *     rules, which hold with no hook running;
 *   - the policy refusing the CLI's own tools ahead of the agent's rules;
 *   - the tools: who is offered them, their action classes, read paging,
 *     write through stdin and never argv, edit's uniqueness and
 *     replace_all, glob, grep, deny_paths and a read-only mount;
 *   - that a slow computer does not hold the daemon's loop.
 */

#include <clawtilla.h>

#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>
#include <libreclaw.h>

#include "clawt-test-util.h"

/* ── A computer that records what it was asked ───────────────────── */

#define FAKE_TYPE_COMPUTER (fake_computer_get_type())
G_DECLARE_FINAL_TYPE(FakeComputer, fake_computer, FAKE, COMPUTER, ClawtComputer)

struct _FakeComputer {
    ClawtComputer parent_instance;

    GPtrArray *argvs;     /* each call's argv, joined by \x1f */
    GPtrArray *inputs;    /* each call's stdin, or "" */
    gchar     *answer;    /* the stdout every call returns */
    guint      delay_ms;  /* how long every call takes */
};

G_DEFINE_FINAL_TYPE(FakeComputer, fake_computer, CLAWT_TYPE_COMPUTER)

static ClawtExecResult *
fake_record(FakeComputer *self, const gchar * const *argv, const gchar *input)
{
    g_autofree gchar *joined = g_strjoinv("\x1f", (gchar **)argv);

    if (self->delay_ms > 0)
        g_usleep((gulong)self->delay_ms * 1000);
    g_ptr_array_add(self->argvs, g_steal_pointer(&joined));
    g_ptr_array_add(self->inputs, g_strdup(input != NULL ? input : ""));

    return clawt_exec_result_new(0, self->answer != NULL ? self->answer : "",
                                 "");
}

static ClawtExecResult *
fake_exec(ClawtComputer *computer, const gchar * const *argv,
          const gchar *working_dir, guint timeout, GCancellable *cancellable,
          GError **error)
{
    (void)working_dir;
    (void)timeout;
    (void)cancellable;
    (void)error;
    return fake_record(FAKE_COMPUTER(computer), argv, NULL);
}

static ClawtExecResult *
fake_exec_input(ClawtComputer *computer, const gchar * const *argv,
                const gchar *working_dir, const gchar *input, guint timeout,
                GCancellable *cancellable, GError **error)
{
    (void)working_dir;
    (void)timeout;
    (void)cancellable;
    (void)error;
    return fake_record(FAKE_COMPUTER(computer), argv, input);
}

static ClawtComputerType
fake_type(ClawtComputer *computer)
{
    (void)computer;
    return CLAWT_COMPUTER_CONTAINER;
}

static gchar *
fake_describe(ClawtComputer *computer)
{
    (void)computer;
    return g_strdup("a fake container");
}

static void
fake_computer_finalize(GObject *object)
{
    FakeComputer *self = FAKE_COMPUTER(object);

    g_ptr_array_unref(self->argvs);
    g_ptr_array_unref(self->inputs);
    g_free(self->answer);
    G_OBJECT_CLASS(fake_computer_parent_class)->finalize(object);
}

static void
fake_computer_class_init(FakeComputerClass *klass)
{
    ClawtComputerClass *computer_class = CLAWT_COMPUTER_CLASS(klass);

    G_OBJECT_CLASS(klass)->finalize = fake_computer_finalize;
    computer_class->exec = fake_exec;
    computer_class->exec_input = fake_exec_input;
    computer_class->get_computer_type = fake_type;
    computer_class->describe = fake_describe;
}

static void
fake_computer_init(FakeComputer *self)
{
    self->argvs = g_ptr_array_new_with_free_func(g_free);
    self->inputs = g_ptr_array_new_with_free_func(g_free);
}

/* ── Fixtures ───────────────────────────────────────────────────── */

static ClawtConfig *
load(const gchar *yaml)
{
    g_autoptr(GError) error = NULL;
    ClawtConfig *config = clawt_config_load_from_string(yaml, &error);

    g_assert_no_error(error);
    return config;
}

/*
 * A fleet with one agent "coder" whose agent block is @agent_yaml
 * (indented under it), state and workspaces under @dir.
 */
static ClawtConfig *
fleet(const gchar *dir, const gchar *defaults_yaml, const gchar *agent_yaml)
{
    g_autofree gchar *yaml = g_strdup_printf(
        "daemon:\n  state_dir: \"%s/state\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n%s"
        "agents:\n  - id: coder\n%s",
        dir, dir, defaults_yaml != NULL ? defaults_yaml : "",
        agent_yaml != NULL ? agent_yaml : "");

    return load(yaml);
}

typedef struct {
    gchar             *dir;
    ClawtConfig       *config;
    ClawtAgentManager *agents;
    ClawtTaskManager  *tasks;
    ClawtLoopGuard    *guard;
    ClawtMcpTools     *tools;
} Tools;

static void
tools_setup(Tools *t, const gchar *agent_yaml)
{
    t->dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    t->config = fleet(t->dir, NULL, agent_yaml);
    t->agents = clawt_agent_manager_new(t->config);
    clawt_agent_manager_load(t->agents, NULL);
    t->tasks = clawt_task_manager_new();
    t->guard = clawt_loop_guard_new();
    t->tools = clawt_mcp_tools_new(t->agents, t->tasks, t->guard);
}

static void
tools_teardown(Tools *t)
{
    g_clear_object(&t->tools);
    g_clear_object(&t->guard);
    g_clear_object(&t->tasks);
    g_clear_object(&t->agents);
    g_clear_object(&t->config);
    if (t->dir != NULL)
        clawt_test_remove_tree(t->dir);
    g_clear_pointer(&t->dir, g_free);
}

static const gchar CONFINED[] =
    "    computer:\n      type: container\n      confine_tools: true\n";

static JsonNode *
call(Tools *t, const gchar *tool, const gchar *arguments)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *request = g_strdup_printf(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":%s}}", tool, arguments);

    g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
    return clawt_mcp_tools_call(t->tools, "coder", NULL,
                                json_parser_get_root(parser));
}

/* The text of a tools/call response, and whether it is an error. */
static gchar *
text_of(JsonNode *response, gboolean *is_error)
{
    JsonObject *result = json_object_get_object_member(
        json_node_get_object(response), "result");
    JsonArray *content = json_object_get_array_member(result, "content");

    *is_error = json_object_has_member(result, "isError") &&
                json_object_get_boolean_member(result, "isError");
    return g_strdup(json_object_get_string_member(
        json_array_get_object_element(content, 0), "text"));
}

/* ── The key ────────────────────────────────────────────────────── */

static void
test_key_and_default(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autoptr(ClawtConfig) off = fleet(dir, NULL,
        "    computer:\n      type: container\n");
    g_autoptr(ClawtConfig) fleet_on = fleet(dir,
        "  confine_tools: true\n", "    computer:\n      type: container\n");
    g_autoptr(ClawtConfig) own_off = fleet(dir,
        "  confine_tools: true\n",
        "    computer:\n      type: container\n      confine_tools: false\n");

    g_assert_false(clawt_agent_confine_tools_wanted(
        clawt_config_get_agent(off, "coder")));
    g_assert_true(clawt_agent_confine_tools_wanted(
        clawt_config_get_agent(fleet_on, "coder")));
    g_assert_false(clawt_agent_confine_tools_wanted(
        clawt_config_get_agent(own_off, "coder")));

    clawt_test_remove_tree(dir);
}

/* On a shared machine the key is still the agent's, not the machine's. */
static void
test_key_is_the_agents_on_a_shared_machine(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autofree gchar *yaml = g_strdup_printf(
        "daemon:\n  state_dir: \"%s/state\"\n"
        "defaults:\n  workspace_root: \"%s/agents\"\n"
        "computers:\n  - id: box\n    type: container\n"
        "agents:\n"
        "  - id: coder\n    computer:\n      use: box\n      confine_tools: true\n"
        "  - id: other\n    computer:\n      use: box\n",
        dir, dir);
    g_autoptr(ClawtConfig) config = load(yaml);

    g_assert_true(clawt_agent_confine_tools_wanted(
        clawt_config_get_agent(config, "coder")));
    g_assert_false(clawt_agent_confine_tools_wanted(
        clawt_config_get_agent(config, "other")));
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "coder")));

    clawt_test_remove_tree(dir);
}

/* ── Failing closed ─────────────────────────────────────────────── */

static void
test_refusals_are_shadows(void)
{
    static const struct {
        const gchar *agent;
        const gchar *says;
    } table[] = {
        { "    model:\n      provider: codex-cli\n"
          "    computer:\n      type: container\n      confine_tools: true\n",
          "codex-cli cannot have its own tools taken away" },
        { "    model:\n      provider: antigravity\n"
          "    computer:\n      type: container\n      confine_tools: true\n",
          "antigravity cannot" },
        { "    model:\n      provider: cursor\n"
          "    computer:\n      type: container\n      confine_tools: true\n",
          "cursor cannot" },
        { "    computer:\n      type: none\n      confine_tools: true\n",
          "has no computer" },
        { "    computer:\n      type: distrobox\n      confine_tools: true\n",
          "distrobox shares the home directory" },
        { "    computer:\n      type: ssh\n      confine_tools: true\n"
          "      ssh:\n        host: example.invalid\n",
          "ssh computer cannot see" },
        { "    computer:\n      type: container\n      workspace: false\n"
          "      confine_tools: true\n",
          "needs computer.workspace" },
        { "    model:\n      provider: claude-code\n"
          "      fallbacks:\n        - provider: codex-cli\n          model: gpt-5\n"
          "    computer:\n      type: container\n      confine_tools: true\n",
          "model.fallbacks entry 1" },
    };
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    guint i;

    for (i = 0; i < G_N_ELEMENTS(table); i++) {
        g_autoptr(ClawtConfig) config = fleet(dir, NULL, table[i].agent);
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
        const gchar *reason;

        g_test_message("%s", table[i].agent);
        g_assert_true(clawt_agent_config_is_shadow(agent));
        reason = clawt_agent_config_get_shadow_reason(agent);
        g_assert_nonnull(strstr(reason, "computer.confine_tools"));
        g_assert_nonnull(strstr(reason, table[i].says));
        g_assert_nonnull(strstr(reason, "not run with its own tools"));
    }

    /* From the fleet default, the reason says so. */
    {
        g_autoptr(ClawtConfig) config = fleet(dir, "  confine_tools: true\n",
            "    model:\n      provider: codex-cli\n"
            "    computer:\n      type: container\n");
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");

        g_assert_true(clawt_agent_config_is_shadow(agent));
        g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(agent),
                                "from defaults.confine_tools"));
    }

    clawt_test_remove_tree(dir);
}

/*
 * Whatever the agent can write in must not hold a login directory: the
 * hooks in there are the host CLI's (VENTURE #1030).  @D is the fixture's
 * directory, @H the home directory.
 */
static gchar *
filled_in(const gchar *text, const gchar *dir)
{
    g_auto(GStrv) by_dir = g_strsplit(text, "@D", -1);
    g_autofree gchar *once = g_strjoinv(dir, by_dir);
    g_auto(GStrv) by_home = g_strsplit(once, "@H", -1);

    return g_strjoinv(g_get_home_dir(), by_home);
}

#define BOX "    computer:\n      type: container\n      confine_tools: true\n"
#define HOST "    computer:\n      type: host\n      confine_tools: true\n" \
             "      host:\n        confirm_host_control: true\n"

static void
test_a_login_in_reach_is_a_shadow(void)
{
    static const struct {
        const gchar *agent;
        const gchar *says;    /* NULL: it runs */
        const gchar *cure;
    } table[] = {
        { "    workspace: \"@H\"\n" BOX, "/.claude, where claude-code keeps",
          "give the agent a workspace" },
        { "    model:\n      provider: claude-tmux\n"
          "    workspace: \"@H\"\n" BOX, "/.claude, where claude-", NULL },
        { "    model:\n      provider: grok-build\n"
          "    workspace: \"@H\"\n" BOX, "/.grok, where grok-build", NULL },
        { "    model:\n      provider: opencode\n"
          "    workspace: \"/\"\n" BOX, "/opencode, where opencode", NULL },
        /* A part of one, and one of an account no agent here uses. */
        { "    workspace: \"@H/.claude/hooks\"\n" BOX, "/.claude, where",
          NULL },
        { "    workspace: \"@D/accounts\"\n" BOX,
          "the login directory of account 'spare'", NULL },
        /* Through a link, from either side. */
        { "    workspace: \"@D/link\"\n" BOX, "account 'spare'", NULL },
        { "    workspace: \"@D/holds-a-link\"\n" BOX, "account 'linked'",
          NULL },
        /* The other places it can write in. */
        { BOX "      mounts:\n        - source: \"@D/accounts\"\n"
          "          target: /x\n          mode: rw\n",
          "a folder in computer.mounts", "with mode ro" },
        { HOST "        root: \"@D/accounts\"\n",
          "computer.host.root", "set computer.host.root" },
        { HOST "        allow_paths: [\"@D/accounts\"]\n",
          "computer.host.allow_paths", "take it out" },
        /* A read-only path is only words without bubblewrap. */
        { HOST "      mounts:\n        - source: \"@D/accounts\"\n"
          "          target: /x\n          mode: ro\n",
          "a folder in computer.mounts", NULL },
        /* Its own environment moves the login, relative to where it runs. */
        { BOX "    env:\n      CLAUDE_CONFIG_DIR: \"@D/agents/coder/own\"\n",
          "/agents/coder/own, where claude-code", NULL },
        { BOX "    env:\n      CLAUDE_CONFIG_DIR: own\n",
          "/agents/coder/own, where claude-code", NULL },
        { BOX "    env:\n      HOME: \"@D/agents/coder\"\n",
          "/agents/coder/.claude, where", NULL },
        /* What its CLI is started from. */
        { BOX "      mounts:\n        - source: \"@D/state\"\n"
          "          target: /x\n          mode: rw\n",
          "/state/launch, where clawtilla keeps", NULL },

        { BOX, NULL, NULL },
        { HOST, NULL, NULL },
        { BOX "      mounts:\n        - source: \"@D/accounts\"\n"
          "          target: /x\n          mode: ro\n", NULL, NULL },
        { BOX "      mounts:\n        - source: \"@D/accounts-not\"\n"
          "          target: /x\n          mode: rw\n", NULL, NULL },
        { BOX "    env:\n      CLAUDE_CONFIG_DIR: \"@D/elsewhere\"\n", NULL,
          NULL },
        /* And without the switch it is nobody's business. */
        { "    workspace: \"@H\"\n    computer:\n      type: container\n",
          NULL, NULL },
    };
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autofree gchar *accounts = g_build_filename(dir, "accounts", NULL);
    g_autofree gchar *spare = g_build_filename(accounts, "spare", NULL);
    g_autofree gchar *beside = g_build_filename(dir, "accounts-not", NULL);
    g_autofree gchar *link = g_build_filename(dir, "link", NULL);
    g_autofree gchar *holds = g_build_filename(dir, "holds-a-link", NULL);
    g_autofree gchar *inner = g_build_filename(holds, "login", NULL);
    g_autofree gchar *far = g_build_filename(dir, "far", NULL);
    guint i;

    g_assert_cmpint(g_mkdir_with_parents(spare, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(holds, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(far, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(beside, 0700), ==, 0);
    g_assert_cmpint(symlink(accounts, link), ==, 0);
    g_assert_cmpint(symlink(far, inner), ==, 0);

    for (i = 0; i < G_N_ELEMENTS(table); i++) {
        g_autofree gchar *agent_yaml = filled_in(table[i].agent, dir);
        g_autofree gchar *top = filled_in(
            "  exchange_dir: \"@D/exchange\"\n"
            "accounts:\n"
            "  - id: spare\n    provider: claude-code\n"
            "    config_dir: \"@D/accounts/spare\"\n"
            "  - id: linked\n    provider: claude-code\n"
            "    config_dir: \"@D/holds-a-link/login\"\n", dir);
        g_autoptr(ClawtConfig) config = fleet(dir, top, agent_yaml);
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
        const gchar *reason = clawt_agent_config_get_shadow_reason(agent);

        g_test_message("%s -> %s", agent_yaml, reason);
        if (table[i].says == NULL) {
            g_assert_false(clawt_agent_config_is_shadow(agent));
            continue;
        }
        g_assert_true(clawt_agent_config_is_shadow(agent));
        g_assert_nonnull(strstr(reason, table[i].says));
        g_assert_nonnull(strstr(reason, "turn computer.confine_tools off"));
        if (table[i].cure != NULL)
            g_assert_nonnull(strstr(reason, table[i].cure));
    }

    /* The fleet's folders, and the exchange. */
    {
        g_autofree gchar *top = filled_in(
            "  exchange_dir: \"@D/exchange\"\n"
            "  mounts:\n    - source: \"@D/accounts\"\n"
            "      target: /x\n      mode: rw\n"
            "accounts:\n  - id: spare\n    provider: claude-code\n"
            "    config_dir: \"@D/accounts/spare\"\n", dir);
        g_autofree gchar *shared = filled_in(
            "  exchange_dir: \"@D/accounts\"\n"
            "accounts:\n  - id: spare\n    provider: claude-code\n"
            "    config_dir: \"@D/accounts/spare\"\n", dir);
        g_autoptr(ClawtConfig) one = fleet(dir, top, BOX);
        g_autoptr(ClawtConfig) two = fleet(dir, shared, BOX);

        g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(
            clawt_config_get_agent(one, "coder")), "defaults.mounts"));
        g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(
            clawt_config_get_agent(two, "coder")), "defaults.exchange_dir"));
    }

    clawt_test_remove_tree(dir);
}

/* A link at @D/@link to @D/@to, with what is above both. */
static void
link_to(const gchar *dir, const gchar *link, const gchar *to)
{
    g_autofree gchar *at = g_build_filename(dir, link, NULL);
    g_autofree gchar *above = g_path_get_dirname(at);
    g_autofree gchar *target = g_build_filename(dir, to, NULL);
    g_autofree gchar *beside = g_path_get_dirname(target);

    g_assert_cmpint(g_mkdir_with_parents(above, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(beside, 0700), ==, 0);
    g_assert_cmpint(symlink(target, at), ==, 0);
}

#define VM "    computer:\n      type: vm\n      confine_tools: true\n"
#define MOUNT(source, target, mode) \
    "        - source: \"@D/" source "\"\n          target: " target "\n" \
    "          mode: " mode "\n"
#define DOTS "      mounts:\n" MOUNT("dots", "/x", "rw")

/*
 * Where the links in a login lead counts like the login itself, and what
 * the agent's computer really keeps read-only does not (VENTURE #1030).
 */
static void
test_a_linked_login_is_a_shadow(void)
{
    static const struct {
        const gchar *login;   /* the account's, in @D */
        const gchar *agent;
        const gchar *says;    /* NULL: nothing is wrong with it */
        const gchar *cure;
        const gchar *not_said;
    } table[] = {
        /* settings.json is a link into a directory shared writable */
        { "stow", BOX DOTS, "stow/settings.json is a link to",
          "source @D/dots/claude, target /x/claude and mode ro", NULL },
        { "stow", BOX DOTS MOUNT("dots/claude", "/x/claude", "ro"), NULL,
          NULL, NULL },
        { "stow", BOX DOTS MOUNT("dots/claude", "/y", "ro"),
          "is a link to", NULL, NULL },
        { "stow", BOX DOTS MOUNT("dots/claude", "/x/claude", "rw"),
          "is a link to", NULL, NULL },
        { "stow", BOX "      mounts:\n" MOUNT("dots", "/x", "ro"), NULL,
          NULL, NULL },
        /* a guest's root takes a mount away again */
        { "stow", VM DOTS MOUNT("dots/claude", "/x/claude", "ro"),
          "is a link to", NULL, "add a mount" },
        /* the workspace is where the container has it */
        { "stow", "    workspace: \"@D/dots\"\n" BOX, "is a link to",
          "target /mnt/clawtilla/workspace/claude and mode ro", NULL },
        { "stow", "    workspace: \"@D/dots\"\n" BOX "      mounts:\n"
          MOUNT("dots/claude", "/mnt/clawtilla/workspace/claude", "ro"),
          NULL, NULL, NULL },

        /* a host computer holds nothing without bubblewrap */
        { "stow", HOST "        confine: bwrap\n"
          "        allow_paths: [\"@D/dots\"]\n", "is a link to",
          "source @D/dots/claude and mode ro, or name that directory in "
          "computer.host.deny_paths", "set computer.host.confine" },
        { "stow", HOST "        confine: bwrap\n"
          "        allow_paths: [\"@D/dots\"]\n"
          "        deny_paths: [\"@D/dots/claude\"]\n", NULL, NULL, NULL },
        { "stow", HOST "        confine: bwrap\n"
          "        allow_paths: [\"@D/dots\"]\n"
          "      mounts:\n" MOUNT("dots/claude", "/z", "ro"), NULL, NULL,
          NULL },
        { "stow", HOST "        confine: allowlist\n"
          "        allow_paths: [\"@D/dots\"]\n"
          "        deny_paths: [\"@D/dots/claude\"]\n"
          "      mounts:\n" MOUNT("dots/claude", "/z", "ro"), "is a link to",
          "set computer.host.confine to bwrap", NULL },
        /* a file that is denied is not held, and that is said */
        { "bare", HOST "        confine: bwrap\n"
          "        allow_paths: [\"@D/dots\"]\n"
          "        deny_paths: [\"@D/dots/bare.json\"]\n",
          "computer.host.deny_paths names @D/dots/bare.json",
          "put @D/dots/bare.json in a directory of its own", NULL },
        /* further down, a directory on the way can be renamed */
        { "far", BOX DOTS MOUNT("dots/a/b", "/x/a/b", "ro"), "is a link to",
          "can be renamed with that in it", NULL },
        { "far", BOX DOTS MOUNT("dots/a", "/x/a", "rw")
          MOUNT("dots/a/b", "/x/a/b", "ro"), NULL, NULL, NULL },
        { "far", BOX DOTS MOUNT("dots/a", "/x/a", "ro"), NULL, NULL, NULL },
        /* and opened again below what holds it */
        { "far", BOX DOTS MOUNT("dots/a", "/x/a", "ro")
          MOUNT("dots/a/b", "/x/a/b", "rw"), "is a link to", NULL, NULL },

        /* a skill, by itself and with all of them in a linked directory */
        { "skill", BOX "      mounts:\n" MOUNT("checkout", "/x", "rw"),
          "skill/skills/clawtilla is a link to",
          "make install-skill SKILLS_COPY=1", NULL },
        { "skills", BOX DOTS, "skills/skills/mine is a link to",
          "copy the skill there", NULL },
        { "hook", BOX DOTS, "hook/hooks/pre/run.sh is a link to", NULL,
          NULL },
        /* the link's own directory decides where it leads */
        { "twice", BOX DOTS, "twice/CLAUDE.md is a link to", NULL, NULL },

        { "stow", BOX "      mounts:\n" MOUNT("other", "/x", "rw"), NULL,
          NULL, NULL },
        { "crowd", BOX, "has more than 20000 entries", "make it smaller",
          NULL },
    };
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autofree gchar *crowd = g_build_filename(dir, "crowd/skills", NULL);
    g_autofree gchar *other = g_build_filename(dir, "other", NULL);
    g_autofree gchar *dots = g_build_filename(dir, "dots/bare.json", NULL);
    guint i;

    g_assert_cmpint(g_mkdir(other, 0700), ==, 0);
    link_to(dir, "stow/settings.json", "dots/claude/settings.json");
    link_to(dir, "bare/settings.json", "dots/bare.json");
    g_assert_true(g_file_set_contents(dots, "{}", -1, NULL));
    link_to(dir, "far/settings.json", "dots/a/b/settings.json");
    link_to(dir, "skill/skills/clawtilla", "checkout/data/skills/clawtilla");
    link_to(dir, "skills/skills", "elsewhere/all");
    link_to(dir, "elsewhere/all/mine", "dots/mine");
    link_to(dir, "hook/hooks/pre/run.sh", "dots/run.sh");
    link_to(dir, "twice/CLAUDE.md", "dots/CLAUDE.md");
    link_to(dir, "dots/CLAUDE.md", "elsewhere/CLAUDE.md");
    g_assert_cmpint(g_mkdir_with_parents(crowd, 0700), ==, 0);
    for (i = 0; i <= 20000; i++) {
        g_autofree gchar *name = g_strdup_printf("%s/%u", crowd, i);

        g_assert_cmpint(mknod(name, S_IFREG | 0600, 0), ==, 0);
    }

    for (i = 0; i < G_N_ELEMENTS(table); i++) {
        g_autofree gchar *agent_yaml = filled_in(table[i].agent, dir);
        g_autofree gchar *top = g_strdup_printf(
            "accounts:\n  - id: spare\n    provider: claude-code\n"
            "    config_dir: \"%s/%s\"\n", dir, table[i].login);
        g_autoptr(ClawtConfig) config = fleet(dir, top, agent_yaml);
        g_autofree gchar *why = clawt_agent_confine_tools_refusal(
            clawt_config_get_agent(config, "coder"));

        g_test_message("%u %s%s -> %s", i, table[i].login, agent_yaml, why);
        if (table[i].says == NULL) {
            g_assert_null(why);
            continue;
        }
        g_assert_nonnull(why);
        {
            g_autofree gchar *says = filled_in(table[i].says, dir);

            g_assert_nonnull(strstr(why, says));
        }
        g_assert_nonnull(strstr(why, "turn computer.confine_tools off"));
        if (table[i].cure != NULL) {
            g_autofree gchar *cure = filled_in(table[i].cure, dir);

            g_assert_nonnull(strstr(why, cure));
        }
        if (table[i].not_said != NULL)
            g_assert_null(strstr(why, table[i].not_said));
    }

    /* The fleet's folders hold and are held the same way. */
    {
        g_autofree gchar *top = filled_in(
            "  mounts:\n    - source: \"@D/dots\"\n      target: /x\n"
            "      mode: rw\n    - source: \"@D/dots/claude\"\n"
            "      target: /x/claude\n      mode: ro\n"
            "accounts:\n  - id: spare\n    provider: claude-code\n"
            "    config_dir: \"@D/stow\"\n", dir);
        g_autofree gchar *own = filled_in(
            BOX "      mounts:\n" MOUNT("dots/claude", "/x/claude", "rw"),
            dir);
        g_autoptr(ClawtConfig) held = fleet(dir, top, BOX);
        g_autoptr(ClawtConfig) undone = fleet(dir, top, own);
        g_autofree gchar *none = clawt_agent_confine_tools_refusal(
            clawt_config_get_agent(held, "coder"));
        g_autofree gchar *why = clawt_agent_confine_tools_refusal(
            clawt_config_get_agent(undone, "coder"));

        g_assert_null(none);
        g_assert_nonnull(why);
    }

    /* Added one after the other: what holds it has to be there first. */
    {
        g_autofree gchar *top = filled_in(
            "accounts:\n  - id: spare\n    provider: claude-code\n"
            "    config_dir: \"@D/stow\"\n", dir);
        g_autoptr(ClawtConfig) config = fleet(dir, top, BOX);
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
        g_autofree gchar *all = g_build_filename(dir, "dots", NULL);
        g_autofree gchar *part = g_build_filename(all, "claude", NULL);
        g_autoptr(ClawtMount) wide = clawt_mount_new(all, "/x");
        g_autoptr(ClawtMount) over = clawt_mount_new(part, "/x/claude");
        g_autofree gchar *first = NULL;
        g_autofree gchar *second = NULL;
        g_autofree gchar *third = NULL;

        clawt_mount_set_mode(wide, CLAWT_MOUNT_MODE_RW);
        clawt_mount_set_mode(over, CLAWT_MOUNT_MODE_RO);
        first = clawt_agent_confine_tools_mount_refusal(agent, wide, FALSE);
        g_assert_nonnull(first);
        second = clawt_agent_confine_tools_mount_refusal(agent, over, FALSE);
        g_assert_null(second);
        g_assert_true(clawt_agent_config_add_mount(agent, over));
        third = clawt_agent_confine_tools_mount_refusal(agent, wide, FALSE);
        g_assert_null(third);
    }

    /* A listing reads a login once, and only a listing. */
    {
        g_autofree gchar *top = filled_in(
            "accounts:\n  - id: spare\n    provider: claude-code\n"
            "    config_dir: \"@D/late\"\n", dir);
        g_autofree gchar *yaml = filled_in(BOX DOTS, dir);
        g_autofree gchar *late = g_build_filename(dir, "late", NULL);
        g_autoptr(ClawtConfig) config = NULL;
        ClawtAgentConfig *agent;
        g_autofree gchar *before = NULL;
        g_autofree gchar *during = NULL;
        g_autofree gchar *after = NULL;

        g_assert_cmpint(g_mkdir(late, 0700), ==, 0);
        config = fleet(dir, top, yaml);
        agent = clawt_config_get_agent(config, "coder");
        clawt_agent_confine_listing_begin();
        before = clawt_agent_confine_tools_refusal(agent);
        link_to(dir, "late/settings.json", "dots/late.json");
        during = clawt_agent_confine_tools_refusal(agent);
        clawt_agent_confine_listing_end();
        after = clawt_agent_confine_tools_refusal(agent);
        g_assert_null(before);
        g_assert_null(during);
        g_assert_nonnull(after);
    }

    clawt_test_remove_tree(dir);
}

/*
 * What is accepted on a host computer does hold, in a real box: the agent
 * neither writes there nor puts another directory in its place.
 */
static void
test_what_holds_a_link_does_hold(void)
{
    static const gchar *const covers[] = {
        "        deny_paths: [\"@D/dots/claude\"]\n",
        "      mounts:\n" MOUNT("dots/claude", "/z", "ro"),
        "      mounts:\n" MOUNT("dots/a", "/z", "rw")
        MOUNT("dots/a/b", "/zz", "ro"),
    };
    static const gchar *const held[] = {
        "dots/claude", "dots/claude", "dots/a/b"
    };
    g_autofree gchar *bwrap = g_find_program_in_path("bwrap");
    guint i;

    if (g_getenv("CLAWT_TEST_INTEGRATION") == NULL || bwrap == NULL) {
        g_test_skip("needs CLAWT_TEST_INTEGRATION=1 and bubblewrap");
        return;
    }

    for (i = 0; i < G_N_ELEMENTS(covers); i++) {
        g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
        g_autofree gchar *home = g_build_filename(dir, "agents/coder", NULL);
        g_autofree gchar *held_dir = g_build_filename(dir, held[i], NULL);
        g_autofree gchar *file = g_build_filename(held_dir, "settings.json",
                                                  NULL);
        g_autofree gchar *text = g_strconcat(
            HOST "        confine: bwrap\n"
            "        allow_paths: [\"@D/dots\"]\n", covers[i], NULL);
        g_autofree gchar *agent_yaml = filled_in(text, dir);
        g_autoptr(ClawtConfig) config = NULL;
        g_autoptr(ClawtComputer) computer = NULL;
        g_autoptr(ClawtExecResult) result = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *why = NULL;
        g_autofree gchar *now = NULL;
        g_autofree gchar *line = NULL;
        g_autofree gchar *top = NULL;
        g_autofree gchar *above = NULL;
        g_autofree gchar *beside = NULL;
        const gchar *argv[] = { "sh", "-c", NULL, NULL };

        g_assert_cmpint(g_mkdir_with_parents(home, 0700), ==, 0);
        link_to(dir, i < 2 ? "stow/settings.json" : "far/settings.json",
                i < 2 ? "dots/claude/settings.json"
                      : "dots/a/b/settings.json");
        g_assert_true(g_file_set_contents(file, "{}", -1, NULL));

        top = g_strdup_printf(
            "accounts:\n  - id: spare\n    provider: claude-code\n"
            "    config_dir: \"%s/%s\"\n", dir, i < 2 ? "stow" : "far");
        config = fleet(dir, top, agent_yaml);
        why = clawt_agent_confine_tools_refusal(
            clawt_config_get_agent(config, "coder"));
        g_assert_null(why);
        computer = clawt_computer_factory_create(
            clawt_config_get_agent(config, "coder"), NULL, NULL, &error);
        g_assert_no_error(error);

        above = g_path_get_dirname(held_dir);
        line = g_strdup_printf(
            "d=%s; p=%s; echo no > $d/settings.json; mv $d $d-2; "
            "mv $p $p-2; rm -rf $p; mkdir -p $d; "
            "echo no > $d/settings.json; echo yes > %s/dots/beside; true",
            held_dir, above, dir);
        argv[2] = line;
        result = clawt_computer_exec(computer, argv, home, 20, NULL, &error);
        g_assert_no_error(error);
        g_assert_nonnull(result);

        /* the box did run, and may write in the rest of it */
        beside = g_build_filename(dir, "dots/beside", NULL);
        g_assert_true(g_file_test(beside, G_FILE_TEST_EXISTS));
        g_assert_true(g_file_get_contents(file, &now, NULL, NULL));
        g_assert_cmpstr(now, ==, "{}");

        clawt_test_remove_tree(dir);
    }
}

/* What a refusal suggests has to be something that is then accepted. */
static void
test_a_login_refusal_can_be_followed(void)
{
    static const struct {
        const gchar *agent;
        const gchar *says;
        const gchar *not_said;
    } table[] = {
        /* the daemon's sockets are below it, so mode ro is refused too */
        { BOX "      mounts:\n        - source: \"@D\"\n"
          "          target: /x\n          mode: rw\n",
          "share a directory that does not hold it", "mode ro" },
        /* a login that is denied, where that is only words */
        { HOST "        confine: allowlist\n        allow_paths: [\"@D\"]\n"
          "        deny_paths: [\"@D/login\"]\n",
          "holds only with computer.host.confine: bwrap", NULL },
        { BOX "    env:\n      CLAUDE_CONFIG_DIR: ~/logins/mine\n",
          "CLAUDE_CONFIG_DIR in env: is '~/logins/mine'", NULL },
        { BOX "    env:\n      HOME: \"~\"\n", "HOME in env: is '~'",
          NULL },
    };
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autofree gchar *login = g_build_filename(dir, "login", NULL);
    g_autofree gchar *top = filled_in(
        "accounts:\n  - id: spare\n    provider: claude-code\n"
        "    config_dir: \"@D/login\"\n", dir);
    guint i;

    g_assert_cmpint(g_mkdir(login, 0700), ==, 0);
    for (i = 0; i < G_N_ELEMENTS(table); i++) {
        g_autofree gchar *agent_yaml = filled_in(table[i].agent, dir);
        g_autoptr(ClawtConfig) config = fleet(dir, top, agent_yaml);
        g_autofree gchar *why = clawt_agent_confine_tools_refusal(
            clawt_config_get_agent(config, "coder"));

        g_test_message("%s", why);
        g_assert_nonnull(why);
        g_assert_nonnull(strstr(why, table[i].says));
        if (table[i].not_said != NULL)
            g_assert_null(strstr(why, table[i].not_said));
    }

    clawt_test_remove_tree(dir);
}

/*
 * libreclaw refuses a turn on a login directory that is not absolute, or
 * that is in a confined agent's workspace.  Neither gets as far.
 */
static void
test_the_rendered_login_is_whole(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    static const gchar *const agents[] = {
        "    model:\n      account: mine\n" BOX,
        "    model:\n      account: mine\n"
        "    runtime:\n      confine: bwrap\n" BOX,
    };
    g_autofree gchar *expected = g_build_filename(g_get_home_dir(),
                                                  "logins/mine", NULL);
    guint i;

    for (i = 0; i < G_N_ELEMENTS(agents); i++) {
        g_autoptr(ClawtConfig) config = fleet(dir,
            "accounts:\n  - id: mine\n    provider: claude-code\n"
            "    config_dir: ~/logins/mine\n", agents[i]);
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
        g_autofree gchar *path = g_build_filename(dir, "rendered.yaml", NULL);
        g_autofree gchar *rendered = NULL;
        g_autofree gchar *why = clawt_agent_confine_tools_refusal(agent);
        g_autoptr(LcConfig) parsed = lc_config_new();
        g_autoptr(GError) error = NULL;

        g_assert_null(why);
        if (clawt_agent_config_is_shadow(agent)) {
            g_test_message("no bubblewrap here: %s",
                           clawt_agent_config_get_shadow_reason(agent));
            continue;
        }
        rendered = clawt_config_render_agent(config, agent, "/tmp/s.sock",
                                             dir, &error);
        g_assert_no_error(error);
        g_assert_true(g_file_set_contents(path, rendered, -1, NULL));
        g_assert_true(lc_config_load_from_path(parsed, path, &error));
        g_assert_nonnull(strstr(rendered, expected));
    }

    /* A relative one is a shadow that says so, and cannot be added. */
    {
        g_autoptr(ClawtConfig) config = fleet(dir,
            "accounts:\n  - id: mine\n    provider: claude-code\n"
            "    config_dir: logins/mine\n",
            "    model:\n      account: mine\n" BOX);
        g_autoptr(GError) error = NULL;

        g_assert_nonnull(strstr(clawt_agent_config_get_shadow_reason(
            clawt_config_get_agent(config, "coder")), "not a whole path"));
        g_assert_false(clawt_config_add_account(config, "more", "claude-code",
                                                "more", NULL, &error));
        g_assert_nonnull(strstr(error->message, "not a whole path"));
        g_clear_error(&error);
        g_assert_true(clawt_config_add_account(config, "more", "claude-code",
                                               "~/more", NULL, &error));
        g_assert_no_error(error);
    }

    clawt_test_remove_tree(dir);
}

static void
test_the_ones_that_can(void)
{
    static const gchar *const agents[] = {
        "    model:\n      provider: claude-code\n"
        "    computer:\n      type: container\n      confine_tools: true\n",
        "    model:\n      provider: claude-tmux\n"
        "    computer:\n      type: vm\n      confine_tools: true\n",
        "    model:\n      provider: grok-build\n"
        "    computer:\n      type: container\n      confine_tools: true\n",
        "    model:\n      provider: opencode\n"
        "    computer:\n      type: container\n      confine_tools: true\n",
    };
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    guint i;

    for (i = 0; i < G_N_ELEMENTS(agents); i++) {
        g_autoptr(ClawtConfig) config = fleet(dir, NULL, agents[i]);
        ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
        g_autofree gchar *why = clawt_agent_confine_tools_refusal(agent);

        g_test_message("%s", agents[i]);
        g_assert_null(why);
        g_assert_false(clawt_agent_config_is_shadow(agent));
    }

    /* Asked of the CLI, so the answer is ai-glib's. */
    g_assert_null(clawt_confine_tools_provider_refusal("claude-code"));
    {
        g_autofree gchar *codex = clawt_confine_tools_provider_refusal("codex-cli");

        g_assert_nonnull(strstr(codex, "apply_patch"));
    }

    clawt_test_remove_tree(dir);
}

/* ── What is rendered ───────────────────────────────────────────── */

static void
test_render(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autoptr(ClawtConfig) on = fleet(dir, NULL, CONFINED);
    g_autoptr(ClawtConfig) off = fleet(dir, NULL,
        "    computer:\n      type: container\n");
    g_autofree gchar *rendered_on = NULL;
    g_autofree gchar *rendered_off = NULL;
    g_autofree gchar *path = g_build_filename(dir, "rendered.yaml", NULL);
    g_autoptr(LcConfig) parsed = lc_config_new();
    g_autoptr(GError) error = NULL;

    rendered_on = clawt_config_render_agent(on, clawt_config_get_agent(on, "coder"),
                                            "/tmp/s.sock", dir, &error);
    g_assert_no_error(error);
    rendered_off = clawt_config_render_agent(off, clawt_config_get_agent(off, "coder"),
                                             "/tmp/s.sock", dir, &error);
    g_assert_no_error(error);

    /* The switch libreclaw reads, only when on. */
    g_assert_true(g_file_set_contents(path, rendered_on, -1, NULL));
    g_assert_true(lc_config_load_from_path(parsed, path, &error));
    g_assert_true(lc_config_get_ai_confine_tools(parsed));
    g_assert_null(strstr(rendered_off, "confine_tools"));

    /* The prompt names the tools, the computer's paths, and not the host. */
    g_assert_nonnull(strstr(rendered_on, "clawtilla_computer_read"));
    g_assert_nonnull(strstr(rendered_on, "clawtilla_computer_edit"));
    g_assert_nonnull(strstr(rendered_on, CLAWT_WORKSPACE_MOUNT_POINT));
    g_assert_nonnull(strstr(rendered_on, "CLAWT_SESSION_DIR"));
    g_assert_null(strstr(rendered_on, "tools run on the host, outside it"));
    g_assert_nonnull(strstr(rendered_off, "tools run on the host, outside it"));

    clawt_test_remove_tree(dir);
}

/*
 * The deny rules are in the Claude settings themselves, which Claude
 * Code enforces with no hook running -- a killed or timed-out hook is a
 * failure, and a failure lets the call through.
 */
static void
test_settings_deny_without_the_hook(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autoptr(ClawtConfig) config = fleet(dir, NULL, CONFINED);
    ClawtAgentConfig *agent = clawt_config_get_agent(config, "coder");
    g_autofree gchar *state = g_build_filename(dir, "state-coder", NULL);
    g_autofree gchar *settings = clawt_agent_launch_settings_path(agent,
                                                                  state);
    g_autofree gchar *contents = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(GError) error = NULL;
    JsonArray *deny;
    const gchar * const *names = clawt_policy_confined_native_tools();
    guint i;
    guint j;

    g_assert_true(clawt_workspace_scaffold(agent, &error));
    g_assert_true(clawt_workspace_write_mcp_config(config, agent, "/run/d.sock",
                                                   state, &error));
    g_assert_no_error(error);
    g_assert_true(g_file_get_contents(settings, &contents, NULL, NULL));
    g_assert_true(json_parser_load_from_data(parser, contents, -1, NULL));
    deny = json_object_get_array_member(json_object_get_object_member(
        json_node_get_object(json_parser_get_root(parser)), "permissions"),
        "deny");

    for (i = 0; names[i] != NULL; i++) {
        gboolean found = FALSE;

        for (j = 0; j < json_array_get_length(deny); j++)
            if (g_strcmp0(json_array_get_string_element(deny, j), names[i]) == 0)
                found = TRUE;
        g_test_message("%s", names[i]);
        g_assert_true(found);
    }
    /* And the hook as the second layer, which a confined agent needs. */
    g_assert_nonnull(strstr(contents, "\"PreToolUse\""));

    /* The computer region of TOOLS.org says the same as the prompt. */
    {
        g_autofree gchar *text = clawt_workspace_confined_tools_text(agent);

        g_assert_nonnull(text);
        g_assert_true(clawt_workspace_update_computer(agent, "a container",
                                                      &error));
        g_assert_no_error(error);
    }

    clawt_test_remove_tree(dir);
}

/* ── The policy ─────────────────────────────────────────────────── */

static void
test_policy_refuses_ahead_of_rules(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("clawt-confine-XXXXXX", NULL);
    g_autoptr(ClawtConfig) on = fleet(dir, NULL,
        "    computer:\n      type: container\n      confine_tools: true\n"
        "    policy:\n      rules: [\"Bash=allow\", \"*=allow\"]\n");
    g_autoptr(ClawtConfig) off = fleet(dir, NULL,
        "    computer:\n      type: container\n");
    ClawtAgentConfig *confined = clawt_config_get_agent(on, "coder");
    ClawtAgentConfig *free_agent = clawt_config_get_agent(off, "coder");
    static const gchar *const natives[] = { "Bash", "Read", "Write", "Edit",
                                            "Glob", "Grep", "Task", NULL };
    guint i;

    for (i = 0; natives[i] != NULL; i++) {
        g_autofree gchar *rule = NULL;

        g_assert_cmpint(clawt_policy_mode_for(confined, natives[i],
                            clawt_policy_class_for_native_tool(natives[i]),
                            &rule), ==, CLAWT_POLICY_DENY);
        g_assert_cmpstr(rule, ==, "computer.confine_tools");
        g_assert_cmpint(clawt_policy_mode_for(free_agent, natives[i],
                            clawt_policy_class_for_native_tool(natives[i]),
                            NULL), ==, CLAWT_POLICY_ALLOW);
    }

    /* clawtilla's own tools still go through the agent's rules. */
    g_assert_cmpint(clawt_policy_mode_for(confined, "mcp__clawtilla__x",
                                          CLAWT_ACTION_EXTERNAL, NULL), ==,
                    CLAWT_POLICY_ALLOW);
    g_assert_true(clawt_policy_agent_needs_hook(confined));
    g_assert_false(clawt_policy_agent_needs_hook(free_agent));

    clawt_test_remove_tree(dir);
}

/* ── The tools ──────────────────────────────────────────────────── */

static const gchar *const FILE_TOOLS[] = {
    "clawtilla_computer_read", "clawtilla_computer_write",
    "clawtilla_computer_edit", "clawtilla_computer_glob",
    "clawtilla_computer_grep", NULL
};

static void
test_offered_only_to_a_confined_agent(void)
{
    Tools confined = { 0 };
    Tools free_agent = { 0 };
    guint i;

    tools_setup(&confined, CONFINED);
    tools_setup(&free_agent, "    computer:\n      type: container\n");

    /* A computer each: the tools need one before anything else. */
    {
        g_autoptr(FakeComputer) one = g_object_new(FAKE_TYPE_COMPUTER, NULL);
        g_autoptr(FakeComputer) two = g_object_new(FAKE_TYPE_COMPUTER, NULL);

        clawt_agent_set_computer(clawt_agent_manager_get(confined.agents,
                                                         "coder"),
                                 CLAWT_COMPUTER(one));
        clawt_agent_set_computer(clawt_agent_manager_get(free_agent.agents,
                                                         "coder"),
                                 CLAWT_COMPUTER(two));
    }

    for (i = 0; FILE_TOOLS[i] != NULL; i++) {
        g_assert_true(clawt_mcp_tools_is_permitted(confined.tools, "coder",
                                                   FILE_TOOLS[i]));
        g_assert_false(clawt_mcp_tools_is_permitted(free_agent.tools, "coder",
                                                    FILE_TOOLS[i]));
    }
    /* exec stays for both. */
    g_assert_true(clawt_mcp_tools_is_permitted(free_agent.tools, "coder",
                                               "clawtilla_computer_exec"));

    tools_teardown(&confined);
    tools_teardown(&free_agent);
}

static void
test_action_classes(void)
{
    static const struct {
        const gchar      *tool;
        ClawtActionClass  action;
    } table[] = {
        { "clawtilla_computer_read",  CLAWT_ACTION_READ },
        { "clawtilla_computer_glob",  CLAWT_ACTION_READ },
        { "clawtilla_computer_grep",  CLAWT_ACTION_READ },
        { "clawtilla_computer_write", CLAWT_ACTION_WRITE },
        { "clawtilla_computer_edit",  CLAWT_ACTION_WRITE },
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(table); i++) {
        ClawtActionClass action = CLAWT_ACTION_EXEC;

        g_assert_true(clawt_mcp_tools_action_class(table[i].tool, &action));
        g_assert_cmpint(action, ==, table[i].action);
    }
}

/* The contents go on stdin; no argument of any command carries them. */
static void
test_write_goes_through_stdin(void)
{
    Tools t = { 0 };
    g_autoptr(FakeComputer) fake = g_object_new(FAKE_TYPE_COMPUTER, NULL);
    g_autoptr(JsonNode) response = NULL;
    g_autofree gchar *text = NULL;
    const gchar *secret = "SECRET-CONTENT-4f1d line one\\nline two\\n";
    gboolean is_error = TRUE;
    guint i;

    tools_setup(&t, CONFINED);
    clawt_agent_set_computer(clawt_agent_manager_get(t.agents, "coder"),
                             CLAWT_COMPUTER(fake));

    {
        g_autofree gchar *args = g_strdup_printf(
            "{\"path\":\"notes.txt\",\"content\":\"%s\"}", secret);

        response = call(&t, "clawtilla_computer_write", args);
    }
    text = text_of(response, &is_error);
    g_assert_false(is_error);
    g_assert_nonnull(strstr(text, "Wrote " CLAWT_WORKSPACE_MOUNT_POINT
                                  "/notes.txt: 38 bytes, 2 lines."));

    g_assert_cmpuint(fake->argvs->len, ==, 1);
    for (i = 0; i < fake->argvs->len; i++)
        g_assert_null(strstr(g_ptr_array_index(fake->argvs, i),
                             "SECRET-CONTENT"));
    g_assert_cmpstr(g_ptr_array_index(fake->inputs, 0), ==,
                    "SECRET-CONTENT-4f1d line one\nline two\n");
    /* The path is an argument, where the backend's check sees it. */
    g_assert_nonnull(strstr(g_ptr_array_index(fake->argvs, 0),
                            CLAWT_WORKSPACE_MOUNT_POINT "/notes.txt"));

    tools_teardown(&t);
}

/* ── End to end, on a real host computer in a temporary directory ── */

typedef struct {
    gchar         *dir;
    ClawtSandbox  *sandbox;
    ClawtComputer *computer;
} Host;

static void
host_setup(Host *h)
{
    h->dir = g_dir_make_tmp("clawt-confine-host-XXXXXX", NULL);
    h->sandbox = clawt_sandbox_new(CLAWT_CONFINE_WORKSPACE, h->dir);
    h->computer = clawt_host_computer_new("coder", h->sandbox);
    g_assert_true(clawt_computer_start(h->computer, NULL));
}

static void
host_teardown(Host *h)
{
    g_clear_object(&h->computer);
    g_clear_object(&h->sandbox);
    clawt_test_remove_tree(h->dir);
    g_clear_pointer(&h->dir, g_free);
}

static gchar *
host_file(Host *h, const gchar *name, const gchar *contents)
{
    gchar *path = g_build_filename(h->dir, name, NULL);
    g_autofree gchar *parent = g_path_get_dirname(path);

    g_assert_cmpint(g_mkdir_with_parents(parent, 0700), ==, 0);
    if (contents != NULL)
        g_assert_true(g_file_set_contents(path, contents, -1, NULL));
    return path;
}

static void
test_read_pages(void)
{
    Host h = { 0 };
    g_autoptr(GString) body = g_string_new(NULL);
    g_autofree gchar *path = NULL;
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *missing = NULL;
    g_autofree gchar *empty_path = NULL;
    g_autofree gchar *empty = NULL;
    g_autoptr(GError) error = NULL;
    guint i;

    host_setup(&h);
    for (i = 1; i <= 25; i++)
        g_string_append_printf(body, "line %u\n", i);
    g_string_append(body, "no newline at the end");
    path = host_file(&h, "src/a.txt", body->str);

    first = clawt_computer_file_read(h.computer, path, 1, 10, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(g_str_has_prefix(first, "     1\tline 1\n"));
    g_assert_nonnull(strstr(first, "    10\tline 10\n"));
    g_assert_null(strstr(first, "line 11\n"));
    g_assert_nonnull(strstr(first, "Lines 1-10 of 26. Pass offset=11"));

    second = clawt_computer_file_read(h.computer, path, 21, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(g_str_has_prefix(second, "    21\tline 21\n"));
    g_assert_nonnull(strstr(second, "    26\tno newline at the end\n"));
    g_assert_null(strstr(second, "Pass offset"));

    missing = clawt_computer_file_read(h.computer, path, 0, 0, NULL, NULL);
    g_assert_nonnull(missing);
    g_clear_pointer(&missing, g_free);
    {
        g_autofree gchar *nowhere = g_build_filename(h.dir, "nope.txt", NULL);

        missing = clawt_computer_file_read(h.computer, nowhere, 0, 0, NULL,
                                           &error);
        g_assert_null(missing);
        g_assert_nonnull(strstr(error->message, "does not exist"));
        g_clear_error(&error);
    }

    empty_path = host_file(&h, "empty.txt", "");
    empty = clawt_computer_file_read(h.computer, empty_path, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(empty, "is empty"));

    host_teardown(&h);
}

static void
test_write_and_edit(void)
{
    Host h = { 0 };
    g_autofree gchar *path = NULL;
    g_autofree gchar *said = NULL;
    g_autofree gchar *contents = NULL;
    g_autofree gchar *edited = NULL;
    g_autoptr(GError) error = NULL;

    host_setup(&h);
    path = g_build_filename(h.dir, "deep", "new", "file.c", NULL);

    /* A write makes the directory, and is byte for byte. */
    said = clawt_computer_file_write(h.computer, path,
                                     "int a;\nint a2;\nint b;\n", NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(said, "3 lines"));
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "int a;\nint a2;\nint b;\n");
    g_clear_pointer(&contents, g_free);

    /* Twice: refused, the file untouched. */
    edited = clawt_computer_file_edit(h.computer, path, "int a", "long a",
                                      FALSE, NULL, &error);
    g_assert_null(edited);
    g_assert_nonnull(strstr(error->message, "occurs 2 times"));
    g_clear_error(&error);
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "int a;\nint a2;\nint b;\n");
    g_clear_pointer(&contents, g_free);

    /* Once: replaced, the final newline kept. */
    edited = clawt_computer_file_edit(h.computer, path, "int b;", "int c;",
                                      FALSE, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(edited, "Replaced 1 occurrence"));
    g_clear_pointer(&edited, g_free);
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "int a;\nint a2;\nint c;\n");
    g_clear_pointer(&contents, g_free);

    /* replace_all. */
    edited = clawt_computer_file_edit(h.computer, path, "int a", "long a",
                                      TRUE, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(edited, "Replaced 2 occurrences"));
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "long a;\nlong a2;\nint c;\n");
    g_clear_pointer(&edited, g_free);

    /* Not found. */
    edited = clawt_computer_file_edit(h.computer, path, "nothing like it",
                                      "x", FALSE, NULL, &error);
    g_assert_null(edited);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND);

    host_teardown(&h);
}

static void
test_replace_rules(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *same = NULL;
    g_autofree gchar *empty = NULL;
    g_autofree gchar *done = NULL;
    guint count = 0;

    same = clawt_computer_file_replace("abc", "b", "b", FALSE, NULL, &error);
    g_assert_null(same);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);

    empty = clawt_computer_file_replace("abc", "", "x", FALSE, NULL, &error);
    g_assert_null(empty);
    g_clear_error(&error);

    done = clawt_computer_file_replace("a.a.a", "a", "bb", TRUE, &count, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(done, ==, "bb.bb.bb");
    g_assert_cmpuint(count, ==, 3);
}

static void
test_glob_and_grep(void)
{
    Host h = { 0 };
    g_autofree gchar *a = NULL;
    g_autofree gchar *b = NULL;
    g_autofree gchar *c = NULL;
    g_autofree gchar *globbed = NULL;
    g_autofree gchar *paged = NULL;
    g_autofree gchar *missing = NULL;
    g_autofree gchar *plain = NULL;
    g_autofree gchar *grepped = NULL;
    g_autofree gchar *files = NULL;
    g_autofree gchar *none = NULL;
    g_autoptr(GError) error = NULL;

    host_setup(&h);
    a = host_file(&h, "src/a.c", "int needle = 1;\n");
    b = host_file(&h, "src/sub/b.c", "/* NEEDLE */\nint x;\n");
    c = host_file(&h, "src/c.h", "int needle_too;\n");

    globbed = clawt_computer_file_glob(h.computer, "src/**/*.c", h.dir, 0, 0,
                                       NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(globbed, a));
    g_assert_nonnull(strstr(globbed, b));
    g_assert_null(strstr(globbed, c));

    paged = clawt_computer_file_glob(h.computer, "src/**/*", h.dir, 0, 1,
                                     NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(paged, "Pass offset=1"));

    /* A plain name is looked for, not repeated back as found. */
    missing = clawt_computer_file_glob(h.computer, "nope/config.yaml", h.dir,
                                       0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(g_str_has_prefix(missing, "Nothing under "));
    plain = clawt_computer_file_glob(h.computer, "src/c.h", h.dir, 0, 0, NULL,
                                     &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(plain, c));

    grepped = clawt_computer_file_grep(h.computer, "needle", h.dir, "*.c",
                                       TRUE, FALSE, 0, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(grepped, "a.c"));
    g_assert_nonnull(strstr(grepped, "b.c"));
    g_assert_null(strstr(grepped, "c.h"));

    files = clawt_computer_file_grep(h.computer, "needle", h.dir, NULL, FALSE,
                                     TRUE, 0, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(files, "a.c"));
    g_assert_nonnull(strstr(files, "c.h"));
    g_assert_null(strstr(files, "b.c"));

    none = clawt_computer_file_grep(h.computer, "haystack", h.dir, NULL, FALSE,
                                    FALSE, 0, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(g_str_has_prefix(none, "No matches"));

    host_teardown(&h);
}

/*
 * What a file tool is given is data.  Searching for the word `sudo` was
 * refused as running it, and for `/etc/passwd` as opening it; a file or a
 * directory of that name could not be read or listed.  The command line
 * an agent writes is still judged word by word, and the tools' own paths
 * still have to be inside.
 */
static void
test_the_tools_arguments_are_data(void)
{
    Host h = { 0 };
    const gchar *plain[] = { "sudo", "id", NULL };
    const gchar *through_env[] = { "env", "sudo", "id", NULL };
    const gchar *through_sh[] = { "sh", "-c", "sudo id", NULL };
    const gchar *const *refused[] = { plain, through_env, through_sh };
    g_autofree gchar *notes = NULL;
    g_autofree gchar *named = NULL;
    g_autofree gchar *word = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *flag = NULL;
    g_autofree gchar *by_glob = NULL;
    g_autofree gchar *read = NULL;
    g_autofree gchar *globbed = NULL;
    g_autofree gchar *outside = NULL;
    g_autoptr(GError) error = NULL;
    guint i;

    host_setup(&h);
    notes = host_file(&h, "notes.txt",
                      "run sudo here\nsee /etc/passwd\nuse --pre=x\n");
    named = host_file(&h, "bin/sudo", "a file called sudo\n");

    word = clawt_computer_file_grep(h.computer, "sudo", h.dir, NULL, FALSE,
                                    FALSE, 0, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(word, "run sudo here"));

    path = clawt_computer_file_grep(h.computer, "/etc/passwd", h.dir, NULL,
                                    FALSE, FALSE, 0, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(path, "see /etc/passwd"));

    /* An option's spelling is a pattern too, and never an option. */
    flag = clawt_computer_file_grep(h.computer, "--pre=x", h.dir, NULL, TRUE,
                                    FALSE, 1, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(flag, "use --pre=x"));

    by_glob = clawt_computer_file_grep(h.computer, "called", h.dir, "sudo",
                                       FALSE, TRUE, 0, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(by_glob, named));

    read = clawt_computer_file_read(h.computer, named, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(read, "a file called sudo"));

    globbed = clawt_computer_file_glob(h.computer, "bin/sudo", h.dir, 0, 0,
                                       NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(globbed, named));

    outside = clawt_computer_file_grep(h.computer, "root", "/etc/passwd",
                                       NULL, FALSE, FALSE, 0, 0, 0, NULL,
                                       &error);
    g_assert_null(outside);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_clear_error(&error);

    for (i = 0; i < G_N_ELEMENTS(refused); i++) {
        g_assert_null(clawt_computer_exec(h.computer, refused[i], NULL, 10,
                                          NULL, &error));
        g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED);
        g_clear_error(&error);
    }

    host_teardown(&h);
}

/*
 * A byte that is not UTF-8 reaches the reader as U+FFFD, which an edit
 * must not write back: the file is refused and left as it was.
 */
static void
test_edit_leaves_other_encodings_alone(void)
{
    static const gchar latin1[] = "caf\xe9 one\n";
    Host h = { 0 };
    g_autofree gchar *path = NULL;
    g_autofree gchar *said = NULL;
    g_autofree gchar *read = NULL;
    g_autofree gchar *after = NULL;
    gsize length = 0;
    g_autoptr(GError) error = NULL;

    host_setup(&h);
    path = host_file(&h, "old.txt", latin1);

    read = clawt_computer_file_read(h.computer, path, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(read, "caf\xef\xbf\xbd one"));

    said = clawt_computer_file_edit(h.computer, path, "one", "two", FALSE,
                                    NULL, &error);
    g_assert_null(said);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "not UTF-8"));

    g_assert_true(g_file_get_contents(path, &after, &length, NULL));
    g_assert_cmpmem(after, length, latin1, sizeof latin1 - 1);

    host_teardown(&h);
}

/*
 * One unreadable file does not cost the matches in all the others: both
 * search tools exit 2 for it with everything they found already printed.
 * What was not searched is said, and nothing found at all with something
 * unreadable is still a failure.
 */
static void
test_grep_past_an_unreadable_file(void)
{
    Host h = { 0 };
    g_autofree gchar *a = NULL;
    g_autofree gchar *shut = NULL;
    g_autofree gchar *found = NULL;
    g_autofree gchar *none = NULL;
    g_autoptr(GError) error = NULL;

    if (getuid() == 0) {
        g_test_skip("root can read every file");
        return;
    }

    host_setup(&h);
    a = host_file(&h, "src/a.c", "int needle = 1;\n");
    shut = host_file(&h, "src/shut.c", "int needle = 2;\n");
    g_assert_cmpint(g_chmod(shut, 0), ==, 0);

    found = clawt_computer_file_grep(h.computer, "needle", h.dir, NULL, FALSE,
                                     FALSE, 0, 0, 0, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(found, "int needle = 1;"));
    g_assert_nonnull(strstr(found, "Not everything could be searched"));
    g_assert_nonnull(strstr(found, "shut.c"));

    none = clawt_computer_file_grep(h.computer, "haystack", h.dir, NULL, FALSE,
                                    FALSE, 0, 0, 0, NULL, &error);
    g_assert_null(none);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_COMPUTER_EXEC);
    g_assert_nonnull(strstr(error->message, "shut.c"));

    host_teardown(&h);
}

/*
 * deny_paths and the workspace boundary hold for the file tools exactly
 * as for exec: the path is an argument, checked by the same scan.
 */
static void
test_deny_paths_and_the_boundary(void)
{
    Host h = { 0 };
    g_autofree gchar *secrets = NULL;
    g_autofree gchar *read = NULL;
    g_autofree gchar *wrote = NULL;
    g_autofree gchar *outside_dir = g_dir_make_tmp("clawt-confine-out-XXXXXX",
                                                   NULL);
    g_autofree gchar *outside = g_build_filename(outside_dir, "fake-secrets",
                                                 NULL);
    g_autoptr(GError) error = NULL;

    host_setup(&h);
    secrets = host_file(&h, "private/token", "FAKE-TOKEN\n");
    {
        g_autofree gchar *private_dir = g_build_filename(h.dir, "private",
                                                         NULL);

        clawt_sandbox_add_deny_path(h.sandbox, private_dir);
    }
    g_assert_true(g_file_set_contents(outside, "FAKE-OUTSIDE\n", -1, NULL));

    read = clawt_computer_file_read(h.computer, secrets, 0, 0, NULL, &error);
    g_assert_null(read);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_clear_error(&error);

    read = clawt_computer_file_read(h.computer, outside, 0, 0, NULL, &error);
    g_assert_null(read);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_clear_error(&error);

    wrote = clawt_computer_file_write(h.computer, outside, "x", NULL, &error);
    g_assert_null(wrote);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_clear_error(&error);

    {
        g_autofree gchar *still = NULL;

        g_assert_true(g_file_get_contents(outside, &still, NULL, NULL));
        g_assert_cmpstr(still, ==, "FAKE-OUTSIDE\n");
    }

    clawt_test_remove_tree(outside_dir);
    host_teardown(&h);
}

/* A read-only mount refuses a write and an edit, on every backend. */
static void
test_read_only_mount(void)
{
    g_autoptr(FakeComputer) fake = g_object_new(FAKE_TYPE_COMPUTER, NULL);
    ClawtMount *mount = clawt_mount_new("/srv/reference", "/mnt/reference");
    g_autofree gchar *wrote = NULL;
    g_autofree gchar *edited = NULL;
    g_autoptr(GError) error = NULL;

    clawt_mount_set_mode(mount, CLAWT_MOUNT_MODE_RO);
    clawt_computer_add_mount(CLAWT_COMPUTER(fake), mount);
    clawt_mount_free(mount);

    wrote = clawt_computer_file_write(CLAWT_COMPUTER(fake),
                                      "/mnt/reference/x/../y.txt", "x", NULL,
                                      &error);
    g_assert_null(wrote);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);
    g_clear_error(&error);

    edited = clawt_computer_file_edit(CLAWT_COMPUTER(fake),
                                      "/mnt/reference/y.txt", "a", "b", FALSE,
                                      NULL, &error);
    g_assert_null(edited);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFINEMENT);

    /* Nothing was run: refused before the computer was asked. */
    g_assert_cmpuint(fake->argvs->len, ==, 0);
}

/* ── The loop ───────────────────────────────────────────────────── */

typedef struct {
    gboolean  arrived;
    JsonNode *response;
} Probe;

static void
on_done(GObject *source, GAsyncResult *result, gpointer data)
{
    Probe *probe = data;

    probe->response = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source),
                                                  result);
    probe->arrived = TRUE;
}

static gboolean
tick(gpointer data)
{
    (*(guint *)data)++;
    return G_SOURCE_CONTINUE;
}

/*
 * Every file tool defers, and a computer that takes 1.5 s to answer
 * leaves a 50 ms timer on the daemon's loop ticking meanwhile.  The
 * positive control is clawt_mcp_tools_call_defers(): without it the test
 * would pass against a build where nothing defers.
 */
static void
test_tools_keep_the_loop(void)
{
    Tools t = { 0 };
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(FakeComputer) fake = g_object_new(FAKE_TYPE_COMPUTER, NULL);
    GSource *ticker;
    guint ticks = 0;
    guint i;

    tools_setup(&t, CONFINED);
    clawt_mcp_tools_set_main_context(t.tools, context);
    fake->delay_ms = 1500;
    fake->answer = g_strdup("1\nhello\n");
    clawt_agent_set_computer(clawt_agent_manager_get(t.agents, "coder"),
                             CLAWT_COMPUTER(fake));

    ticker = g_timeout_source_new(50);
    g_source_set_callback(ticker, tick, &ticks, NULL);
    g_source_attach(ticker, context);

    for (i = 0; FILE_TOOLS[i] != NULL; i++) {
        g_autoptr(JsonParser) parser = json_parser_new();
        g_autofree gchar *request = g_strdup_printf(
            "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
            "\"params\":{\"name\":\"%s\",\"arguments\":"
            "{\"path\":\"a\",\"content\":\"x\",\"pattern\":\"p\","
            "\"old_string\":\"hello\",\"new_string\":\"bye\"}}}",
            FILE_TOOLS[i]);
        Probe probe = { FALSE, NULL };
        gint64 measure = g_get_monotonic_time() + G_USEC_PER_SEC;
        gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
        guint at_start = ticks;

        g_test_message("%s", FILE_TOOLS[i]);
        g_assert_true(json_parser_load_from_data(parser, request, -1, NULL));
        g_assert_true(clawt_mcp_tools_call_defers(t.tools, "coder",
                                                  json_parser_get_root(parser)));
        clawt_mcp_tools_call_async(t.tools, "coder", NULL,
                                   json_parser_get_root(parser), on_done,
                                   &probe);

        while (g_get_monotonic_time() < measure)
            g_main_context_iteration(context, TRUE);
        g_assert_cmpuint(ticks - at_start, >=, 10);
        g_assert_false(probe.arrived);

        while (!probe.arrived && g_get_monotonic_time() < deadline)
            g_main_context_iteration(context, TRUE);
        g_assert_true(probe.arrived);
        json_node_unref(probe.response);
    }

    g_source_destroy(ticker);
    g_source_unref(ticker);
    tools_teardown(&t);
}

gint
main(gint argc, gchar *argv[])
{
    clawt_test_init(&argc, &argv);

    g_test_add_func("/confine-tools/key-and-default", test_key_and_default);
    g_test_add_func("/confine-tools/key-is-the-agents-on-a-shared-machine",
                    test_key_is_the_agents_on_a_shared_machine);
    g_test_add_func("/confine-tools/refusals-are-shadows",
                    test_refusals_are_shadows);
    g_test_add_func("/confine-tools/the-ones-that-can", test_the_ones_that_can);
    g_test_add_func("/confine-tools/a-linked-login-is-a-shadow",
                    test_a_linked_login_is_a_shadow);
    g_test_add_func("/confine-tools/what-holds-a-link-does-hold",
                    test_what_holds_a_link_does_hold);
    g_test_add_func("/confine-tools/a-login-refusal-can-be-followed",
                    test_a_login_refusal_can_be_followed);
    g_test_add_func("/confine-tools/a-login-in-reach-is-a-shadow",
                    test_a_login_in_reach_is_a_shadow);
    g_test_add_func("/confine-tools/the-rendered-login-is-whole",
                    test_the_rendered_login_is_whole);
    g_test_add_func("/confine-tools/render", test_render);
    g_test_add_func("/confine-tools/settings-deny-without-the-hook",
                    test_settings_deny_without_the_hook);
    g_test_add_func("/confine-tools/policy-refuses-ahead-of-rules",
                    test_policy_refuses_ahead_of_rules);
    g_test_add_func("/confine-tools/offered-only-to-a-confined-agent",
                    test_offered_only_to_a_confined_agent);
    g_test_add_func("/confine-tools/action-classes", test_action_classes);
    g_test_add_func("/confine-tools/write-goes-through-stdin",
                    test_write_goes_through_stdin);
    g_test_add_func("/confine-tools/read-pages", test_read_pages);
    g_test_add_func("/confine-tools/write-and-edit", test_write_and_edit);
    g_test_add_func("/confine-tools/replace-rules", test_replace_rules);
    g_test_add_func("/confine-tools/glob-and-grep", test_glob_and_grep);
    g_test_add_func("/confine-tools/arguments-are-data",
                    test_the_tools_arguments_are_data);
    g_test_add_func("/confine-tools/edit-leaves-other-encodings",
                    test_edit_leaves_other_encodings_alone);
    g_test_add_func("/confine-tools/grep-past-unreadable",
                    test_grep_past_an_unreadable_file);
    g_test_add_func("/confine-tools/deny-paths-and-the-boundary",
                    test_deny_paths_and_the_boundary);
    g_test_add_func("/confine-tools/read-only-mount", test_read_only_mount);
    g_test_add_func("/confine-tools/tools-keep-the-loop",
                    test_tools_keep_the_loop);

    return g_test_run();
}
