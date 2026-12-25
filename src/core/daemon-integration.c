/*
 * daemon-integration.c - The client surface: integration.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/*
 * Writes the field table's initial values (clawt_integration_field_initial())
 * into a new integration, for every key the request did not name.
 *
 * Here, at the one door every client and the CLI create through, so a
 * new Matrix integration says `backend: matrix-glib` whichever of them
 * made it (VENTURE #717).  A client that wrote it itself would be one of
 * four copies of the rule, and the CLI and a plugin would be the two
 * that forgot.  A key the request named -- `backend=libsoup` included --
 * is the request's answer and is left alone.
 */
static void
apply_initial_values(ClawtIntegrationConfig *instance, const gchar *type_id,
                     JsonObject *payload)
{
    const ClawtIntegrationField *list;
    gsize n = 0;
    gsize i;

    list = clawt_integration_fields(type_id, &n);

    for (i = 0; i < n; i++) {
        const gchar *value = clawt_integration_field_initial(&list[i]);

        if (value == NULL || json_object_has_member(payload, list[i].key) ||
            clawt_integration_config_has_key(instance, NULL, list[i].key))
            continue;

        clawt_integration_config_set_string(instance, NULL, list[i].key,
                                            value);
    }
}

/*
 * Takes a refused integration.update back out of memory.
 *
 * The edit is already in the instance, part of it or all of it, and an
 * instance has no undo; the config as last saved is what the request
 * found, so that is what memory goes back to.  Left in place, the refused
 * change would be saved by whatever saved next.
 */
static void
undo_refused_update(ClawtDaemon *self)
{
    g_autoptr(GError) error = NULL;

    if (!clawt_daemon_reload_from_saved(self, &error))
        g_warning("integration.update: undoing a refused change: %s",
                  error->message);
}

/*
 * Whether the agents @payload names -- the scope's, and the one an
 * override is for -- are in the fleet.  Asked before anything is applied:
 * `integration scope mail typo` was saved, reached nobody and said so
 * nowhere the person who typed it would look.
 */
static gboolean
payload_agents_known(ClawtDaemon             *self,
                     ClawtIntegrationConfig  *instance,
                     JsonObject              *payload,
                     GError                 **error)
{
    g_auto(GStrv) wanted = clawt_ipc_payload_strv(payload, "agents");
    g_auto(GStrv) already = (instance != NULL)
        ? clawt_integration_config_get_agents(instance) : NULL;
    const gchar *agent = clawt_ipc_payload_string(payload, "agent");

    if (agent != NULL && *agent != '\0' &&
        !clawt_daemon_agent_known(self, agent, error))
        return FALSE;

    return clawt_daemon_agents_known(self, (const gchar *const *)wanted,
                                     (const gchar *const *)already, error);
}

/*
 * The ids of the embedded agents whose Matrix channel @instance makes
 * libreclaw's matrix-glib one.
 *
 * Such an agent cannot run: clawtillad never links matrix-glib or
 * SQLCipher (decision 0b6f1393), so its render is refused and it does not
 * start.  With new integrations on matrix-glib by default (VENTURE #717),
 * `integration add` with the default scope would otherwise save, report
 * success, and stop every embedded agent it reached at its next start --
 * a refusal the daemon could already prove at the add.
 */
static GPtrArray *
matrix_glib_embedded_agents(ClawtConfig *config,
                            ClawtIntegrationConfig *instance)
{
    GPtrArray *found = g_ptr_array_new_with_free_func(g_free);
    GPtrArray *agents;
    guint i;

    if (g_strcmp0(clawt_integration_config_get_type_id(instance),
                  "matrix") != 0)
        return found;

    agents = clawt_config_get_agents(config);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
        g_autoptr(GPtrArray) bindings = NULL;
        ClawtIntegrationBinding *matrix;

        if ((ClawtRuntimeType)clawt_agent_config_get_enum(agent,
                                                          "runtime.type") !=
                CLAWT_RUNTIME_EMBEDDED)
            continue;

        bindings = clawt_integration_resolve_for_agent(config, agent);
        matrix = clawt_integration_find_binding(bindings, "matrix");

        /*
         * Only when this instance is the agent's Matrix channel: an
         * agent's own inline block, or another instance, wins over it
         * and is not this request's doing.
         */
        if (matrix == NULL ||
            g_strcmp0(clawt_integration_binding_get_name(matrix),
                      clawt_integration_config_get_name(instance)) != 0 ||
            !clawt_integration_matrix_wants_glib(matrix))
            continue;

        g_ptr_array_add(found, g_strdup(clawt_agent_config_get_id(agent)));
    }

    return found;
}

