/*
 * test-model-catalog.c - Which providers exist, and what each is for
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include <clawtilla.h>

#include <string.h>

#include "clawt-test-util.h"
#include "clawt-test-provider.h"
#include "ai/clawt-model-catalog-private.h"

/*
 * The `agent` column is checked against libreclaw rather than against a
 * list written down here twice.
 *
 * lc_provider_type_normalize() is the function that decides what an
 * agent actually runs on, and it rewrites anything it does not
 * recognise to claude-code with a warning. That is why this matters:
 * clawtilla offered "openai" as an agent's provider for a while, and
 * picking it did not run OpenAI -- it ran Claude Code and handed it
 * "gpt-4o" as a model name. Pinning the column to the function means
 * the day libreclaw gains or loses a backend, this fails instead of
 * clawtilla quietly lying about it.
 */
static void
test_agent_providers_are_the_ones_libreclaw_runs(void)
{
    const ClawtProviderInfo *catalog;
    gsize n_providers = 0;
    gsize i;
    gboolean saw_one = FALSE;

    catalog = clawt_model_catalog_get(&n_providers);
    g_assert_cmpuint(n_providers, >, 0);

    for (i = 0; i < n_providers; i++) {
        const gchar *resolved;

        if (!catalog[i].agent)
            continue;

        saw_one = TRUE;

        /*
         * Recognised means normalize hands the id straight back. A
         * provider it has to translate is one whose spelling clawtilla
         * has got wrong.
         */
        resolved = lc_provider_type_normalize(catalog[i].id, "test");
        g_assert_cmpstr(resolved, ==, catalog[i].id);
    }

    g_assert_true(saw_one);
}

/*
 * And the other direction: an HTTP provider must not be offered as
 * something an agent runs on, however good the model behind it is.
 */
static void
test_http_providers_are_not_offered_as_agents(void)
{
    const ClawtProviderInfo *catalog;
    gsize n_providers = 0;
    gsize i;

    catalog = clawt_model_catalog_get(&n_providers);

    for (i = 0; i < n_providers; i++) {
        if (!catalog[i].tools)
            continue;

        /*
         * The two flags are very nearly exclusive: tools means ai-glib
         * drives it over HTTP, and libreclaw drives nothing over HTTP.
         */
        g_assert_false(catalog[i].agent);
    }
}

/*
 * Where a swallowed log message lands.
 *
 * lc_provider_type_normalize() states its valid set only by warning
 * about a name outside it, so reading that set means reading the
 * warning.
 */
static GString *warning_sink = NULL;

static void
collect_warning(const gchar *domain, GLogLevelFlags level,
                const gchar *message, gpointer user_data)
{
    (void)domain;
    (void)level;
    (void)user_data;

    if (warning_sink != NULL && message != NULL)
        g_string_append(warning_sink, message);
}

/*
 * Normalise @name and hand back whatever libreclaw said while doing it.
 *
 * The handler and the fatal mask are installed and taken away around
 * this one call and nowhere wider, because a g_error() raised while our
 * own handler is installed is swallowed by it: the test aborts with 134
 * and prints nothing, which is a failing test that says nothing about
 * why.  Every assertion belongs outside this function.
 *
 * @out_said is (transfer full) and is never %NULL, so "did it warn" is a
 * length rather than a pointer test.
 */
static const gchar *
normalize_quietly(const gchar *name, gchar **out_said)
{
    const gchar *canonical;
    GLogFunc previous;
    GLogLevelFlags fatal;

    warning_sink = g_string_new(NULL);

    previous = g_log_set_default_handler(collect_warning, NULL);
    fatal = g_log_set_always_fatal(G_LOG_LEVEL_ERROR);

    /* Static storage in libreclaw, so it outlives the sink. */
    canonical = lc_provider_type_normalize(name, "model-catalog-test");

    g_log_set_always_fatal(fatal);
    g_log_set_default_handler(previous, NULL);

    *out_said = g_string_free(warning_sink, FALSE);
    warning_sink = NULL;

    return canonical;
}

