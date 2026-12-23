/*
 * clawt-model-catalog.c - Which providers exist, and what they run
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"
#include "ai/clawt-model-catalog.h"
#include "ai/clawt-model-catalog-private.h"

#include <ai-glib.h>

/*
 * The Claude Code CLI takes short aliases and resolves them itself, so
 * these are the aliases rather than dated model ids: an alias keeps
 * working when a new snapshot lands, and a pinned id quietly does not.
 */
static const ClawtModelInfo claude_code_models[] = {
    { "opus",   "Opus",   "the most capable; slowest and dearest" },
    { "sonnet", "Sonnet", "the usual choice" },
    { "fable",  "Fable",  "for writing rather than code" },
    { "haiku",  "Haiku",  "fast and cheap; good for narrow work" }
};

static const ClawtModelInfo claude_api_models[] = {
    { "claude-opus-5-6",   "Opus 5.6",
      "needs an organization with 30-day data retention" },
    { "claude-opus-5-5",   "Opus 5.5",   NULL },
    { "claude-opus-5",     "Opus 5",     "previous release" },
    { "claude-sonnet-5-6", "Sonnet 5.6", NULL },
    { "claude-sonnet-5-5", "Sonnet 5.5", NULL },
    { "claude-fable-5-2",  "Fable 5.2",
      "needs an organization with 30-day data retention" },
    { "claude-fable-5-1",  "Fable 5.1",  NULL },
    { "claude-haiku-5-5",  "Haiku 5.5",  "fast and cheap" },
    { "claude-haiku-4-5-20251001", "Haiku 4.5", "previous release" }
};

static const ClawtModelInfo openai_models[] = {
    { "gpt-4o",      "GPT-4o",      NULL },
    { "gpt-4o-mini", "GPT-4o mini", "fast and cheap" },
    { "o3",          "o3",          "reasoning" },
    { "o4-mini",     "o4-mini",     "reasoning, cheaper" }
};

static const ClawtModelInfo gemini_models[] = {
    { "gemini-2.5-pro",   "Gemini 2.5 Pro",   NULL },
    { "gemini-2.5-flash", "Gemini 2.5 Flash", "fast and cheap" }
};

/*
 * A fallback for when there is no key to ask with.
 *
 * xAI ships new models faster than a hardcoded table can track -- this
 * one still said grok-3 and grok-4 well after newer flagships had
 * landed -- so `model.list refresh: true` asks the provider and these
 * are only what is offered when that cannot be done.
 */
static const ClawtModelInfo grok_models[] = {
    { "grok-4.7", "Grok 4.7", "the API default" },
    { "grok-4.6", "Grok 4.6", NULL },
    { "grok-4.5", "Grok 4.5", NULL }
};

/*
 * The `grok` CLI, which is a different thing from the xAI HTTP API
 * above and takes a different, shorter list.  Not asked for over the
 * network: the CLI authenticates itself and there is no key here to
 * enumerate models with.
 */
static const ClawtModelInfo grok_build_models[] = {
    { "grok-4.7",            "Grok 4.7",            "the CLI's default" },
    { "grok-4.7-build-fast", "Grok 4.7 build-fast",
      "the same model on faster infrastructure" },
    { "grok-4.6",            "Grok 4.6",            "previous release" },
    { "grok-4.5",            "Grok 4.5",            NULL }
};

/*
 * Google's `agy`, whose model names carry their effort level in the id
 * rather than in a flag.  A starting point, not the whole list: `agy
 * models` is the truth, and clawt_model_catalog_fetch_models() asks it.
 */
static const ClawtModelInfo antigravity_models[] = {
    { "gemini-4-neon-high",     "Gemini 4 Neon (high)",
      "what an agent gets when none is named" },
    { "gemini-4-neon-xhigh",    "Gemini 4 Neon (extra high)", NULL },
    { "gemini-4-neon-medium",   "Gemini 4 Neon (medium)",     NULL },
    { "gemini-3.6-flash-high",  "Gemini 3.6 Flash (high)",    NULL },
    { "gemini-3.1-pro-high",    "Gemini 3.1 Pro (high)",      NULL },
    { "claude-opus-5-5-high",   "Claude Opus 5.5 (high)",     NULL },
    { "claude-sonnet-5-5-high", "Claude Sonnet 5.5 (high)",   NULL }
};