/*
 * Refuses when @after names an agent @before did not: only a change that
 * newly breaks an agent is this request's to answer for.  An integration
 * that already reached a broken embedded agent can still have its rooms
 * edited; the render names that agent's problem on its own.
 */
static gboolean
check_matrix_glib_embedded(GPtrArray *before, GPtrArray *after,
                           GError **error)
{
    g_autoptr(GPtrArray) added = g_ptr_array_new();
    g_autofree gchar *names = NULL;
    guint i;
    guint j;

    for (i = 0; i < after->len; i++) {
        gboolean known = FALSE;

        for (j = 0; before != NULL && j < before->len; j++) {
            if (g_strcmp0(g_ptr_array_index(before, j),
                          g_ptr_array_index(after, i)) == 0)
                known = TRUE;
        }

        if (!known)
            g_ptr_array_add(added, g_ptr_array_index(after, i));
    }

    if (added->len == 0)
        return TRUE;

    g_ptr_array_add(added, NULL);
    names = g_strjoinv(", ", (gchar **)added->pdata);

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                "this puts libreclaw's matrix-glib channel on %s, which "
                "%s runtime.type: embedded, and clawtillad never links "
                "matrix-glib, so %s could not start. Set runtime.type: "
                "process on %s, or use backend=libsoup (plain rooms only)",
                names, added->len > 2 ? "run with" : "runs with",
                added->len > 2 ? "they" : "it",
                added->len > 2 ? "them" : "it");
    return FALSE;
}

/*
 * A connector added under a name whose credential was left on disk when
 * the last one was removed: named in the new instance when it was issued
 * for the same server, so every reader agrees it is connected -- the
 * relay finds the file whether the configuration names it or not.
 */
static void
adopt_kept_credential(ClawtDaemon *self, ClawtIntegrationConfig *instance)
{
    g_autofree gchar *secrets_dir =
        clawt_config_get_path_value(self->config, "secrets.dir");
    g_autofree gchar *path = NULL;
    g_autoptr(ClawtOauthToken) token = NULL;

    if (secrets_dir == NULL ||
        g_strcmp0(clawt_integration_config_get_type_id(instance),
                  "connector") != 0 ||
        clawt_integration_config_get_string(instance, NULL,
                                            "token_file") != NULL)
        return;

    token = clawt_daemon_connector_token(self, instance, NULL);

    if (token == NULL)
        return;

    path = clawt_connector_token_path(
        secrets_dir, clawt_integration_config_get_name(instance));
    clawt_integration_config_set_string(instance, NULL, "token_file", path);
}

/* integration.matrix_rooms, waiting for the account's token. */
typedef struct {
    ClawtIpcPending *pending;
    gchar           *homeserver;
} MatrixRoomsAsk;

static void
on_matrix_rooms_token(GObject *source, GAsyncResult *result, gpointer data)
{
    MatrixRoomsAsk *ask = data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *token = clawt_secret_ref_resolve_finish(result, &error);

    (void)source;

    if (token == NULL)
        clawt_ipc_pending_respond(ask->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(ask->pending),
                                CLAWT_ERROR_SECRET, error->message));
    else
        clawt_matrix_rooms_async(ask->homeserver, token, NULL,
                                 clawt_daemon_on_matrix_rooms, ask->pending);

    g_free(ask->homeserver);
    g_free(ask);
}

