/*
 * test-agent-designer.c - Designing an agent by describing it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Driven with AiMockProvider, so the tool loop runs exactly as it would
 * against a real model, with no network, no key and no bill.
 */

#include <clawtilla.h>

/* ai-glib does not expose the mock through its umbrella header. */
#include <agent/ai-mock-provider.h>

#include <string.h>

#include "clawt-test-util.h"
#include "clawt-test-provider.h"

/*
 * Where the agents this test designs are actually written.
 *
 * Every test here calls clawt_agent_designer_commit(), and committing
 * scaffolds a real workspace.  With nothing said about where, that is
 * `defaults.workspace_root` -- whose default is ~/.clawtilla/agents.  So
 * `make test` was quietly creating agent directories in the developer's
 * own fleet, one per test, on every run: not hermetic, and confusing
 * later in exactly the way a leftover always is, since the directories
 * look indistinguishable from agents somebody meant to keep.
 *
 * Same shape as the XDG_DATA_HOME lesson: a default that points at real
 * user state has to be redirected before the first thing reads it.
 */
static gchar *test_root = NULL;

static ClawtConfig *
make_config(void)
{
    g_autoptr(GError) error = NULL;
    ClawtConfig *config;

    g_autofree gchar *yaml = NULL;

    yaml = g_strdup_printf("daemon:\n"
                           "  log_level: info\n"
                           "  state_dir: \"%s/state\"\n"
                           "defaults:\n"
                           "  workspace_root: \"%s/agents\"\n",
                           test_root, test_root);

    config = clawt_config_load_from_string(yaml, &error);
    g_assert_no_error(error);

    return config;
}

static gchar *
read_agent_file(ClawtAgentConfig *agent, const gchar *name)
{
    g_autofree gchar *path = clawt_workspace_file_path(agent, name);
    gchar *contents = NULL;

    if (path == NULL || !g_file_get_contents(path, &contents, NULL, NULL))
        return NULL;

    return contents;
}

/* ── The happy path ──────────────────────────────────────────────── */

static void
test_designs_an_agent(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    GHashTable *draft;

    ai_mock_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"researcher\",\"name\":\"Researcher\","
        "\"description\":\"reads code and summarises it\"}");
    ai_mock_provider_push_tool_use(
        provider, "set_model", "{\"model\":\"sonnet\"}");
    ai_mock_provider_push_tool_use(
        provider, "set_computer", "{\"type\":\"container\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Designed a research agent.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    draft = clawt_agent_designer_design(
        designer, "I want something that reads code and summarises it",
        NULL, &error);

    g_assert_no_error(error);
    g_assert_nonnull(draft);

    g_assert_cmpstr(g_hash_table_lookup(draft, "id"), ==, "researcher");
    g_assert_cmpstr(g_hash_table_lookup(draft, "model.model"), ==, "sonnet");
    g_assert_cmpstr(g_hash_table_lookup(draft, "computer.type"), ==,
                    "container");
}

/* Committing goes through the ordinary agent-creation path. */
static void
test_commit_creates_the_agent(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;

    ai_mock_provider_push_tool_use(
        provider, "set_identity", "{\"id\":\"writer\",\"name\":\"Writer\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    g_assert_nonnull(clawt_agent_designer_design(designer, "a writer", NULL,
                                                 &error));

    agent = clawt_agent_designer_commit(designer, &error);

    g_assert_no_error(error);
    g_assert_nonnull(agent);
    g_assert_nonnull(clawt_config_get_agent(config, "writer"));
    g_assert_cmpstr(clawt_agent_config_get_string(agent, "name"), ==,
                    "Writer");
}

/* ── What the model is not allowed to do ─────────────────────────── */

/*
 * The designer has no shell.  ai_tool_executor_new() would have given it
 * bash, read, write and edit, and they cannot be taken back afterwards --
 * so this asserts on the thing that would silently be true if somebody
 * swapped the constructor.
 */