/*
 * Every provider libreclaw can run an agent on is offered.
 *
 * grok-build -- xAI's grok CLI in headless mode -- was missing for a
 * while, so it could not be chosen at all even though libreclaw has
 * always known how to drive it.  Then antigravity and cursor arrived and
 * this test did not notice either, because it carried its own list of
 * four names: the file whose whole job is refusing a second copy of a
 * list had one, and a list nothing compares against is a list that has
 * already drifted.
 *
 * libreclaw exports no enumeration of its backends -- no
 * `lc_provider_type_count()`/`_nth()`, no GEnum, nothing on
 * lc-client-factory either.  Its one machine-readable statement of the
 * set is the "Valid: ..." tail of the warning
 * lc_provider_type_normalize() emits for a name it does not know, and
 * that is the same sentence an operator with a typo'd provider is shown.
 * So the set is read from there rather than written down here again, and
 * each name is put back through libreclaw's own normalize() to get the
 * canonical spelling -- the message deliberately lists aliases
 * (`claude-code-tmux`) beside canonical names.
 *
 * What this cannot see: a backend lc_client_factory_new() builds and the
 * warning forgets to name.  That would be a defect in libreclaw's own
 * message, worth failing over on its own, and this test would report
 * nothing about it.
 */
static void
test_every_libreclaw_backend_is_offered(void)
{
    g_autofree gchar *said = NULL;
    g_auto(GStrv) names = NULL;
    g_autofree gchar *valid = NULL;
    const gchar *at;
    const gchar *end;
    guint i;
    guint checked = 0;

    (void)normalize_quietly("clawtilla-not-a-backend", &said);

    at = strstr(said, "Valid: ");

    if (at == NULL)
        g_error("libreclaw's unknown-provider warning no longer names its "
                "valid set, so nothing here can enumerate the backends. "
                "Give lc-provider-resolve.h a real enumeration and walk "
                "that rather than restoring a list in this file. It said: "
                "%s", said);

    at += strlen("Valid: ");
    end = strchr(at, '.');
    valid = g_strndup(at, end != NULL ? (gsize)(end - at) : strlen(at));

    names = g_strsplit(valid, ",", -1);

    for (i = 0; names[i] != NULL; i++) {
        g_autofree gchar *again = NULL;
        const gchar *canonical;
        const ClawtProviderInfo *provider;
        gchar *name = g_strstrip(names[i]);

        if (*name == '\0')
            continue;

        canonical = normalize_quietly(name, &again);

        /*
         * A listed name normalize() does not accept means libreclaw's
         * message and its code disagree about the set -- and every
         * assertion below would then be about claude-code.
         */
        if (*again != '\0')
            g_error("libreclaw's warning lists '%s' as valid and its own "
                    "normalize() does not accept it", name);

        provider = clawt_model_catalog_find_provider(canonical);

        if (provider == NULL)
            g_error("no catalogue entry for libreclaw backend '%s' "
                    "(listed as '%s')", canonical, name);

        if (!provider->agent)
            g_error("catalogue entry '%s' is not offered as something an "
                    "agent runs on, and libreclaw runs agents on it",
                    canonical);

        checked++;
    }

    /*
     * A parse that produced nothing looks exactly like a set that is
     * entirely offered.
     */
    g_assert_cmpuint(checked, >, 0);
}

/*
 * The designer needs a provider that takes tool definitions, and the
 * default in the schema has to be one of them.
 *
 * It was claude-code, which is a CLI backend: ai-glib's CLI clients
 * drop the tool list, so the shipped default refused the only job it
 * existed to do.
 */
static void
test_designer_default_can_take_tools(void)
{
    const ClawtSchemaEntry *entry;
    const ClawtProviderInfo *provider;
    const gchar *configured;

    entry = clawt_config_schema_lookup("ai_assist.provider");
    g_assert_nonnull(entry);
    configured = entry->default_value;
    g_assert_nonnull(configured);

    provider = clawt_model_catalog_find_provider(configured);
    g_assert_nonnull(provider);
    g_assert_true(provider->tools);
}