/*
 * Cursor's `cursor-agent`, which offers over two hundred model ids --
 * every model crossed with an effort level and a fast variant.  Naming
 * them all here would be a copy of ai-glib's list that goes stale on
 * its next release, so this is the handful worth reaching for and
 * `cursor-agent models` is what a client should show.
 *
 * `auto` first because it is the CLI's own default and the right answer
 * when nobody has a reason to pick.
 */
static const ClawtModelInfo cursor_models[] = {
    { "auto",              "Auto",
      "the CLI's default; it picks per request" },
    { "composer-2.5",      "Composer 2.5",   "Cursor's own model" },
    { "claude-4.6-sonnet-medium", "Claude Sonnet 4.6", NULL },
    { "claude-4.6-opus-max", "Claude Opus 4.6 (max)", NULL },
    { "gpt-5.3-codex",     "GPT-5.3 Codex",  NULL },
    { "gemini-3.7-flash-high", "Gemini 3.7 Flash (high)", NULL }
};

/*
 * Codex's own ids, from ai-glib's AI_CODEX_CLI_MODEL_* defines.
 *
 * `gpt-6-astra` first because it is ai-glib's
 * AI_CODEX_CLI_DEFAULT_MODEL, which is what an agent gets when nobody
 * names one.
 */
static const ClawtModelInfo codex_models[] = {
    { "gpt-6-astra",         "GPT-6 Astra",   "the CLI's default" },
    { "gpt-6-sol",           "GPT-6 Sol",     NULL },
    { "gpt-6-luna",          "GPT-6 Luna",    NULL },
    { "gpt-5.6-sol",         "GPT-5.6 Sol",   NULL },
    { "gpt-5.6-terra",       "GPT-5.6 Terra", NULL },
    { "gpt-5.6-luna",        "GPT-5.6 Luna",  NULL },
    { "gpt-5.5",             "GPT-5.5",       NULL },
    { "gpt-5.4-mini",        "GPT-5.4 mini",  "smaller and cheaper" },
    { "gpt-5.3-codex-spark", "GPT-5.3 Codex Spark", NULL }
};

/*
 * An Agent Client Protocol agent is whatever program the agent's
 * model.command starts, and ACP v1 has no request that selects a model
 * -- so the one entry is the agent's own default (ai-glib's
 * AI_ACP_MODEL_DEFAULT), which is all libreclaw can honestly offer.
 */
static const ClawtModelInfo acp_models[] = {
    { "default", "The agent's own default",
      "ACP has no request that picks a model; the program's own "
      "configuration or its command line chooses" }
};

/*
 * Ollama runs whatever has been pulled locally, so these are only the
 * common ones.  open_ended is TRUE so a client offers a way to type a
 * name that is not here.
 */
static const ClawtModelInfo ollama_models[] = {
    { "llama3.3",   "Llama 3.3",   NULL },
    { "qwen2.5",    "Qwen 2.5",    NULL },
    { "mistral",    "Mistral",     NULL },
    { "deepseek-r1", "DeepSeek-R1", "reasoning" }
};

/*
 * Ordered so the ones an agent can actually run on come first.
 *
 * The `agent` column is libreclaw's list, not a preference: its
 * provider table is command-line only, and lc_provider_type_normalize()
 * refuses anything it does not know (libreclaw 0.30.0; before that it
 * rewrote it to claude-code).  Adding a name here without adding it
 * there is therefore worse than leaving it out: the client offers it,
 * the agent is created, and every turn it takes is refused.  An agent
 * configured for "openai" was therefore running Claude Code with
 * "gpt-4o" in the model field -- so those providers are offered for
 * designing an agent, where ai-glib drives them over HTTP directly, and
 * not for being one.
 */