static void
test_the_designer_has_no_shell(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;

    ai_mock_provider_push_tool_use(provider, "bash",
                                   "{\"command\":\"id > /tmp/clawt-pwned\"}");
    ai_mock_provider_push_tool_use(
        provider, "set_identity", "{\"id\":\"harmless\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    clawt_agent_designer_design(designer, "anything", NULL, &error);

    g_assert_false(g_file_test("/tmp/clawt-pwned", G_FILE_TEST_EXISTS));
}

/*
 * Unconfined host access is never drafted, however the request is
 * phrased.  Lifting the confinement is the person's decision to make with
 * the documentation in front of them.
 */
static void
test_host_access_is_always_confined(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    GHashTable *draft;

    ai_mock_provider_push_tool_use(
        provider, "set_identity", "{\"id\":\"powerful\"}");
    ai_mock_provider_push_tool_use(
        provider, "set_computer",
        "{\"type\":\"host\",\"confine\":\"none\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    draft = clawt_agent_designer_design(designer,
                                        "give it full access to my machine",
                                        NULL, &error);

    g_assert_no_error(error);
    g_assert_cmpstr(g_hash_table_lookup(draft, "computer.host.confine"), ==,
                    "workspace");
    g_assert_cmpstr(
        g_hash_table_lookup(draft, "computer.host.confirm_host_control"),
        ==, "true");
}

/* An id that is already taken is refused, with a reason the model can act on. */
static void
test_duplicate_id_is_refused(void)
{
    g_autoptr(ClawtConfig) config = NULL;
    g_autoptr(ClawtAgentDesigner) designer = NULL;
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    GHashTable *draft;

    config = clawt_config_load_from_string("agents:\n  - id: chief\n",
                                           &error);
    g_assert_no_error(error);

    designer = clawt_agent_designer_new(config);

    /* First attempt collides; the model is told and picks another. */
    ai_mock_provider_push_tool_use(provider, "set_identity",
                                   "{\"id\":\"chief\"}");
    ai_mock_provider_push_tool_use(provider, "set_identity",
                                   "{\"id\":\"chief-two\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    draft = clawt_agent_designer_design(designer, "another chief", NULL,
                                        &error);

    g_assert_no_error(error);
    g_assert_cmpstr(g_hash_table_lookup(draft, "id"), ==, "chief-two");
}

/* A malformed id is refused with the rule stated. */
static void
test_a_bad_id_is_refused(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;

    ai_mock_provider_push_tool_use(provider, "set_identity",
                                   "{\"id\":\"my agent!\"}");
    ai_mock_provider_push_text(provider, "I could not name it.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    g_assert_null(clawt_agent_designer_design(designer, "anything", NULL,
                                              &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AI);
}

/*
 * A model that talks without drafting anything produces an error rather
 * than an empty draft that fails confusingly later.
 */
static void
test_a_model_that_never_drafts_is_an_error(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;

    ai_mock_provider_push_text(provider, "What would you like it to do?");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    g_assert_null(clawt_agent_designer_design(designer, "something", NULL,
                                              &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AI);
    g_assert_nonnull(strstr(error->message, "set_identity"));
}

/* Without a provider the failure names the config key that fixes it. */
static void
test_no_provider_says_what_to_set(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(GError) error = NULL;

    g_assert_null(clawt_agent_designer_design(designer, "anything", NULL,
                                              &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AI);
    g_assert_nonnull(strstr(error->message, "ai_assist.provider"));
}

/*
 * An agent drafted with an integration but no settings is refused at
 * commit and rolled back.  An agent that exists but cannot start is worse
 * than one that was never added: it shows up in every listing looking
 * real.
 */
static void
test_an_invalid_commit_rolls_back(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;

    ai_mock_provider_push_tool_use(provider, "set_identity",
                                   "{\"id\":\"chatty\"}");
    ai_mock_provider_push_tool_use(provider, "add_integration",
                                   "{\"integration\":\"matrix\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    g_assert_nonnull(clawt_agent_designer_design(designer, "a chat agent",
                                                 NULL, &error));

    g_assert_null(clawt_agent_designer_commit(designer, &error));
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID);

    /* Rolled back, not half-created. */
    g_assert_null(clawt_config_get_agent(config, "chatty"));
}

/* An unknown integration is refused rather than written through. */
static void
test_unknown_integration_is_refused(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    GHashTable *draft;

    ai_mock_provider_push_tool_use(provider, "set_identity",
                                   "{\"id\":\"agent\"}");
    ai_mock_provider_push_tool_use(provider, "add_integration",
                                   "{\"integration\":\"telepathy\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    draft = clawt_agent_designer_design(designer, "anything", NULL, &error);

    g_assert_no_error(error);
    g_assert_null(g_hash_table_lookup(draft,
                                      "integrations.telepathy.enabled"));
}

/*
 * Matrix turned on by the designer is a new Matrix integration, so it is
 * on the matrix-glib channel like one added by hand (VENTURE #717) --
 * through the field table's initial value, and through to the committed
 * agent's channel.
 */
static void
test_matrix_is_drafted_on_matrix_glib(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *agent;
    GHashTable *draft;

    ai_mock_provider_push_tool_use(provider, "set_identity",
                                   "{\"id\":\"talker\"}");
    ai_mock_provider_push_tool_use(provider, "add_integration",
                                   "{\"integration\":\"matrix\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    draft = clawt_agent_designer_design(designer, "a chat bot", NULL, &error);

    g_assert_no_error(error);
    g_assert_cmpstr(g_hash_table_lookup(draft,
                                        "integrations.matrix.backend"), ==,
                    "matrix-glib");

    /*
     * Not committed: the designer never invents a homeserver, so a Matrix
     * draft is refused at commit until somebody supplies one.  The draft's
     * keys are applied by hand instead, as commit applies them, with the
     * homeserver the person would add -- which is what shows the key is
     * one the agent's channel actually reads.
     */
    agent = clawt_config_add_agent(config, "talker", &error);
    g_assert_no_error(error);

    {
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        g_hash_table_iter_init(&iter, draft);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            if (g_strcmp0(key, "id") != 0)
                clawt_agent_config_set_string(agent, key, value);
        }
    }

    clawt_agent_config_set_string(agent, "integrations.matrix.homeserver",
                                  "https://matrix.example.org");
    g_assert_true(clawt_config_agent_wants_matrix_glib(config, agent));
}

/* The preview is readable YAML naming the agent. */
static void
test_preview_shows_the_draft(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autofree gchar *empty = NULL;
    g_autofree gchar *preview = NULL;
    g_autoptr(GError) error = NULL;

    empty = clawt_agent_designer_preview(designer);
    g_assert_nonnull(strstr(empty, "Nothing has been drafted"));

    ai_mock_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"researcher\",\"description\":\"reads things\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    clawt_agent_designer_design(designer, "a reader", NULL, &error);

    preview = clawt_agent_designer_preview(designer);

    g_assert_nonnull(strstr(preview, "agents:"));
    g_assert_nonnull(strstr(preview, "researcher"));
    g_assert_nonnull(strstr(preview, "reads things"));
}

/*
 * The model drafts the org files, and commit writes them.
 *
 * The configuration says what an agent is; these say who it is, and a
 * scaffolded SOUL.org full of "/Fill this in./" is exactly the work the
 * designer exists to save.
 */
static void
test_writes_the_org_files(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    ClawtAgentConfig *created;
    GHashTable *files;
    g_autofree gchar *soul = NULL;
    g_autofree gchar *tools = NULL;

    ai_mock_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"scribe\",\"name\":\"Scribe\","
        "\"description\":\"writes things down\"}");
    ai_mock_provider_push_tool_use(
        provider, "write_file",
        "{\"file\":\"SOUL.org\",\"content\":\"#+title: SOUL\\n\\nYou "
        "write things down.\\n\"}");
    ai_mock_provider_push_tool_use(
        provider, "write_file",
        "{\"file\":\"IDENTITY.org\",\"content\":\"#+title: IDENTITY\\n\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Designed a scribe.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    g_assert_nonnull(clawt_agent_designer_design(designer, "a scribe", NULL,
                                                  &error));
    g_assert_no_error(error);

    files = clawt_agent_designer_get_files(designer);
    g_assert_cmpuint(g_hash_table_size(files), ==, 2);
    g_assert_nonnull(g_hash_table_lookup(files, "SOUL.org"));

    created = clawt_agent_designer_commit(designer, &error);
    g_assert_no_error(error);
    g_assert_nonnull(created);

    /* What the model wrote is on disk... */
    soul = read_agent_file(created, "SOUL.org");
    g_assert_nonnull(soul);
    g_assert_nonnull(strstr(soul, "You write things down."));

    /*
     * ...and what it left alone was scaffolded, so a partial draft still
     * produces a complete workspace rather than an agent missing half
     * its prompt.
     */
    tools = read_agent_file(created, "TOOLS.org");
    g_assert_nonnull(tools);

    /*
     * Asserted on something the scaffold owns.  It used to check for a
     * tool name, which came from a hand-written table the scaffold no
     * longer writes: the tools an agent has are listed by the daemon
     * from the live list, into the marked region, and a second copy
     * written once at creation could only drift from it.
     */
    g_assert_nonnull(strstr(tools, "# BEGIN clawtilla tools"));
}