/*
 * And the default agent provider has to be one an agent can run on.
 */
static void
test_agent_default_can_be_an_agent(void)
{
    const ClawtSchemaEntry *entry;
    const ClawtProviderInfo *provider;
    const gchar *configured;

    entry = clawt_config_schema_lookup("defaults.provider");
    g_assert_nonnull(entry);
    configured = entry->default_value;
    g_assert_nonnull(configured);

    provider = clawt_model_catalog_find_provider(configured);
    g_assert_nonnull(provider);
    g_assert_true(provider->agent);

    /* And the catalogue's own idea of a default agrees with the schema. */
    g_assert_cmpstr(clawt_model_catalog_default_provider(), ==, configured);
}

/*
 * Every provider that lists models lists at least one, and no entry is
 * missing the fields a client reads unconditionally.
 */
static void
test_entries_are_complete(void)
{
    const ClawtProviderInfo *catalog;
    gsize n_providers = 0;
    gsize i;

    catalog = clawt_model_catalog_get(&n_providers);

    for (i = 0; i < n_providers; i++) {
        gsize j;

        g_assert_nonnull(catalog[i].id);
        g_assert_nonnull(catalog[i].label);
        g_assert_cmpstr(catalog[i].id, !=, "");
        g_assert_cmpstr(catalog[i].label, !=, "");

        for (j = 0; j < catalog[i].n_models; j++) {
            g_assert_nonnull(catalog[i].models[j].id);
            g_assert_nonnull(catalog[i].models[j].label);
        }

        /*
         * A provider with no listed models must say its list is open,
         * or a client renders an empty combo and no way past it.
         */
        if (catalog[i].n_models == 0)
            g_assert_true(catalog[i].open_ended);
    }
}

/*
 * The two newest backends resolve to themselves, and their aliases
 * resolve to them.
 *
 * Named separately from the loop above because the loop only sees the
 * catalog's spellings.  Somebody configuring an agent by hand will
 * write what the binary is called -- `agy`, `cursor-agent` -- and an
 * alias that fell through to the warning would run their agent on
 * claude-code while blaming a typo they had not made.
 */
static void
test_the_new_cli_backends_and_their_aliases_resolve(void)
{
    g_assert_cmpstr(lc_provider_type_normalize("antigravity", "t"), ==,
                    "antigravity");
    g_assert_cmpstr(lc_provider_type_normalize("agy", "t"), ==,
                    "antigravity");

    g_assert_cmpstr(lc_provider_type_normalize("cursor", "t"), ==,
                    "cursor");
    g_assert_cmpstr(lc_provider_type_normalize("cursor-agent", "t"), ==,
                    "cursor");

    /* And they are both offered as something an agent can run on. */
    {
        const ClawtProviderInfo *ag =
            clawt_model_catalog_find_provider("antigravity");
        const ClawtProviderInfo *cu =
            clawt_model_catalog_find_provider("cursor");

        g_assert_nonnull(ag);
        g_assert_nonnull(cu);
        g_assert_true(ag->agent);
        g_assert_true(cu->agent);

        /*
         * And not as something the designer runs on. ai-glib's CLI
         * clients drop the tool list, and the designer is nothing but
         * tool calls -- offering one there produces a model that
         * answers in prose and a draft that never gets built.
         */
        g_assert_false(ag->tools);
        g_assert_false(cu->tools);
    }
}

/*
 * A generic ACP agent (libreclaw 0.30.0 over ai-glib v0.12.0): "acp" and
 * its aliases resolve to it, it is offered as an agent's provider, and
 * its one model is the agent's own default -- ACP has no request that
 * picks a model, so a catalogue listing models would be listing guesses.
 */
