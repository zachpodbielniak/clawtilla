/*
 * daemon-search.c - The libresearch server each agent may search through
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * An agent's `libresearch` integration names a server; the clawtilla_web_*
 * tools reach it through the client built here.  The tools ask this file
 * both whether to offer themselves and what to call, so "offered" and
 * "works" cannot disagree about which agents have a server.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

#include <ai-glib.h>
#include <string.h>

/* set on a client whose token came from a `command:` reference */
#define TOKEN_FROM_COMMAND "clawt-token-from-command"

/*
 * The agent's libresearch binding, or NULL.  An integration is
 * one_per_agent, so the first is the only one.
 */
static ClawtIntegrationBinding *
libresearch_binding(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);
    g_autoptr(GPtrArray) bindings = NULL;
    guint i;

    if (agent == NULL || clawt_agent_config_is_shadow(agent))
        return NULL;

    bindings = clawt_integration_resolve_for_agent(self->config, agent);
    for (i = 0; bindings != NULL && i < bindings->len; i++) {
        ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);

        if (g_strcmp0(clawt_integration_binding_get_info(binding)->id, "libresearch") == 0)
            return clawt_integration_binding_ref(binding);
    }

    return NULL;
}

/* What the agent's libresearch token is read from; %NULL for no token. */
static ClawtSecretRef *
token_ref(ClawtDaemon *self, const gchar *agent_id)
{
    g_autoptr(ClawtIntegrationBinding) binding = libresearch_binding(self,
                                                                     agent_id);

    return binding != NULL
        ? clawt_integration_binding_get_secret(binding, "token") : NULL;
}

/* The name a client is kept under: whose, which server, which secret. */
static gchar *
client_key(ClawtIntegrationBinding *binding, const gchar *agent_id,
           ClawtSecretRef *ref)
{
    const gchar *url = clawt_integration_binding_get_string(binding, "url");
    g_autofree gchar *described = ref != NULL
        ? clawt_secret_ref_describe(ref) : NULL;

    return g_strdup_printf("%s\x1f%s\x1f%s", agent_id,
                           url != NULL ? url : "",
                           described != NULL ? described : "");
}

AiLibresearchSearch *
clawt_daemon_search_client(ClawtDaemon *self, const gchar *agent_id,
                           GError **error)
{
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *key = NULL;
    g_autofree gchar *token = NULL;
    AiLibresearchSearch *client;

    binding = libresearch_binding(self, agent_id);
    if (binding == NULL)
        return NULL;

    ref = clawt_integration_binding_get_secret(binding, "token");
    key = client_key(binding, agent_id, ref);

    client = g_hash_table_lookup(self->search_clients, key);
    if (client != NULL)
        return g_object_ref(client);

    if (ref != NULL) {
        g_autofree gchar *used_by = g_strdup_printf(
            "integration '%s'", clawt_integration_binding_get_name(binding));

        token = clawt_daemon_secret_read(self, ref, used_by, error);
        if (token == NULL) {
            g_prefix_error(error, "the libresearch token for integration '%s': ",
                           clawt_integration_binding_get_name(binding));
            return NULL;
        }
    }

    /*
     * On the daemon's context: libsoup binds a session to the one it was
     * made on, and a client made on another sends a request whose answer
     * nothing ever reads.
     */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    client = ai_libresearch_search_new(
        clawt_integration_binding_get_string(binding, "url"), token);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    if (token != NULL)
        memset(token, 0, strlen(token));
    if (ref != NULL &&
        clawt_secret_ref_get_backend(ref) == CLAWT_SECRET_BACKEND_COMMAND)
        g_object_set_data(G_OBJECT(client), TOKEN_FROM_COMMAND,
                          GINT_TO_POINTER(1));
    /*
     * One made with a token that could not be read again just now is for
     * this call: kept, it would outlast every limit on using that token.
     */
    if (ref == NULL || clawt_daemon_secret_is_current(self, ref))
        g_hash_table_insert(self->search_clients, g_steal_pointer(&key),
                            g_object_ref(client));

    return client;
}

/* A call waiting for its agent's token. */
typedef struct {
    gchar               *agent_id;
    ClawtMcpSearchReply  reply;
    gpointer             reply_data;
} ClientWait;

static void
answer_client(ClawtDaemon *self, const gchar *agent_id,
              ClawtMcpSearchReply reply, gpointer reply_data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(AiLibresearchSearch) client =
        clawt_daemon_search_client(self, agent_id, &error);

    reply(client, error, reply_data);
}