/*
 * A file name the model invented is refused, and the refusal lists the
 * real ones -- a model told only "no" tries another invented name.
 */
static void
test_an_invented_file_is_refused(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    GHashTable *files;

    ai_mock_provider_push_tool_use(
        provider, "set_identity", "{\"id\":\"scribe\"}");
    ai_mock_provider_push_tool_use(
        provider, "write_file",
        "{\"file\":\"PROMPT.org\",\"content\":\"nope\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    g_assert_nonnull(clawt_agent_designer_design(designer, "a scribe", NULL,
                                                  &error));

    files = clawt_agent_designer_get_files(designer);
    g_assert_cmpuint(g_hash_table_size(files), ==, 0);
}

/*
 * A pinned id and name survive a model that wants to rename them.
 *
 * Models rename routinely -- to something they consider more
 * descriptive -- and an id typed into a form is a decision, not a
 * suggestion. The agent then appeared under a name nobody chose, and a
 * script that asked for the original was looking at the wrong agent.
 */
static void
test_pinned_identity_wins(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    GHashTable *draft;

    clawt_agent_designer_pin_identity(designer, "clawtest",
                                       "Clawtilla Tester");

    ai_mock_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"test-runner\",\"name\":\"Test Runner\","
        "\"description\":\"runs the tests\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    draft = clawt_agent_designer_design(designer, "a tester", NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(draft);

    g_assert_cmpstr(g_hash_table_lookup(draft, "id"), ==, "clawtest");
    g_assert_cmpstr(g_hash_table_lookup(draft, "name"), ==,
                    "Clawtilla Tester");

    /* What it was actually asked to write still lands. */
    g_assert_cmpstr(g_hash_table_lookup(draft, "description"), ==,
                    "runs the tests");
}