static void
test_acp_is_an_agent_with_its_own_default(void)
{
    const ClawtProviderInfo *provider;

    g_assert_cmpstr(lc_provider_type_normalize("acp", "t"), ==, "acp");
    g_assert_cmpstr(lc_provider_type_normalize("acp-agent", "t"), ==, "acp");
    g_assert_cmpstr(lc_provider_type_normalize("acp_agent", "t"), ==, "acp");

    provider = clawt_model_catalog_find_provider("acp");
    g_assert_nonnull(provider);
    g_assert_true(provider->agent);
    g_assert_false(provider->tools);
    g_assert_false(provider->open_ended);
    g_assert_cmpuint(provider->n_models, ==, 1);
    g_assert_cmpstr(provider->models[0].id, ==, "default");

    /* The command it is started from is a schema key, since 0.28.0. */
    g_assert_nonnull(clawt_config_schema_lookup("agents.model.command"));
}

/*
 * The command reaches libreclaw: an acp agent's model.command is
 * rendered as ai.command, which libreclaw reads back for the acp client
 * it starts; the same key on a Claude Code agent renders nothing, since
 * that CLI has nothing to start it with.
 */
static void
test_an_acp_agents_command_is_rendered(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: acp-one\n"
        "    model:\n"
        "      provider: acp\n"
        "      command: \"my-acp-agent --stdio\"\n"
        "  - id: claude-one\n"
        "    model:\n"
        "      provider: claude-code\n"
        "      command: \"my-acp-agent --stdio\"\n", &error);
    g_autofree gchar *dir = g_dir_make_tmp("clawt-acp-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autofree gchar *acp = NULL;
    g_autofree gchar *claude = NULL;
    g_autoptr(LcConfig) parsed = lc_config_new();

    g_assert_no_error(error);

    acp = clawt_config_render_agent(config,
        clawt_config_get_agent(config, "acp-one"), "/tmp/s.sock",
        "/tmp/state", &error);
    g_assert_no_error(error);
    g_assert_nonnull(strstr(acp, "\n  command: "));
    g_assert_nonnull(strstr(acp, "my-acp-agent --stdio"));

    g_assert_true(g_file_set_contents(path, acp, -1, &error));
    g_assert_true(lc_config_load_from_path(parsed, path, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(lc_config_get_ai_command_for(parsed, "acp"), ==,
                    "my-acp-agent --stdio");

    claude = clawt_config_render_agent(config,
        clawt_config_get_agent(config, "claude-one"), "/tmp/s.sock",
        "/tmp/state", &error);
    g_assert_no_error(error);
    g_assert_null(strstr(claude, "my-acp-agent"));

    clawt_test_remove_tree(dir);
}

static gboolean
offers_model(const ClawtProviderInfo *provider, const gchar *id)
{
    gsize i;

    for (i = 0; i < provider->n_models; i++) {
        if (g_strcmp0(provider->models[i].id, id) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * The hand-written lists against ai-glib's own names, so a model refresh
 * there fails here: the newest Claude of each tier is offered, and the
 * first Antigravity model is the one ai-glib runs when none is named.
 * That one was gemini-3.7-flash-high, which agy 1.6.2 no longer has.
 */
static void
test_models_follow_ai_glib(void)
{
    const ClawtProviderInfo *claude =
        clawt_model_catalog_find_provider("claude");
    const ClawtProviderInfo *agy =
        clawt_model_catalog_find_provider("antigravity");

    g_assert_true(offers_model(claude, AI_CLAUDE_MODEL_FABLE));
    g_assert_true(offers_model(claude, AI_CLAUDE_MODEL_OPUS));
    g_assert_true(offers_model(claude, AI_CLAUDE_MODEL_SONNET));
    g_assert_true(offers_model(claude, AI_CLAUDE_MODEL_HAIKU));
    g_assert_true(offers_model(claude, AI_CLAUDE_DEFAULT_MODEL));
    g_assert_true(offers_model(claude, clawt_config_schema_lookup(
        "ai_assist.model")->default_value));

    g_assert_cmpstr(agy->models[0].id, ==, AI_ANTIGRAVITY_DEFAULT_MODEL);
    g_assert_false(offers_model(agy,
        AI_ANTIGRAVITY_MODEL_GEMINI_3_7_FLASH_HIGH));
    g_assert_false(offers_model(agy, AI_ANTIGRAVITY_MODEL_CLAUDE_SONNET_4_6));
}

/* Renders @id and has libreclaw read it back; @text gets the YAML. */
static LcConfig *
render_and_read(ClawtConfig *config, const gchar *id, gchar **text)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("clawt-drafts-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    LcConfig *parsed = lc_config_new();

    *text = clawt_config_render_agent(config,
        clawt_config_get_agent(config, id), "/tmp/s.sock", "/tmp/state",
        &error);
    g_assert_no_error(error);
    g_assert_true(g_file_set_contents(path, *text, -1, &error));
    g_assert_true(lc_config_load_from_path(parsed, path, &error));
    g_assert_no_error(error);
    clawt_test_remove_tree(dir);

    return parsed;
}

/*
 * model.refused_drafts reaches libreclaw as ai.claude.refused_drafts,
 * beside the settings file and not in place of it (VENTURE #930): a
 * second `claude:` would silently discard the first, and with it the
 * hook that puts the CLI's tools through the action rules.  Left out, or
 * set to the default, the agent renders what it always did.
 */
static void
test_refused_drafts_are_rendered(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: one\n"
        "    policy:\n"
        "      rules: [exec=ask]\n"
        "    model:\n"
        "      provider: claude-code\n", &error);
    ClawtAgentConfig *agent;
    g_autoptr(LcConfig) before = NULL;
    g_autoptr(LcConfig) kept = NULL;
    g_autoptr(LcConfig) dropped = NULL;
    g_autofree gchar *before_text = NULL;
    g_autofree gchar *kept_text = NULL;
    g_autofree gchar *dropped_text = NULL;

    g_assert_no_error(error);
    agent = clawt_config_get_agent(config, "one");

    before = render_and_read(config, "one", &before_text);
    g_assert_null(strstr(before_text, "refused_drafts"));
    g_assert_cmpstr(lc_config_get_ai_claude_refused_drafts(before), ==,
                    "keep");
    g_assert_nonnull(lc_config_get_ai_claude_settings(before));

    g_assert_true(clawt_agent_config_set_string(
        agent, "model.refused_drafts", "keep"));
    kept = render_and_read(config, "one", &kept_text);
    g_assert_cmpstr(kept_text, ==, before_text);

    g_assert_true(clawt_agent_config_set_string(
        agent, "model.refused_drafts", "drop"));
    dropped = render_and_read(config, "one", &dropped_text);
    g_assert_cmpstr(lc_config_get_ai_claude_refused_drafts(dropped), ==,
                    "drop");
    g_assert_cmpstr(lc_config_get_ai_claude_settings(dropped), ==,
                    lc_config_get_ai_claude_settings(before));
}

/* Whether a load warning names @id and holds @needle. */
static gboolean
warned(ClawtConfig *config, const gchar *id, const gchar *needle)
{
    GPtrArray *warnings = clawt_config_get_warnings(config);
    g_autofree gchar *who = g_strdup_printf("agent '%s'", id);
    guint i;

    for (i = 0; i < warnings->len; i++) {
        const gchar *said = g_ptr_array_index(warnings, i);

        if (strstr(said, who) != NULL && strstr(said, needle) != NULL)
            return TRUE;
    }

    return FALSE;
}

/*
 * drop where it cannot be honoured is said at load, once per agent, and
 * the agent still runs: somebody relying on a Stop hook has to hear that
 * claude-tmux sends the refused draft.
 */
static void
test_refused_drafts_warn_on_another_cli(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(ClawtConfig) config = clawt_config_load_from_string(
        "agents:\n"
        "  - id: code\n"
        "    model: {provider: claude-code, refused_drafts: drop}\n"
        "  - id: tmux\n"
        "    model: {provider: claude-tmux, refused_drafts: drop}\n"
        "  - id: codex\n"
        "    model: {provider: codex-cli, refused_drafts: drop}\n"
        "  - id: quiet\n"
        "    model: {provider: codex-cli}\n", &error);

    g_assert_no_error(error);
    g_assert_false(warned(config, "code", "refused_drafts"));
    g_assert_true(warned(config, "tmux", "first draft"));
    g_assert_true(warned(config, "codex", "does nothing"));
    g_assert_false(warned(config, "quiet", "refused_drafts"));
    g_assert_false(clawt_agent_config_is_shadow(
        clawt_config_get_agent(config, "tmux")));
}

/*
 * The synchronous fetch asks under the context it waits on, and a
 * provider that answers after the timeout writes into nothing that has
 * gone (VENTURE #907 item 15).  The call was made with no context
 * pushed, so its answer went to the global default while this iterated
 * another -- an embedded daemon's every fetch timed out -- and the state
 * the late answer wrote into was on the returned function's stack.
 */
static void
test_fetch_waits_on_its_context_and_outlives_a_late_answer(void)
{
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(ClawtTestProvider) provider = clawt_test_provider_new(0);
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) names = NULL;

    names = clawt_model_catalog_fetch_models_from(AI_PROVIDER(provider),
                                                  "test", context, 5,
                                                  &error);
    g_assert_no_error(error);
    g_assert_nonnull(names);
    g_assert_cmpstr(names[0], ==, "clawt-test-model");
    g_assert_true(provider->models_asked_on == context);

    provider->hold_models = TRUE;
    g_clear_pointer(&names, g_strfreev);
    names = clawt_model_catalog_fetch_models_from(AI_PROVIDER(provider),
                                                  "test", context, 1,
                                                  &error);
    g_assert_null(names);
    g_assert_error(error, CLAWT_ERROR, CLAWT_ERROR_AI);

    /* the answer arrives after the wait has returned */
    g_main_context_push_thread_default(context);
    clawt_test_provider_release_models(provider);
    while (g_main_context_iteration(context, FALSE))
        ;
    g_main_context_pop_thread_default(context);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/model-catalog/fetch-waits-on-its-context",
                    test_fetch_waits_on_its_context_and_outlives_a_late_answer);
    g_test_add_func("/model-catalog/acp-is-an-agent",
                    test_acp_is_an_agent_with_its_own_default);
    g_test_add_func("/model-catalog/acp-command-is-rendered",
                    test_an_acp_agents_command_is_rendered);
    g_test_add_func("/model-catalog/models-follow-ai-glib",
                    test_models_follow_ai_glib);
    g_test_add_func("/model-catalog/refused-drafts-rendered",
                    test_refused_drafts_are_rendered);
    g_test_add_func("/model-catalog/refused-drafts-warn-on-another-cli",
                    test_refused_drafts_warn_on_another_cli);

    g_test_add_func("/model-catalog/agent-providers-are-libreclaws",
                    test_agent_providers_are_the_ones_libreclaw_runs);
    g_test_add_func("/model-catalog/new-cli-backends-resolve",
                    test_the_new_cli_backends_and_their_aliases_resolve);
    g_test_add_func("/model-catalog/http-providers-are-not-agents",
                    test_http_providers_are_not_offered_as_agents);
    g_test_add_func("/model-catalog/every-backend-is-offered",
                    test_every_libreclaw_backend_is_offered);
    g_test_add_func("/model-catalog/designer-default-takes-tools",
                    test_designer_default_can_take_tools);
    g_test_add_func("/model-catalog/agent-default-is-an-agent",
                    test_agent_default_can_be_an_agent);
    g_test_add_func("/model-catalog/entries-are-complete",
                    test_entries_are_complete);

    return g_test_run();
}