static void
on_search_token(ClawtDaemon *self, gboolean stopped, gpointer data)
{
    ClientWait *wait = data;

    /* A stop took the clients with it, and the agent that was asking. */
    if (stopped || self->search_clients == NULL)
        wait->reply(NULL, NULL, wait->reply_data);
    else
        answer_client(self, wait->agent_id, wait->reply, wait->reply_data);

    g_free(wait->agent_id);
    g_free(wait);
}

static gboolean
has_client(ClawtDaemon *self, const gchar *agent_id)
{
    g_autoptr(ClawtIntegrationBinding) binding = libresearch_binding(self,
                                                                     agent_id);
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *key = NULL;

    if (binding == NULL)
        return FALSE;

    ref = clawt_integration_binding_get_secret(binding, "token");
    key = client_key(binding, agent_id, ref);

    return g_hash_table_contains(self->search_clients, key);
}

static void
search_for_agent(const gchar *agent_id, ClawtMcpSearchReply reply,
                 gpointer reply_data, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtSecretRef) ref = token_ref(self, agent_id);
    ClientWait *wait;

    if (has_client(self, agent_id) || clawt_daemon_secret_is_ready(self, ref)) {
        answer_client(self, agent_id, reply, reply_data);
        return;
    }

    wait = g_new0(ClientWait, 1);
    wait->agent_id = g_strdup(agent_id);
    wait->reply = reply;
    wait->reply_data = reply_data;
    clawt_daemon_secret_ask(self, ref, "libresearch", on_search_token, wait);
}

/*
 * Whether the tools are offered: a server is named, and its token can be
 * had.  A `command:` one is taken at its word, since finding out is what
 * may wait; a call says when it could not be read.
 */
static gboolean
search_available(const gchar *agent_id, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtIntegrationBinding) binding = libresearch_binding(self,
                                                                     agent_id);
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autoptr(AiLibresearchSearch) client = NULL;

    if (binding == NULL)
        return FALSE;

    ref = clawt_integration_binding_get_secret(binding, "token");
    if (ref != NULL &&
        clawt_secret_ref_get_backend(ref) == CLAWT_SECRET_BACKEND_COMMAND)
        return TRUE;

    client = clawt_daemon_search_client(self, agent_id, NULL);
    return client != NULL;
}

/*
 * A client is kept under where its token is, not what it is, so a new
 * token in the same file was not read until the daemon was restarted.
 * Every client is made again at its next search after a reload; one in
 * use holds its own reference.
 *
 * Except, on a save, one whose token a command answered: every setting
 * saved would otherwise run it at the next search, and a password manager
 * that prompts would prompt for each.  A reload somebody asked for runs it
 * again, and a save that takes the reference out drops the client, which
 * nothing could find again and which kept its token.
 */
static gboolean
client_is_stale(gpointer key, gpointer client, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_auto(GStrv) parts = g_strsplit(key, "\x1f", 2);
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *now = NULL;

    if (g_object_get_data(G_OBJECT(client), TOKEN_FROM_COMMAND) == NULL)
        return TRUE;

    binding = libresearch_binding(self, parts[0]);
    if (binding == NULL)
        return TRUE;

    ref = clawt_integration_binding_get_secret(binding, "token");
    now = client_key(binding, parts[0], ref);
    return g_strcmp0(now, key) != 0;
}

void
clawt_daemon_search_forget(ClawtDaemon *self, gboolean commands)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->search_clients == NULL)
        return;

    if (commands)
        g_hash_table_remove_all(self->search_clients);
    else
        g_hash_table_foreach_remove(self->search_clients, client_is_stale,
                                    self);
}

void
clawt_daemon_search_setup(ClawtDaemon *self)
{
    static const ClawtMcpSearchHooks hooks = { search_available,
                                               search_for_agent };

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->search_clients == NULL)
        self->search_clients = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                     g_free, g_object_unref);

    if (self->mcp_tools != NULL)
        clawt_mcp_tools_set_search_hooks(self->mcp_tools, &hooks, self);
}

void
clawt_daemon_search_teardown(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /* The tools lose the hook before the clients it hands out go. */
    if (self->mcp_tools != NULL)
        clawt_mcp_tools_set_search_hooks(self->mcp_tools, NULL, NULL);
    g_clear_pointer(&self->search_clients, g_hash_table_unref);
}