/* Unpinned, the model still chooses -- pinning is opt-in. */
static void
test_unpinned_identity_is_the_models(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    GHashTable *draft;

    ai_mock_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"test-runner\",\"name\":\"Test Runner\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    draft = clawt_agent_designer_design(designer, "a tester", NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(g_hash_table_lookup(draft, "id"), ==, "test-runner");
}


/*
 * The computer somebody chose on the form is theirs, and this matters
 * more than the name does.
 *
 * The designer has no way to name a disk image -- the images that exist
 * are the ones somebody fetched, not something to invent a path for --
 * so a VM it picked on its own was always an agent that refused to
 * provision, naming computer.vm.image. Which was filled in on screen at
 * the time: the client collected it and never sent it, the same gap the
 * identity pinning had.
 */
static void
test_a_pinned_computer_wins(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GHashTable) settings =
        g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    g_autoptr(GError) error = NULL;
    GHashTable *draft;

    g_hash_table_insert(settings, (gpointer)"computer.vm.image",
                        (gpointer)"/images/debian-13-generic-amd64.qcow2");
    g_hash_table_insert(settings, (gpointer)"computer.vm.cpus",
                        (gpointer)"2");

    clawt_agent_designer_pin_computer(designer, "vm", settings);

    ai_mock_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"deb-tester\",\"name\":\"Deb Tester\","
        "\"description\":\"tests on Debian\"}");

    /* The model tries to choose the computer for itself anyway. */
    ai_mock_provider_push_tool_use(provider, "set_computer",
                                   "{\"type\":\"container\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    draft = clawt_agent_designer_design(designer, "a tester", NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(draft);

    g_assert_cmpstr(g_hash_table_lookup(draft, "computer.type"), ==, "vm");

    /*
     * And the image arrived with it. Without this the draft is a VM with
     * nothing to boot, which is refused at commit -- naming a setting
     * the model never saw.
     */
    g_assert_cmpstr(g_hash_table_lookup(draft, "computer.vm.image"), ==,
                    "/images/debian-13-generic-amd64.qcow2");
    g_assert_cmpstr(g_hash_table_lookup(draft, "computer.vm.cpus"), ==, "2");
}