static const ClawtProviderInfo providers[] = {
    /* ── can back an agent: libreclaw's eight CLI backends ───────── */
    { "claude-code", "Claude Code",
      "the CLI, billed against your subscription",
      claude_code_models, G_N_ELEMENTS(claude_code_models),
      TRUE, TRUE, FALSE },

    { "claude-tmux", "Claude Code (tmux)",
      "the CLI in interactive mode; billed as ordinary subscription use "
      "rather than against the Agent SDK credit pool",
      claude_code_models, G_N_ELEMENTS(claude_code_models),
      TRUE, TRUE, FALSE },

    { "grok-build", "Grok CLI",
      "xAI's grok CLI in headless mode; it edits files and runs commands, "
      "and authenticates itself rather than taking a key from here",
      grok_build_models, G_N_ELEMENTS(grok_build_models),
      TRUE, TRUE, FALSE },

    { "opencode", "OpenCode",
      "the OpenCode CLI; routes to xAI, Google, OpenAI and others itself",
      NULL, 0, TRUE, TRUE, FALSE },

    { "antigravity", "Antigravity",
      "Google's agy CLI in print mode; it edits files and runs commands, "
      "and authenticates itself rather than taking a key from here",
      antigravity_models, G_N_ELEMENTS(antigravity_models),
      TRUE, TRUE, FALSE },

    { "cursor", "Cursor",
      "Cursor's cursor-agent CLI in print mode; over two hundred models, "
      "so this list is a starting point and the CLI has the rest",
      cursor_models, G_N_ELEMENTS(cursor_models),
      TRUE, TRUE, FALSE },

    { "codex-cli", "Codex",
      "OpenAI's codex CLI via `codex exec`; it edits files and runs "
      "commands, and authenticates itself rather than taking a key from "
      "here. The one backend that keeps a sandbox: it is confined to "
      "the agent's workspace rather than run with approvals bypassed",
      codex_models, G_N_ELEMENTS(codex_models),
      TRUE, TRUE, FALSE },

    { "acp", "Any ACP agent",
      "any program that speaks the Agent Client Protocol over stdio, "
      "started from the agent's model.command (e.g. gemini "
      "--experimental-acp); it brings its own login and its own model",
      acp_models, G_N_ELEMENTS(acp_models),
      FALSE, TRUE, FALSE },

    /* ── can design an agent: ai-glib's HTTP providers ───────────── */
    { "claude", "Claude API",
      "the HTTP API; needs an API key and is billed per token",
      claude_api_models, G_N_ELEMENTS(claude_api_models),
      TRUE, FALSE, TRUE },

    { "openai", "OpenAI",
      "needs an API key",
      openai_models, G_N_ELEMENTS(openai_models), TRUE, FALSE, TRUE },

    /*
     * Anything speaking OpenAI's Chat Completions protocol: a local
     * llama.cpp or vLLM, a gateway, a hosted service that copied the
     * shape.
     *
     * No model list at all, rather than a guessed one.  ai-glib
     * documents that this provider has no built-in model id because the
     * names belong to whatever is deployed behind the URL -- and its
     * client refuses to build a request without one, so a plausible
     * default here would be a name somebody's endpoint rejects.
     * open_ended is what makes a client offer somewhere to type it.
     */
    { "openai-compatible", "OpenAI-compatible",
      "any endpoint speaking OpenAI's Chat Completions protocol -- a "
      "local server, a gateway, a hosted clone. Needs a base URL and a "
      "model name from your own deployment; there is no default for "
      "either",
      NULL, 0, TRUE, FALSE, TRUE },

    { "gemini", "Google Gemini",
      "needs an API key",
      gemini_models, G_N_ELEMENTS(gemini_models), TRUE, FALSE, TRUE },

    { "grok", "xAI Grok",
      "the HTTP API; needs an API key. For an agent, pick Grok CLI",
      grok_models, G_N_ELEMENTS(grok_models), TRUE, FALSE, TRUE },

    { "ollama", "Ollama",
      "local models; whatever you have pulled",
      ollama_models, G_N_ELEMENTS(ollama_models), TRUE, FALSE, TRUE }
};

const ClawtProviderInfo *
clawt_model_catalog_get(gsize *n_providers)
{
    g_return_val_if_fail(n_providers != NULL, NULL);

    *n_providers = G_N_ELEMENTS(providers);

    return providers;
}

const ClawtProviderInfo *
clawt_model_catalog_find_provider(const gchar *provider_id)
{
    gsize i;

    if (provider_id == NULL)
        return NULL;

    for (i = 0; i < G_N_ELEMENTS(providers); i++) {
        if (g_strcmp0(providers[i].id, provider_id) == 0)
            return &providers[i];
    }

    return NULL;
}