JsonNode *
clawt_daemon_handle_integration(
    ClawtDaemon  *self,
    const gchar  *kind,
    JsonNode     *request,
    JsonObject   *payload,
    gboolean     *handled
)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;

    builder = json_builder_new();
    *handled = TRUE;

    /*
     * The integration broker's connectors are made from the config, not
     * read from it: an edit here would be saved nowhere and undone by the
     * next reload, so it is refused with the settings that do change them.
     */
    if (g_strcmp0(kind, "integration.update") == 0 ||
        g_strcmp0(kind, "integration.remove") == 0) {
        JsonNode *refused = clawt_daemon_broker_refuse_managed(
            self, request, clawt_ipc_payload_string(payload, "name"));

        if (refused != NULL)
            return refused;
    }

    if (g_strcmp0(kind, "integration.types") == 0) {
        const ClawtIntegrationInfo *info;
        gsize n_integrations = 0;
        gsize i;

        info = clawt_integration_list(&n_integrations);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "types");
        json_builder_begin_array(builder);

        for (i = 0; i < n_integrations; i++) {
            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "id");
            json_builder_add_string_value(builder, info[i].id);
            json_builder_set_member_name(builder, "kind");
            json_builder_add_string_value(
                builder, clawt_enum_to_nick(CLAWT_TYPE_INTEGRATION_KIND,
                                            (gint)info[i].kind));
            json_builder_set_member_name(builder, "summary");
            json_builder_add_string_value(builder, info[i].summary);
            json_builder_set_member_name(builder, "one_per_agent");
            json_builder_add_boolean_value(builder, info[i].one_per_agent);
            json_builder_set_member_name(builder, "one_per_fleet");
            json_builder_add_boolean_value(builder, info[i].one_per_fleet);

            clawt_daemon_add_key_array(builder, "required_keys",
                                       info[i].required_keys);
            clawt_daemon_add_key_array(builder, "credential_keys",
                                       info[i].credential_keys);
            clawt_daemon_add_key_array(builder, "identity_keys",
                                       info[i].identity_keys);

            json_builder_end_object(builder);
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "integration.list") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtAgentConfig *agent_config = (agent_id != NULL)
            ? clawt_config_get_agent(self->config, agent_id) : NULL;
        GPtrArray *instances = clawt_config_get_integrations(self->config);
        g_autoptr(GPtrArray) warnings = NULL;
        guint i;

        if (agent_id != NULL && agent_config == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        json_builder_begin_object(builder);

        /*
         * The shared instances, whatever was asked for.  A settings page
         * shows all of them; an agent inspector shows which of them reach
         * that agent, which is the `covers` flag rather than a filter --
         * the dialog needs the ones it could turn on as well as the ones
         * that are on.
         */
        json_builder_set_member_name(builder, "integrations");
        json_builder_begin_array(builder);

        for (i = 0; instances != NULL && i < instances->len; i++) {
            ClawtIntegrationConfig *instance =
                g_ptr_array_index(instances, i);

            clawt_daemon_add_integration_object(builder, self->config,
                                                instance, agent_id);
        }

        json_builder_end_array(builder);

        /*
         * And what one agent actually has, inline blocks included.  A
         * client cannot work this out from the list above, because an
         * agent's own `integrations:` block is not an instance and never
         * appears there.
         */
        if (agent_config != NULL) {
            g_autoptr(GPtrArray) bindings =
                clawt_integration_resolve_for_agent(self->config,
                                                    agent_config);

            json_builder_set_member_name(builder, "bindings");
            json_builder_begin_array(builder);

            for (i = 0; i < bindings->len; i++)
                clawt_daemon_add_binding_object(
                    builder, g_ptr_array_index(bindings, i));

            json_builder_end_array(builder);
        }

        clawt_integration_validate_fleet(self->config, &warnings);

        json_builder_set_member_name(builder, "warnings");
        json_builder_begin_array(builder);

        for (i = 0; warnings != NULL && i < warnings->len; i++)
            json_builder_add_string_value(builder,
                                          g_ptr_array_index(warnings, i));

        json_builder_end_array(builder);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "integration.add") == 0) {
        const gchar *name = clawt_ipc_payload_string(payload, "name");
        const gchar *type_id = clawt_ipc_payload_string(payload, "type");
        ClawtIntegrationConfig *instance;

        if (!clawt_daemon_text_ok(payload, &error) ||
            !payload_agents_known(self, NULL, payload, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        instance = clawt_config_add_integration(self->config, name, type_id,
                                                &error);

        if (instance == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);

        if (clawt_integration_find(type_id) == NULL) {
            /*
             * Rolled back rather than left as a shadow.  A shadow agent
             * earns its keep because the config was already on disk when
             * we met it; here somebody has just typed a type that does
             * not exist, and the honest answer is to say so and change
             * nothing.
             */
            clawt_config_remove_integration(self->config, name);

            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "there is no integration type called "
                                       "that");
        }

        if (!clawt_daemon_apply_integration_fields(self->config, instance,
                                                   payload,
                                                   &error)) {
            clawt_config_remove_integration(self->config, name);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        apply_initial_values(instance, type_id, payload);

        {
            g_autoptr(GPtrArray) broken =
                matrix_glib_embedded_agents(self->config, instance);

            if (!check_matrix_glib_embedded(NULL, broken, &error)) {
                clawt_config_remove_integration(self->config, name);
                return clawt_ipc_error_new(request, error->code,
                                           error->message);
            }
        }

        /*
         * A connector given only a URL is a remote MCP server, and the
         * catalogue has the entry for exactly that -- so "add this
         * server" needs nothing else, from any client.
         */
        if (g_strcmp0(type_id, "connector") == 0 &&
            clawt_integration_config_get_string(instance, NULL,
                                                "provider") == NULL &&
            clawt_integration_config_get_string(instance, NULL,
                                                "url") != NULL)
            clawt_integration_config_set_string(
                instance, NULL, "provider", CLAWT_CONNECTOR_PROVIDER_REMOTE);

        /*
         * A second account on a service must carry a label of its own.
         * Refused here, where it arrives, because the label is what the
         * agent's tools are prefixed with and a duplicate would be
         * refused by the relay on every call later -- the daemon can
         * already prove that now.
         */
        if (!clawt_connector_check_new_account(
                clawt_config_get_integrations(self->config), instance,
                &error)) {
            clawt_config_remove_integration(self->config, name);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        adopt_kept_credential(self, instance);

        if (!clawt_config_save(self->config, &error)) {
            clawt_config_remove_integration(self->config, name);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        /* Reloaded once the save lands (VENTURE #249), then announced. */
        if (!clawt_daemon_reload_after_save_emit(self, "integration.changed",
                                                 name, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(builder, name);
        json_builder_end_object(builder);

        return clawt_ipc_response_new(request, json_builder_get_root(builder));
    }

    if (g_strcmp0(kind, "integration.update") == 0) {
        const gchar *name = clawt_ipc_payload_string(payload, "name");
        ClawtIntegrationConfig *instance = (name != NULL)
            ? clawt_config_get_integration(self->config, name) : NULL;

        g_autoptr(GPtrArray) broken_before = NULL;
        g_autoptr(GPtrArray) broken_after = NULL;
        g_autofree gchar *server_before = NULL;
        g_autofree gchar *server_after = NULL;

        if (instance == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no integration called that");

        if (!clawt_daemon_text_ok(payload, &error) ||
            !payload_agents_known(self, instance, payload, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        broken_before = matrix_glib_embedded_agents(self->config, instance);

        server_before = clawt_daemon_connector_server(instance);

        if (!clawt_daemon_apply_integration_fields(self->config, instance,
                                                   payload,
                                                   &error)) {
            undo_refused_update(self);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        server_after = clawt_daemon_connector_server(instance);
        broken_after = matrix_glib_embedded_agents(self->config, instance);

        if (!check_matrix_glib_embedded(broken_before, broken_after,
                                        &error)) {
            undo_refused_update(self);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        if (!clawt_config_save(self->config, &error)) {
            undo_refused_update(self);
            return clawt_ipc_error_new(request, error->code, error->message);
        }

        /* The 401 was another server's. */
        if (g_strcmp0(server_before, server_after) != 0)
            g_hash_table_remove(self->connector_sign_in_wanted, name);

        /* Reloaded once the save lands (VENTURE #249), then announced. */
        if (!clawt_daemon_reload_after_save_emit(self, "integration.changed",
                                                 name, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        return clawt_ipc_response_new(request, NULL);
    }

    if (g_strcmp0(kind, "integration.remove") == 0) {
        const gchar *name = clawt_ipc_payload_string(payload, "name");
        g_auto(GStrv) matrix_paths = NULL;

        /*
         * Copied before the instance is gone. A Matrix access file and
         * its .refresh sibling are the exception to the rule below: a
         * leftover sidecar is renewed, so the old account would come
         * back. Every other credential stays on disk: a connector's
         * names the server it was issued for, so one added later under
         * this name takes it up only for that same server.
         */
        matrix_paths = clawt_daemon_matrix_integration_token_paths(self,
                                                                   name);

        if (name == NULL ||
            !clawt_config_remove_integration(self->config, name))
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no integration called that");

        if (!clawt_config_save(self->config, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        clawt_daemon_matrix_forget_async(self,
                                         (const gchar *const *)matrix_paths);
        g_hash_table_remove(self->connector_sign_in_wanted, name);

        if (!clawt_daemon_reload_after_save_emit(self, "integration.changed",
                                                 name, &error))
            return clawt_ipc_error_new(request, error->code, error->message);

        return clawt_ipc_response_new(request, NULL);
    }

    if (g_strcmp0(kind, "integration.health") == 0) {
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        const gchar *name = clawt_ipc_payload_string(payload, "integration");
        ClawtAgentConfig *agent_config = (agent_id != NULL)
            ? clawt_config_get_agent(self->config, agent_id) : NULL;
        g_autoptr(GPtrArray) bindings = NULL;
        HealthRun *run;
        guint i;

        if (agent_config == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "no such agent");

        bindings = clawt_integration_resolve_for_agent(self->config,
                                                       agent_config);

        run = g_new0(HealthRun, 1);
        run->daemon = self;
        run->pending = clawt_ipc_server_defer(self->ipc_server, request);
        run->checks = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_integration_binding_unref);
        run->results = g_ptr_array_new_with_free_func(
            (GDestroyNotify)clawt_daemon_health_result_free);
        run->timeout = (guint)clawt_ipc_payload_int(payload, "timeout", 10);

        if (run->pending == NULL) {
            clawt_daemon_health_run_free(run);
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");
        }

        for (i = 0; i < bindings->len; i++) {
            ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);

            if (name != NULL &&
                g_strcmp0(clawt_integration_binding_get_name(binding),
                          name) != 0 &&
                g_strcmp0(clawt_integration_binding_get_info(binding)->id,
                          name) != 0)
                continue;

            g_ptr_array_add(run->checks,
                            clawt_integration_binding_ref(binding));
        }

        clawt_daemon_health_run_start(run);

        /*
         * NULL, not a frame: the answer goes out from health_run_finish()
         * when the last check comes back.  A handler that waits here
         * would hold the daemon's main context for the whole timeout,
         * which is exactly the ten seconds in which nothing else is
         * routed.
         */
        return NULL;
    }

    if (g_strcmp0(kind, "integration.notify_test") == 0) {
        const gchar *name = clawt_ipc_payload_string(payload, "integration");
        ClawtIpcPending *pending;

        if (self->notifier == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                       "this daemon has no notifier");

        pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (pending == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");

        /*
         * A notifier is the one thing in a fleet you cannot tell is
         * working by looking at it: it is correct precisely when nothing
         * happens. This is the button that makes something happen.
         */
        clawt_notifier_test_async(self->notifier, name, NULL,
                                  clawt_daemon_on_notify_tested, pending);

        return NULL;
    }

    if (g_strcmp0(kind, "integration.matrix_flows") == 0)
        return clawt_daemon_matrix_flows(self, request, payload);

    if (g_strcmp0(kind, "integration.matrix_login_await") == 0)
        return clawt_daemon_matrix_await(self, request, payload);

    if (g_strcmp0(kind, "integration.matrix_login") == 0) {
        const gchar *name = clawt_ipc_payload_string(payload, "integration");
        const gchar *homeserver = clawt_ipc_payload_string(payload,
                                                           "homeserver");
        const gchar *user = clawt_ipc_payload_string(payload, "user");
        const gchar *password = clawt_ipc_payload_string(payload, "password");
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        const gchar *flow_kind = clawt_ipc_payload_string(payload, "flow");
        ClawtIntegrationConfig *instance = (name != NULL)
            ? clawt_config_get_integration(self->config, name) : NULL;
        MatrixLogin *login;

        if (instance == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no integration called that");

        /*
         * SSO and OIDC do not take a password. Password login is the
         * path with no flow, or flow "password", and it does not discover:
         * a mock that answers every URL with a login body would otherwise
         * look like a successful discovery.
         */
        if (g_strcmp0(flow_kind, "sso") == 0 ||
            g_strcmp0(flow_kind, "oidc") == 0)
            return clawt_daemon_matrix_browser_login(self, request, payload);

        if (homeserver == NULL)
            homeserver = clawt_integration_config_get_string(instance,
                                                             agent_id,
                                                             "homeserver");

        if (homeserver == NULL || user == NULL || password == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "a homeserver, a user and a password "
                                       "are all needed");

        /*
         * The agent id becomes part of the token's filename, so it is
         * checked here rather than folded there.  An id holding a
         * separator would have put a live Matrix access token outside
         * the 0700 secrets directory -- on top of whatever it named --
         * and then written that path into clawtilla.yaml, so the
         * traversal survived a restart.  clawt_connector_token_path()
         * had already learned this about instance names.
         *
         * An id that names no agent is refused in the same breath: a
         * per-agent override for an agent that does not exist reaches
         * nobody, so writing its credential to disk is pure cost.
         */
        if (agent_id != NULL) {
            if (!clawt_is_valid_id(agent_id))
                return clawt_ipc_error_new(request,
                                           CLAWT_ERROR_INVALID_ARGUMENT,
                                           "that is not an agent id");

            if (clawt_agent_manager_get(self->agents, agent_id) == NULL)
                return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                           "there is no agent called that");
        }

        login = g_new0(MatrixLogin, 1);
        login->daemon = self;
        login->pending = clawt_ipc_server_defer(self->ipc_server, request);
        login->name = g_strdup(name);
        login->agent_id = g_strdup(agent_id);
        login->homeserver = g_strdup(homeserver);

        if (login->pending == NULL) {
            clawt_daemon_matrix_login_free(login);
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");
        }

        {
            g_autofree gchar *device = g_strdup_printf(
                "clawtilla (%s)", agent_id != NULL ? agent_id : name);

            clawt_matrix_login_async(homeserver, user, password, device, NULL,
                                     clawt_daemon_on_matrix_login, login);
        }

        return NULL;
    }

    if (g_strcmp0(kind, "integration.matrix_rooms") == 0) {
        const gchar *name = clawt_ipc_payload_string(payload, "integration");
        const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
        ClawtIntegrationConfig *instance = (name != NULL)
            ? clawt_config_get_integration(self->config, name) : NULL;
        g_autoptr(ClawtSecretRef) ref = NULL;
        g_autofree gchar *secrets_dir = NULL;
        const gchar *homeserver;
        ClawtIpcPending *pending;
        MatrixRoomsAsk *ask;

        if (instance == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_FOUND,
                                       "there is no integration called that");

        homeserver = clawt_integration_config_get_string(instance, agent_id,
                                                         "homeserver");
        ref = clawt_integration_config_get_secret(instance, agent_id,
                                                  "access_token");

        if (homeserver == NULL || ref == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_CONFIG_INVALID,
                                       "sign in first: there is no "
                                       "homeserver and token to list with");

        secrets_dir = clawt_config_get_path_value(self->config, "secrets.dir");
        pending = clawt_ipc_server_defer(self->ipc_server, request);

        if (pending == NULL)
            return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                       "this request cannot be answered "
                                       "later");

        ask = g_new0(MatrixRoomsAsk, 1);
        ask->pending = pending;
        ask->homeserver = g_strdup(homeserver);

        /* A password manager may take its time: never on the loop. */
        g_main_context_push_thread_default(self->main_context);
        clawt_secret_ref_resolve_async(
            ref, secrets_dir,
            (guint)clawt_config_get_int(self->config,
                                        "secrets.command_timeout_seconds"),
            NULL, on_matrix_rooms_token, ask);
        g_main_context_pop_thread_default(self->main_context);

        return NULL;
    }

    *handled = FALSE;
    return NULL;
}