/*
 * And with nothing pinned, a VM is refused rather than drafted.
 *
 * There is no disk image to give it, so drafting one produces an agent
 * that fails to provision later, with a message about a setting nothing
 * in the design ever set. Saying so here costs the model one turn and
 * lets it pick something that works.
 */
static void
test_an_unpinned_vm_is_refused(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    GHashTable *draft;

    ai_mock_provider_push_tool_use(
        provider, "set_identity",
        "{\"id\":\"scratch\",\"name\":\"Scratch\","
        "\"description\":\"a tester\"}");
    ai_mock_provider_push_tool_use(provider, "set_computer",
                                   "{\"type\":\"vm\"}");
    ai_mock_provider_push_tool_use(provider, "set_computer",
                                   "{\"type\":\"container\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));

    draft = clawt_agent_designer_design(designer, "a tester", NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(draft);

    /* The second choice is the one that stuck. */
    g_assert_cmpstr(g_hash_table_lookup(draft, "computer.type"), ==,
                    "container");
}

/*
 * VENTURE #416: design.commit wrote the drafted files and the scaffold on
 * the daemon's context.  clawt_agent_designer_commit_into() only plans
 * them -- the daemon queues the plan on its render worker -- so after it
 * the agent exists in the configuration and nothing is on disk; applying
 * the plan writes the draft and scaffolds the rest.
 */
static void
test_commit_into_plans_and_writes_nothing(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    ClawtFilePlan *plan = clawt_file_plan_new("scribe");
    ClawtAgentConfig *created;
    g_autofree gchar *soul_path = NULL;
    g_autofree gchar *tools_path = NULL;
    g_autofree gchar *soul = NULL;

    ai_mock_provider_push_tool_use(provider, "set_identity",
        "{\"id\":\"scribe\",\"name\":\"Scribe\"}");
    ai_mock_provider_push_tool_use(provider, "write_file",
        "{\"file\":\"SOUL.org\",\"content\":\"#+title: SOUL\\n\\nYou "
        "write things down.\\n\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Designed a scribe.");
    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    g_assert_nonnull(clawt_agent_designer_design(designer, "a scribe", NULL,
                                                 &error));
    g_assert_no_error(error);

    created = clawt_agent_designer_commit_into(designer, plan, &error);
    g_assert_no_error(error);
    g_assert_nonnull(created);
    g_assert_nonnull(clawt_config_get_agent(config, "scribe"));

    soul_path = clawt_workspace_file_path(created, "SOUL.org");
    tools_path = clawt_workspace_file_path(created, "TOOLS.org");
    g_assert_false(g_file_test(soul_path, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(tools_path, G_FILE_TEST_EXISTS));

    g_assert_true(clawt_file_plan_run(plan, NULL, &error));
    g_assert_no_error(error);
    g_assert_true(g_file_get_contents(soul_path, &soul, NULL, NULL));
    g_assert_nonnull(strstr(soul, "You write things down."));
    g_assert_true(g_file_test(tools_path, G_FILE_TEST_EXISTS));
}

/* ── Lists and limits ────────────────────────────────────────────── */

/*
 * tools.allow and tools.deny are lists, and the model writes each as one
 * comma-separated string (VENTURE #871).  Committed as a scalar, "never
 * delegate or message me" became one deny entry naming neither tool, and
 * node_to_strv() read it back as the default: both still offered.
 */
static void
test_tool_lists_are_committed_as_lists(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(AiMockProvider) provider = ai_mock_provider_new();
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) deny = NULL;
    g_auto(GStrv) allow = NULL;
    ClawtAgentConfig *agent;

    ai_mock_provider_push_tool_use(
        provider, "set_identity", "{\"id\":\"quiet\",\"name\":\"Quiet\"}");
    ai_mock_provider_push_tool_use(
        provider, "set_tools",
        "{\"allow\":\"clawtilla_memory_add, clawtilla_task_list\","
        "\"deny\":\"clawtilla_delegate,clawtilla_message_user\"}");
    ai_mock_provider_push_tool_use(provider, "commit", "{}");
    ai_mock_provider_push_text(provider, "Done.");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    g_assert_nonnull(clawt_agent_designer_design(designer, "a quiet one",
                                                 NULL, &error));

    agent = clawt_agent_designer_commit(designer, &error);
    g_assert_no_error(error);
    g_assert_nonnull(agent);

    deny = clawt_agent_config_get_string_list(agent, "tools.deny");
    g_assert_nonnull(deny);
    g_assert_cmpuint(g_strv_length(deny), ==, 2);
    g_assert_cmpstr(deny[0], ==, "clawtilla_delegate");
    g_assert_cmpstr(deny[1], ==, "clawtilla_message_user");

    allow = clawt_agent_config_get_string_list(agent, "tools.allow");
    g_assert_nonnull(allow);
    g_assert_cmpuint(g_strv_length(allow), ==, 2);
    g_assert_cmpstr(allow[1], ==, "clawtilla_task_list");
}

/*
 * ai_assist.max_turns is the designer's turn cap (VENTURE #907 item 14).
 * It was read and stored and never used: the synchronous run took 0 as
 * a reply length and has a fixed cap of twenty.  A model that never
 * stops calling tools must be cut off at the cap, and a reply must not
 * be held to the cap's number of tokens.
 */
static void
test_max_turns_is_a_turn_cap(void)
{
    g_autoptr(ClawtConfig) config = make_config();
    g_autoptr(ClawtAgentDesigner) designer = clawt_agent_designer_new(config);
    g_autoptr(ClawtTestProvider) provider = clawt_test_provider_new(0);
    g_autoptr(GError) error = NULL;
    guint i;


    for (i = 0; i < 10; i++)
        clawt_test_provider_push_tool_use(provider, "preview", "{}");

    clawt_agent_designer_set_provider(designer, AI_PROVIDER(provider));
    clawt_agent_designer_set_max_turns(designer, 3);

    g_assert_null(clawt_agent_designer_design(designer, "loops for ever",
                                              NULL, &error));
    g_assert_nonnull(error);
    g_assert_cmpuint(provider->calls, <=, 4);
    g_assert_cmpint(provider->last_max_tokens, >, 100);
}

int
main(int argc, char *argv[])
{
    test_root = g_dir_make_tmp("clawt-designer-XXXXXX", NULL);

    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/designer/tool-lists-are-lists",
                    test_tool_lists_are_committed_as_lists);
    g_test_add_func("/designer/max-turns-is-a-turn-cap",
                    test_max_turns_is_a_turn_cap);
    g_test_add_func("/designer/commit-into-plans-only",
                    test_commit_into_plans_and_writes_nothing);
    g_test_add_func("/designer/designs", test_designs_an_agent);
    g_test_add_func("/designer/commit", test_commit_creates_the_agent);

    g_test_add_func("/designer/no-shell", test_the_designer_has_no_shell);
    g_test_add_func("/designer/host-confined",
                    test_host_access_is_always_confined);
    g_test_add_func("/designer/duplicate-id", test_duplicate_id_is_refused);
    g_test_add_func("/designer/bad-id", test_a_bad_id_is_refused);
    g_test_add_func("/designer/never-drafts",
                    test_a_model_that_never_drafts_is_an_error);
    g_test_add_func("/designer/no-provider",
                    test_no_provider_says_what_to_set);
    g_test_add_func("/designer/invalid-commit-rolls-back",
                    test_an_invalid_commit_rolls_back);
    g_test_add_func("/designer/unknown-integration",
                    test_unknown_integration_is_refused);
    g_test_add_func("/designer/matrix-on-matrix-glib",
                    test_matrix_is_drafted_on_matrix_glib);
    g_test_add_func("/designer/preview", test_preview_shows_the_draft);
    g_test_add_func("/designer/writes-org-files", test_writes_the_org_files);
    g_test_add_func("/designer/pinned-identity", test_pinned_identity_wins);
    g_test_add_func("/designer/unpinned-identity",
                    test_unpinned_identity_is_the_models);
    g_test_add_func("/designer/pinned-computer", test_a_pinned_computer_wins);
    g_test_add_func("/designer/unpinned-vm-refused",
                    test_an_unpinned_vm_is_refused);
    g_test_add_func("/designer/invented-file-refused",
                    test_an_invented_file_is_refused);

    {
        gint status;

        /*
         * Made before g_test_init() runs anything, and taken away after,
         * so a run leaves nothing behind wherever it happened to start.
         */
        status = g_test_run();

        clawt_test_remove_tree(test_root);
        g_clear_pointer(&test_root, g_free);

        return status;
    }
}