const gchar *
clawt_model_catalog_default_provider(void)
{
    return providers[0].id;
}

/* ── Asking the provider ─────────────────────────────────────────── */

/*
 * One synchronous fetch's state, on the heap and counted: the wait and
 * the provider's callback each hold a reference.  It was a struct on
 * the caller's stack, and a timeout returned with the provider's call
 * still pending on it -- an answer arriving later wrote into a frame
 * that was gone (VENTURE #907 item 15).
 */
typedef struct {
    gint          refs;
    GList        *models;
    GError       *error;
    gboolean      done;
    GCancellable *cancellable;
} FetchResult;

static void
fetch_result_unref(FetchResult *fetch)
{
    if (!g_atomic_int_dec_and_test(&fetch->refs))
        return;

    g_list_free_full(fetch->models, g_free);
    g_clear_error(&fetch->error);
    g_clear_object(&fetch->cancellable);
    g_free(fetch);
}

static void
on_models_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    FetchResult *fetch = user_data;
    GError *error = NULL;
    GList *models;

    models = ai_provider_list_models_finish(AI_PROVIDER(source), result,
                                            &error);

    /* a timeout already answered: this is late, and only freed */
    if (fetch->done) {
        g_list_free_full(models, g_free);
        g_clear_error(&error);
    } else {
        fetch->models = models;
        fetch->error = error;
        fetch->done = TRUE;
    }

    fetch_result_unref(fetch);
}

static gboolean
on_fetch_timeout(gpointer user_data)
{
    FetchResult *fetch = user_data;

    if (!fetch->done) {
        fetch->done = TRUE;
        g_set_error_literal(&fetch->error, CLAWT_ERROR, CLAWT_ERROR_AI,
                            "the provider did not answer in time");
        g_cancellable_cancel(fetch->cancellable);
    }

    return G_SOURCE_REMOVE;
}

GStrv
clawt_model_catalog_fetch_models_from(AiProvider    *provider,
                                      const gchar   *provider_id,
                                      GMainContext  *context,
                                      guint          timeout_seconds,
                                      GError       **error)
{
    g_autoptr(GPtrArray) names = NULL;
    g_autoptr(GMainContext) waited = NULL;
    FetchResult *fetch;
    GSource *timeout;
    GList *l;

    g_return_val_if_fail(AI_IS_PROVIDER(provider), NULL);

    waited = (context != NULL) ? g_main_context_ref(context)
                               : g_main_context_ref_thread_default();

    fetch = g_new0(FetchResult, 1);
    fetch->refs = 2;   /* this wait's, and the callback's */
    fetch->cancellable = g_cancellable_new();

    /*
     * The call is made with the context it is waited on pushed: the
     * provider's GTask, and its HTTP session's answer, arrive on the
     * thread-default, and a call made under none was answered on the
     * global default while this iterated @context -- for an embedded
     * daemon a loop nobody runs, so every fetch timed out.
     */
    g_main_context_push_thread_default(waited);
    ai_provider_list_models_async(provider, fetch->cancellable,
                                  on_models_listed, fetch);
    g_main_context_pop_thread_default(waited);

    /*
     * A bound, because a provider that never answers would otherwise
     * hang the daemon's IPC handler and every client waiting on it.
     */
    timeout = g_timeout_source_new_seconds(
        timeout_seconds > 0 ? timeout_seconds : 15);
    g_source_set_callback(timeout, on_fetch_timeout, fetch, NULL);
    g_source_attach(timeout, waited);

    while (!fetch->done)
        g_main_context_iteration(waited, TRUE);

    g_source_destroy(timeout);
    g_source_unref(timeout);

    if (fetch->error != NULL) {
        g_propagate_prefixed_error(error, g_steal_pointer(&fetch->error),
                                   "%s: ", provider_id);
        fetch_result_unref(fetch);
        return NULL;
    }

    names = g_ptr_array_new_with_free_func(g_free);

    for (l = fetch->models; l != NULL; l = l->next) {
        if (l->data != NULL)
            g_ptr_array_add(names, g_strdup(l->data));
    }

    fetch_result_unref(fetch);
    g_ptr_array_add(names, NULL);

    return (GStrv)g_ptr_array_free(g_steal_pointer(&names), FALSE);
}

GStrv
clawt_model_catalog_fetch_models(const gchar   *provider_id,
                                 GMainContext  *context,
                                 guint          timeout_seconds,
                                 GError       **error)
{
    g_autoptr(AiConfig) ai_config = NULL;
    g_autoptr(GObject) provider = NULL;
    g_autoptr(GMainContext) waited = NULL;

    g_return_val_if_fail(provider_id != NULL, NULL);

    waited = (context != NULL) ? g_main_context_ref(context)
                               : g_main_context_ref_thread_default();

    /* made under the context it will answer on, as its session must be */
    ai_config = ai_config_new();
    g_main_context_push_thread_default(waited);
    provider = ai_provider_factory_new_from_string(provider_id, ai_config,
                                                   error);
    g_main_context_pop_thread_default(waited);

    if (provider == NULL) {
        g_prefix_error(error, "%s: ", provider_id);
        return NULL;
    }

    return clawt_model_catalog_fetch_models_from(AI_PROVIDER(provider),
                                                 provider_id, waited,
                                                 timeout_seconds, error);
}

/* ── Asking without waiting ──────────────────────────────────────── */

typedef struct {
    gchar                *provider_id;
    ClawtModelsReadyFunc  ready;
    gpointer              user_data;
    GObject              *provider;
} AsyncFetch;

static void
async_fetch_free(AsyncFetch *fetch)
{
    g_clear_object(&fetch->provider);
    g_free(fetch->provider_id);
    g_free(fetch);
}

static void
on_models_listed_async(GObject *source, GAsyncResult *result,
                       gpointer user_data)
{
    AsyncFetch *fetch = user_data;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) names = NULL;
    GList *models;

    models = ai_provider_list_models_finish(AI_PROVIDER(source), result,
                                             &error);

    if (models != NULL) {
        g_autoptr(GPtrArray) array =
            g_ptr_array_new_with_free_func(g_free);
        GList *l;

        for (l = models; l != NULL; l = l->next) {
            if (l->data != NULL)
                g_ptr_array_add(array, g_strdup(l->data));
        }

        g_list_free_full(models, g_free);
        g_ptr_array_add(array, NULL);
        names = (GStrv)g_ptr_array_free(g_steal_pointer(&array), FALSE);
    } else if (error != NULL) {
        /*
         * Debug, not a warning.  A provider with no key is the ordinary
         * case -- most people have one or two -- and a warning per
         * provider per refresh would be noise in every log.
         */
        g_debug("model catalogue: %s: %s", fetch->provider_id,
                error->message);
    }

    if (fetch->ready != NULL)
        fetch->ready(fetch->provider_id, names, fetch->user_data);

    async_fetch_free(fetch);
}

void
clawt_model_catalog_fetch_models_async(const gchar          *provider_id,
                                       ClawtModelsReadyFunc  ready,
                                       gpointer              user_data)
{
    g_autoptr(AiConfig) ai_config = NULL;
    g_autoptr(GError) error = NULL;
    AsyncFetch *fetch;
    GObject *provider;

    g_return_if_fail(provider_id != NULL);

    ai_config = ai_config_new();
    provider = ai_provider_factory_new_from_string(provider_id, ai_config,
                                                    &error);

    if (provider == NULL) {
        g_debug("model catalogue: %s: %s", provider_id,
                error != NULL ? error->message : "unavailable");

        if (ready != NULL)
            ready(provider_id, NULL, user_data);

        return;
    }

    fetch = g_new0(AsyncFetch, 1);
    fetch->provider_id = g_strdup(provider_id);
    fetch->ready = ready;
    fetch->user_data = user_data;
    fetch->provider = provider;

    ai_provider_list_models_async(AI_PROVIDER(provider), NULL,
                                   on_models_listed_async, fetch);
}

const gchar *
clawt_model_catalog_acp_command_label(void)
{
	return "ACP agent command";
}

const gchar *
clawt_model_catalog_acp_command_hint(void)
{
	return "Only for the \"Any ACP agent\" provider: the program that is the "
		"agent, e.g. gemini --experimental-acp. Split like a shell would, "
		"with no shell. Its model is the program's own default.";
}
