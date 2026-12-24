/*
 * daemon-view.c - Remote view: view.*
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon's side of remote view (docs/remote-view.org).  A client
 * turns the eye on in one conversation and sends `view.offer`; the
 * agent's relay sends `view.rpc` for each tool call; the daemon pushes
 * `view.call` to the offering connection and answers the relay when that
 * connection sends `view.result` back.  The leases and the calls in
 * flight live in #ClawtViewDesk; this file decides who may do what.
 *
 * Nothing here waits.  A call is deferred (clawt_ipc_server_defer()) and
 * answered from the desk's callback -- the client's answer, its timeout,
 * or the lease ending -- so a slow capture on the operator's machine
 * never holds the main context that every other agent and client share.
 * The link's MCP path once correlated replies synchronously and had to
 * refuse a tool for it (docs/computers.org); this one never did.
 *
 * Who decides what:
 *  - which room and agent a call may use: the desk (one lease per room,
 *    for that room's agent, and an unknown room is "off");
 *  - observe or drive: clawt_view_tool_class(), here, never the client;
 *  - whether a drive call needs asking: policy.rules, as
 *    `view:ENDPOINT.TOOL` with the desktop_input class, through the same
 *    clawt_daemon_policy_request() that policy.check uses.
 */

#include "clawtilla.h"

#include <string.h>

#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"

/* ── Events ──────────────────────────────────────────────────────── */

/*
 * Told to every client, so each one's eye and banner follow the lease
 * whoever turned it on or off -- another window, the CLI, a hotkey, the
 * lease running out.  Never the endpoints' tool lists: an event is a
 * line in the event log, and that log is about what happened.
 */
static void
publish_lease(ClawtDaemon *self, const gchar *kind, ClawtViewLease *lease,
              const gchar *reason)
{
    g_autoptr(ClawtEvent) event = NULL;
    g_autoptr(JsonNode) summary = NULL;
    g_autofree gchar *endpoints = NULL;
    JsonArray *array;
    GString *names = g_string_new(NULL);
    guint i;

    if (self->bus == NULL)
        return;

    array = clawt_view_lease_get_endpoints(lease);
    for (i = 0; i < json_array_get_length(array); i++) {
        JsonNode *node = json_array_get_element(array, i);
        JsonObject *object = JSON_NODE_HOLDS_OBJECT(node)
                                 ? json_node_get_object(node) : NULL;
        const gchar *name = object != NULL
            ? json_object_get_string_member_with_default(object, "name", NULL)
            : NULL;

        if (name == NULL)
            continue;
        if (names->len > 0)
            g_string_append_c(names, ',');
        g_string_append(names, name);
    }
    endpoints = g_string_free(names, FALSE);

    event = clawt_event_new(kind, clawt_view_lease_get_agent(lease));
    clawt_event_set_detail(event, "lease", clawt_view_lease_get_id(lease));
    clawt_event_set_detail(event, "room", clawt_view_lease_get_room(lease));
    clawt_event_set_detail(event, "agent", clawt_view_lease_get_agent(lease));
    clawt_event_set_detail(event, "drive",
                           clawt_view_lease_get_drive(lease) ? "true" : "false");
    clawt_event_set_detail_int(event, "expires_at",
                               clawt_view_lease_get_expires_at(lease));
    clawt_event_set_detail(event, "endpoints", endpoints);
    if (reason != NULL)
        clawt_event_set_detail(event, "reason", reason);
    clawt_event_bus_publish(self->bus, event);
}

static void
on_desk_offered(ClawtViewDesk *desk, ClawtViewLease *lease, gpointer data)
{
    publish_lease(CLAWT_DAEMON(data), "view.offered", lease, NULL);
}

static void
on_desk_withdrawn(ClawtViewDesk *desk, ClawtViewLease *lease,
                  const gchar *reason, gpointer data)
{
    publish_lease(CLAWT_DAEMON(data), "view.withdrawn", lease, reason);
}

/* One line per call in the event log: who, what, and how it ended. */
static void
publish_call(ClawtDaemon *self, const gchar *agent, const gchar *room,
             const gchar *endpoint, const gchar *tool, ClawtViewClass klass,
             const gchar *outcome, gint64 started)
{
    g_autoptr(ClawtEvent) event = NULL;

    if (self->bus == NULL)
        return;

    event = clawt_event_new("view.call", agent);
    clawt_event_set_detail(event, "agent", agent);
    clawt_event_set_detail(event, "room", room != NULL ? room : "");
    clawt_event_set_detail(event, "endpoint", endpoint);
    clawt_event_set_detail(event, "tool", tool);
    clawt_event_set_detail(event, "class",
                           klass == CLAWT_VIEW_CLASS_DRIVE ? "drive" : "observe");
    clawt_event_set_detail(event, "outcome", outcome);
    clawt_event_set_detail_int(event, "ms",
                               (g_get_monotonic_time() - started) / 1000);
    clawt_event_bus_publish(self->bus, event);
}

/* ── Wiring ──────────────────────────────────────────────────────── */

static gboolean
push_to_client(guint64 client, JsonNode *frame, gpointer data)
{
    ClawtDaemon *self = data;

    return self->ipc_server != NULL &&
           clawt_ipc_server_push_to(self->ipc_server, client, frame);
}

static void
on_client_closed(ClawtIpcServer *server, guint64 client, gpointer data)
{
    ClawtDaemon *self = data;

    if (self->view_desk != NULL)
        clawt_view_desk_client_closed(self->view_desk, client);
}

void
clawt_daemon_view_start(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->view_desk != NULL)
        return;

    self->view_desk = clawt_view_desk_new(self->main_context);
    clawt_view_desk_set_push_func(self->view_desk, push_to_client, self, NULL);
    g_signal_connect(self->view_desk, "offered",
                     G_CALLBACK(on_desk_offered), self);
    g_signal_connect(self->view_desk, "withdrawn",
                     G_CALLBACK(on_desk_withdrawn), self);

    if (self->ipc_server != NULL)
        self->view_closed_handler =
            g_signal_connect(self->ipc_server, "client-closed",
                             G_CALLBACK(on_client_closed), self);
}

void
clawt_daemon_view_stop(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->ipc_server != NULL && self->view_closed_handler != 0) {
        g_signal_handler_disconnect(self->ipc_server,
                                    self->view_closed_handler);
        self->view_closed_handler = 0;
    }

    /*
     * Every lease ends, and every call in flight is answered, before the
     * desk goes -- with the event, so a client still connected for the
     * last moment draws the eye off rather than on for ever.
     */
    if (self->view_desk != NULL) {
        clawt_view_desk_withdraw_all(self->view_desk, "stopped");
        g_signal_handlers_disconnect_by_data(self->view_desk, self);
        g_clear_object(&self->view_desk);
    }
}

/* ── Helpers ─────────────────────────────────────────────────────── */

static JsonNode *
empty_reply(JsonNode *request)
{
    /* json_node_init_object() takes a reference of its own. */
    g_autoptr(JsonObject) empty = json_object_new();

    return clawt_ipc_response_new(request,
                                  json_node_init_object(json_node_alloc(),
                                                        empty));
}

static gboolean
agent_may_use(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtAgentConfig *config = clawt_config_get_agent(self->config, agent_id);

    return config != NULL &&
           clawt_agent_config_get_boolean(config, "tools.remote_view");
}

/*
 * A JSON-RPC answer to the agent's call, in the shape an MCP client
 * expects of tools/call: text content, and isError when it did not work.
 */
static JsonNode *
rpc_text(JsonNode *id, const gchar *text, gboolean is_error)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "jsonrpc");
    json_builder_add_string_value(builder, "2.0");
    json_builder_set_member_name(builder, "id");
    if (id != NULL)
        json_builder_add_value(builder, json_node_copy(id));
    else
        json_builder_add_null_value(builder);
    json_builder_set_member_name(builder, "result");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "content");
    json_builder_begin_array(builder);
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "type");
    json_builder_add_string_value(builder, "text");
    json_builder_set_member_name(builder, "text");
    json_builder_add_string_value(builder, text);
    json_builder_end_object(builder);
    json_builder_end_array(builder);
    json_builder_set_member_name(builder, "isError");
    json_builder_add_boolean_value(builder, is_error);
    json_builder_end_object(builder);
    json_builder_end_object(builder);

    return json_builder_get_root(builder);
}

static JsonNode *
rpc_reply(JsonNode *request, JsonNode *rpc)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "response");
    json_builder_add_value(builder, rpc);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/*
 * Which of the agent's conversations a call came from.
 *
 * The relay sends CLAWTILLA_ROOM_ID, which libreclaw sets on the CLI it
 * spawns for that conversation -- but the agent's own bash runs on the
 * host, so it can set that variable and run the same relay itself.  A
 * lease is looked up by room, so naming the leased room *is* the grant:
 * the claim was trusted, and a turn in another conversation -- an
 * inbox, a peer-started room, a read-only routine -- could reach the
 * operator's screen through a lease offered for their DM (VENTURE #864).
 * The claim is believed only while the agent has a turn running in that
 * room, the rule turn_room is held to.  With no claim, a call is placed
 * only when the agent has exactly one turn running: with two, picking
 * one would hand one conversation's screen to a call made from the
 * other.
 */
static const gchar *
call_room(ClawtDaemon *self, const gchar *agent_id, const gchar *given,
          gchar **owned)
{
    ClawtAgent *agent;
    g_autoptr(GPtrArray) rooms = NULL;
    guint i;

    agent = self->agents != NULL
                ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    if (agent == NULL)
        return NULL;

    rooms = clawt_agent_dup_running_rooms(agent);
    if (rooms == NULL)
        return NULL;

    if (given != NULL && *given != '\0') {
        for (i = 0; i < rooms->len; i++) {
            if (g_strcmp0(g_ptr_array_index(rooms, i), given) == 0)
                return given;
        }

        return NULL;
    }

    if (rooms->len != 1)
        return NULL;

    *owned = g_strdup(g_ptr_array_index(rooms, 0));
    return *owned;
}

/*
 * The policy answer for one remote-view call: the agent's rules, then
 * the overrides every door applies -- a read-only routine's turn, a
 * consultation, a linked fleet's cap.  A rehearsal's copy never reaches
 * a real screen at all: it is denied outright, since what it would do
 * there is not a copy of anything.
 */
static ClawtPolicyMode
view_policy_mode(ClawtDaemon *self, const gchar *agent_id, const gchar *room,
                 const gchar *policy_tool, ClawtActionClass action,
                 gchar **rule)
{
    ClawtAgentConfig *config = clawt_config_get_agent(self->config, agent_id);
    ClawtPolicyMode mode;

    if (clawt_daemon_rehearsal_of(self, agent_id) != NULL) {
        *rule = g_strdup("a rehearsal never reaches the operator's real "
                         "screen");
        return CLAWT_POLICY_DENY;
    }

    mode = clawt_policy_mode_for(config, policy_tool, action, rule);

    if (action != CLAWT_ACTION_READ && self->mcp_tools != NULL &&
        clawt_mcp_tools_turn_is_read_only(self->mcp_tools, agent_id, room)) {
        g_free(*rule);
        *rule = g_strdup("this is a read-only routine run; report what you "
                         "find instead of acting on it");
        return CLAWT_POLICY_DENY;
    }

    if (self->mcp_tools != NULL &&
        clawt_mcp_tools_consult_withholds(policy_tool, action) &&
        clawt_mcp_tools_turn_is_consult(self->mcp_tools, agent_id, room)) {
        g_free(*rule);
        *rule = g_strdup(CLAWT_CONSULT_RULE);
        return CLAWT_POLICY_DENY;
    }

    {
        ClawtPolicyMode cap = clawt_daemon_federation_cap(self, agent_id, room,
                                                          policy_tool, action);
        ClawtPolicyMode both = clawt_fed_policy_stricter(mode, cap);

        if (both != mode) {
            g_free(*rule);
            *rule = g_strdup("this turn works for a linked fleet, and its "
                             "grant caps what may be done for it");
            mode = both;
        }
    }
    return mode;
}

/* ── One call ────────────────────────────────────────────────────── */

typedef struct {
    ClawtDaemon     *daemon;     /* reffed */
    ClawtIpcPending *pending;    /* owned until answered */
    JsonNode        *rpc_id;     /* the agent's JSON-RPC id */
    gchar           *agent;
    gchar           *room;
    gchar           *lease_id;
    gchar           *endpoint;
    gchar           *tool;
    JsonObject      *arguments;
    ClawtViewClass   klass;
    gint64           started;
} ViewCall;

static void
view_call_free(ViewCall *call)
{
    g_object_unref(call->daemon);
    g_clear_pointer(&call->rpc_id, json_node_unref);
    g_free(call->agent);
    g_free(call->room);
    g_free(call->lease_id);
    g_free(call->endpoint);
    g_free(call->tool);
    g_clear_pointer(&call->arguments, json_object_unref);
    g_free(call);
}

/* Answers the relay and the event log, once, and frees the call. */
static void
view_call_answer(ViewCall *call, JsonNode *rpc, const gchar *outcome)
{
    clawt_ipc_pending_respond(
        call->pending,
        rpc_reply(clawt_ipc_pending_get_request(call->pending), rpc));
    publish_call(call->daemon, call->agent, call->room, call->endpoint,
                 call->tool, call->klass, outcome, call->started);
    view_call_free(call);
}

static void
on_call_done(JsonNode *response, const GError *error, gpointer data)
{
    ViewCall *call = data;
    JsonNode *rpc;

    if (error != NULL) {
        view_call_answer(call, rpc_text(call->rpc_id, error->message, TRUE),
                         g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT)
                             ? "timeout" : "withdrawn");
        return;
    }

    /*
     * The client answered with its own JSON-RPC response, whose id is
     * the desk's call id.  The agent's relay is waiting for *its* id, so
     * the answer goes back under that one; a response that is not an
     * object at all is reported as the client's fault, not passed on.
     */
    if (!JSON_NODE_HOLDS_OBJECT(response) ||
        json_node_get_object(response) == NULL) {
        view_call_answer(call, rpc_text(call->rpc_id,
                                        "The operator's client sent an answer "
                                        "that was not a JSON-RPC response.",
                                        TRUE),
                         "malformed");
        return;
    }

    rpc = json_node_copy(response);
    json_object_set_member(json_node_get_object(rpc), "id",
                           call->rpc_id != NULL ? json_node_copy(call->rpc_id)
                                                : json_node_new(JSON_NODE_NULL));
    view_call_answer(call, rpc,
                     json_object_has_member(json_node_get_object(rpc), "error")
                         ? "error" : "ok");
}

/*
 * Sends the call to the client.  The lease is looked up again: a policy
 * ask can take minutes, and the eye may have gone off meanwhile.
 */
static void
view_call_dispatch(ViewCall *call)
{
    ClawtDaemon *self = call->daemon;
    ClawtViewLease *lease = self->view_desk != NULL
        ? clawt_view_desk_find(self->view_desk, call->agent, call->room)
        : NULL;
    gint64 timeout;

    if (lease == NULL ||
        g_strcmp0(clawt_view_lease_get_id(lease), call->lease_id) != 0) {
        view_call_answer(call, rpc_text(call->rpc_id,
                                        CLAWT_VIEW_WITHDRAWN_MESSAGE, TRUE),
                         "withdrawn");
        return;
    }

    /* A drive call reaches outside the fleet: a rerun must know it did. */
    if (call->klass == CLAWT_VIEW_CLASS_DRIVE && self->agents != NULL) {
        ClawtAgent *agent = clawt_agent_manager_get(self->agents, call->agent);
        g_autofree gchar *what = g_strdup_printf("remote view: %s.%s",
                                                 call->endpoint, call->tool);

        if (agent != NULL)
            clawt_agent_mark_outward(agent, call->room, what);
    }

    timeout = clawt_config_get_int(self->config,
                                   "remote_view.call_timeout_seconds");
    clawt_view_desk_call(self->view_desk, lease, call->endpoint, call->tool,
                         call->arguments,
                         (guint)CLAMP(timeout, 1, 3600) * 1000,
                         on_call_done, call);
}

static void
on_policy_reply(gboolean allowed, const gchar *refusal, gpointer data)
{
    ViewCall *call = data;

    if (allowed) {
        view_call_dispatch(call);
        return;
    }

    view_call_answer(call,
                     rpc_text(call->rpc_id,
                              refusal != NULL ? refusal
                                              : "The operator did not allow "
                                                "this call. Do not retry it.",
                              TRUE),
                     "refused");
}

/*
 * view_status and view_list_tools: answered here, from the lease, with
 * no round trip to the client.
 */
static JsonNode *
status_text(ClawtDaemon *self, ClawtViewLease *lease, gboolean list_tools,
            const gchar *only_endpoint)
{
    g_autoptr(GString) text = g_string_new(NULL);
    g_autofree gchar *label = clawt_view_lease_label(lease);
    JsonArray *endpoints = clawt_view_lease_get_endpoints(lease);
    gboolean drive = clawt_view_lease_get_drive(lease) &&
        clawt_config_get_boolean(self->config, "remote_view.allow_drive");
    guint i;

    if (!list_tools) {
        g_string_append_printf(text, "%s.\nDrive: %s.\nEndpoints:", label,
                               drive ? "on -- you may act, and each action "
                                       "may ask the operator first"
                                     : "off -- observing tools only");
        for (i = 0; i < json_array_get_length(endpoints); i++) {
            JsonObject *endpoint = json_array_get_object_element(endpoints, i);

            g_string_append_printf(text, " %s",
                json_object_get_string_member_with_default(endpoint, "name", "?"));
        }
        g_string_append(text, ".\nPaths and window ids are on the "
                              "operator's machine, not yours.");
        return json_node_init_string(json_node_alloc(), text->str);
    }

    for (i = 0; i < json_array_get_length(endpoints); i++) {
        JsonObject *endpoint = json_array_get_object_element(endpoints, i);
        const gchar *name =
            json_object_get_string_member_with_default(endpoint, "name", NULL);
        JsonNode *tools_node;
        JsonArray *tools;
        guint j;

        if (name == NULL ||
            (only_endpoint != NULL && g_strcmp0(name, only_endpoint) != 0))
            continue;

        g_string_append_printf(text, "## %s\n", name);
        tools_node = json_object_get_member(endpoint, "tools");
        tools = (tools_node != NULL && JSON_NODE_HOLDS_ARRAY(tools_node))
                    ? json_node_get_array(tools_node) : NULL;
        for (j = 0; tools != NULL && j < json_array_get_length(tools); j++) {
            JsonObject *tool = json_array_get_object_element(tools, j);
            const gchar *tool_name = tool != NULL
                ? json_object_get_string_member_with_default(tool, "name", NULL)
                : NULL;
            ClawtViewClass klass;

            if (tool_name == NULL)
                continue;

            klass = clawt_view_tool_class(name, tool_name);
            g_string_append_printf(text, "- %s [%s]: %s\n", tool_name,
                klass == CLAWT_VIEW_CLASS_OBSERVE ? "observe"
                    : (drive ? "drive" : "drive, refused: Drive is off"),
                json_object_get_string_member_with_default(tool, "description", ""));
        }
        g_string_append_c(text, '\n');
    }

    if (text->len == 0)
        g_string_append(text, only_endpoint != NULL
                                  ? "That endpoint was not offered."
                                  : "No endpoints were offered.");
    return json_node_init_string(json_node_alloc(), text->str);
}

static JsonNode *
handle_rpc(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    const gchar *socket_agent = clawt_ipc_server_get_current_agent(self->ipc_server);
    const gchar *agent_id = socket_agent != NULL
        ? socket_agent : clawt_ipc_payload_string(payload, "agent");
    JsonNode *rpc_node = payload != NULL
        ? json_object_get_member(payload, "request") : NULL;
    JsonObject *rpc;
    JsonObject *params;
    JsonNode *rpc_id;
    JsonNode *arguments_node;
    JsonObject *arguments;
    const gchar *tool;
    g_autofree gchar *owned_room = NULL;
    const gchar *room;
    ClawtViewLease *lease;
    g_autofree gchar *endpoint = NULL;
    g_autofree gchar *inner_tool = NULL;
    g_autoptr(JsonObject) inner_arguments = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *policy_tool = NULL;
    g_autofree gchar *rule = NULL;
    ClawtViewClass klass;
    ClawtPolicyMode mode;
    ClawtIpcPending *pending;
    ViewCall *call;

    if (agent_id == NULL || rpc_node == NULL ||
        !JSON_NODE_HOLDS_OBJECT(rpc_node) ||
        (rpc = json_node_get_object(rpc_node)) == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "agent and request are both required");

    /*
     * From the operator's socket a call must carry the agent's own token,
     * as tool.rpc does; from an agent's socket the socket is the identity
     * and the filter has already pinned `agent` to it.
     */
    if (socket_agent == NULL &&
        !clawt_daemon_authenticate_agent(agent_id,
                                         clawt_ipc_payload_string(payload, "token"),
                                         self))
        return clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
                                   "that is not this agent's token");

    rpc_id = json_object_get_member(rpc, "id");
    params = json_object_get_member(rpc, "params") != NULL &&
             JSON_NODE_HOLDS_OBJECT(json_object_get_member(rpc, "params"))
                 ? json_object_get_object_member(rpc, "params") : NULL;
    tool = params != NULL
        ? json_object_get_string_member_with_default(params, "name", NULL)
        : NULL;
    arguments_node = params != NULL ? json_object_get_member(params, "arguments")
                                    : NULL;
    arguments = (arguments_node != NULL && JSON_NODE_HOLDS_OBJECT(arguments_node))
                    ? json_node_get_object(arguments_node) : NULL;

    if (g_strcmp0(json_object_get_string_member_with_default(rpc, "method", ""),
                  "tools/call") != 0 || tool == NULL)
        return rpc_reply(request, rpc_text(rpc_id, "remote view answers "
                                           "tools/call only", TRUE));

    /* Off for the fleet, or for this agent: the same answer as no lease. */
    if (self->view_desk == NULL ||
        !clawt_config_get_boolean(self->config, "remote_view.enabled") ||
        !agent_may_use(self, agent_id))
        return rpc_reply(request, rpc_text(rpc_id, CLAWT_VIEW_OFF_MESSAGE, TRUE));

    room = call_room(self, agent_id, clawt_ipc_payload_string(payload, "room"),
                     &owned_room);
    lease = clawt_view_desk_find(self->view_desk, agent_id, room);

    if (lease == NULL)
        return rpc_reply(request, rpc_text(rpc_id, CLAWT_VIEW_OFF_MESSAGE,
                                           g_strcmp0(tool, "view_status") != 0));

    if (g_strcmp0(tool, "view_status") == 0 ||
        g_strcmp0(tool, "view_list_tools") == 0) {
        g_autoptr(JsonNode) text = status_text(
            self, lease, g_strcmp0(tool, "view_list_tools") == 0,
            arguments != NULL
                ? json_object_get_string_member_with_default(arguments, "endpoint", NULL)
                : NULL);

        return rpc_reply(request, rpc_text(rpc_id, json_node_get_string(text),
                                           FALSE));
    }

    if (!clawt_view_relay_route(tool, arguments, &endpoint, &inner_tool,
                                &inner_arguments, &error))
        return rpc_reply(request, rpc_text(rpc_id, error->message, TRUE));

    if (!clawt_view_lease_has_endpoint(lease, endpoint)) {
        g_autofree gchar *text = g_strdup_printf(
            "The operator did not offer the %s endpoint; view_status lists "
            "the ones they did.", endpoint);

        return rpc_reply(request, rpc_text(rpc_id, text, TRUE));
    }

    /*
     * Observe or drive is decided here, from the daemon's table, never
     * from anything the client said about its own tools.
     */
    klass = clawt_view_tool_class(endpoint, inner_tool);
    if (klass == CLAWT_VIEW_CLASS_DRIVE &&
        (!clawt_view_lease_get_drive(lease) ||
         !clawt_config_get_boolean(self->config, "remote_view.allow_drive"))) {
        g_autofree gchar *text = g_strdup_printf(
            "%s.%s acts on the operator's machine, and they have not allowed "
            "driving -- only observing tools work. Do not retry; ask them to "
            "switch Drive on if you need it.", endpoint, inner_tool);

        publish_call(self, agent_id, room, endpoint, inner_tool, klass,
                     "refused", g_get_monotonic_time());
        return rpc_reply(request, rpc_text(rpc_id, text, TRUE));
    }

    /*
     * An observing tool is waved through as a read, so its arguments must
     * only look as well (VENTURE #996).  The client checks this again.
     */
    if (!clawt_view_check_observe_arguments(endpoint, inner_tool,
                                            inner_arguments, &error)) {
        publish_call(self, agent_id, room, endpoint, inner_tool, klass,
                     "refused", g_get_monotonic_time());
        return rpc_reply(request, rpc_text(rpc_id, error->message, TRUE));
    }

    policy_tool = clawt_view_policy_tool_name(endpoint, inner_tool);
    mode = view_policy_mode(self, agent_id, room, policy_tool,
                            klass == CLAWT_VIEW_CLASS_DRIVE
                                ? CLAWT_ACTION_DESKTOP_INPUT : CLAWT_ACTION_READ,
                            &rule);

    if (mode == CLAWT_POLICY_DENY || mode == CLAWT_POLICY_HAND_BACK ||
        mode == CLAWT_POLICY_STUB) {
        g_autofree gchar *text = g_strdup_printf(
            "Refused by the action rule '%s'. This is a standing rule, not a "
            "mistake in your call: do not retry it.",
            rule != NULL ? rule : policy_tool);

        publish_call(self, agent_id, room, endpoint, inner_tool, klass,
                     "refused", g_get_monotonic_time());
        return rpc_reply(request, rpc_text(rpc_id, text, TRUE));
    }

    pending = clawt_ipc_server_defer(self->ipc_server, request);
    if (pending == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_FAILED,
                                   "this request cannot be answered later");

    call = g_new0(ViewCall, 1);
    call->daemon = g_object_ref(self);
    call->pending = pending;
    call->rpc_id = rpc_id != NULL ? json_node_copy(rpc_id) : NULL;
    call->agent = g_strdup(agent_id);
    call->room = g_strdup(room);
    call->lease_id = g_strdup(clawt_view_lease_get_id(lease));
    call->endpoint = g_steal_pointer(&endpoint);
    call->tool = g_steal_pointer(&inner_tool);
    call->arguments = g_steal_pointer(&inner_arguments);
    call->klass = klass;
    call->started = g_get_monotonic_time();

    if (mode == CLAWT_POLICY_ALLOW) {
        view_call_dispatch(call);
    } else {
        g_autofree gchar *what = g_strdup_printf(
            "Remote view: %s wants to run %s.%s on your machine",
            agent_id, call->endpoint, call->tool);
        g_autofree gchar *summary = clawt_policy_describe_call(
            what, call->arguments);

        clawt_daemon_policy_request(self, agent_id, policy_tool,
                                    klass == CLAWT_VIEW_CLASS_DRIVE
                                        ? CLAWT_ACTION_DESKTOP_INPUT
                                        : CLAWT_ACTION_READ,
                                    mode, rule, summary, on_policy_reply, call);
    }
    return NULL;
}

/* ── Client verbs ────────────────────────────────────────────────── */

/*
 * The agent a lease is for.  Named outright, or the one agent in the
 * room; the operator's own conversation with an agent is the direct
 * room between "user" and that agent, made here when only the agent is
 * named so a client need not know how direct rooms are spelled.
 */
static gboolean
resolve_offer(ClawtDaemon *self, JsonObject *payload, gchar **room_out,
              gchar **agent_out, GError **error)
{
    const gchar *room_id = clawt_ipc_payload_string(payload, "room");
    const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
    ClawtRoom *room;

    if (room_id == NULL && agent_id == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "name the room or the agent to turn remote "
                            "view on for");
        return FALSE;
    }

    if (room_id == NULL) {
        *room_out = clawt_room_manager_direct_id("user", agent_id);
        *agent_out = g_strdup(agent_id);
    } else {
        room = self->rooms != NULL
                   ? clawt_room_manager_get(self->rooms, room_id) : NULL;
        if (room == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                        "there is no room \"%s\"", room_id);
            return FALSE;
        }

        if (agent_id != NULL) {
            if (!clawt_room_has_member(room, agent_id)) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "%s is not in that room", agent_id);
                return FALSE;
            }
            *agent_out = g_strdup(agent_id);
        } else {
            GPtrArray *members = clawt_room_get_members(room);
            const gchar *only = NULL;
            guint n = 0;
            guint i;

            /*
             * One agent, or the client must say which: remote view is
             * offered to an agent by name, never to a room's worth.
             */
            for (i = 0; members != NULL && i < members->len; i++) {
                const gchar *member = g_ptr_array_index(members, i);

                if (self->agents != NULL &&
                    clawt_agent_manager_get(self->agents, member) != NULL) {
                    only = member;
                    n++;
                }
            }
            if (n != 1) {
                g_set_error_literal(error, CLAWT_ERROR,
                                    CLAWT_ERROR_INVALID_ARGUMENT,
                                    "that room has more than one agent; name "
                                    "the one to show your screen to");
                return FALSE;
            }
            *agent_out = g_strdup(only);
        }
        *room_out = g_strdup(room_id);
    }

    if (self->agents == NULL ||
        clawt_agent_manager_get(self->agents, *agent_out) == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no agent \"%s\"", *agent_out);
        g_clear_pointer(room_out, g_free);
        g_clear_pointer(agent_out, g_free);
        return FALSE;
    }
    return TRUE;
}

/* minutes, or seconds (scripts and tests), capped by the fleet. */
static gint64
lease_end(ClawtDaemon *self, JsonObject *payload)
{
    gint64 cap = MAX(clawt_config_get_int(self->config,
                                          "remote_view.max_lease_minutes"), 1)
                 * 60;
    gint64 seconds = 30 * 60;
    JsonNode *node;

    node = payload != NULL ? json_object_get_member(payload, "seconds") : NULL;
    if (node != NULL && json_node_get_value_type(node) == G_TYPE_INT64) {
        seconds = json_node_get_int(node);
    } else {
        node = payload != NULL ? json_object_get_member(payload, "minutes")
                               : NULL;
        if (node != NULL && json_node_get_value_type(node) == G_TYPE_INT64)
            seconds = json_node_get_int(node) * 60;
    }

    seconds = CLAMP(seconds, 1, cap);
    return g_get_real_time() + seconds * G_USEC_PER_SEC;
}

static JsonNode *
lease_reply(JsonNode *request, ClawtViewLease *lease)
{
    return clawt_ipc_response_new(request, clawt_view_lease_to_json(lease, FALSE));
}

static JsonNode *
handle_offer(ClawtDaemon *self, JsonNode *request, JsonObject *payload)
{
    g_autofree gchar *room = NULL;
    g_autofree gchar *agent = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *endpoints_node;
    JsonArray *endpoints;
    gboolean drive;
    ClawtViewLease *lease;
    guint i;

    if (!clawt_config_get_boolean(self->config, "remote_view.enabled"))
        return clawt_ipc_error_new(request, CLAWT_ERROR_PERMISSION_DENIED,
                                   "remote view is switched off for this "
                                   "fleet (remote_view.enabled)");

    if (!resolve_offer(self, payload, &room, &agent, &error))
        return clawt_ipc_error_new(request, error->code, error->message);

    if (!agent_may_use(self, agent))
        return clawt_ipc_error_new(request, CLAWT_ERROR_PERMISSION_DENIED,
                                   "that agent is not given the remote-view "
                                   "tools (tools.remote_view is off)");

    endpoints_node = json_object_get_member(payload, "endpoints");
    if (endpoints_node == NULL || !JSON_NODE_HOLDS_ARRAY(endpoints_node))
        return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                   "endpoints must be an array");
    endpoints = json_node_get_array(endpoints_node);

    /* Endpoints are a closed set: a name the daemon does not know is
     * refused rather than routed to, whatever tools it claims. */
    for (i = 0; i < json_array_get_length(endpoints); i++) {
        JsonNode *node = json_array_get_element(endpoints, i);
        JsonObject *object = JSON_NODE_HOLDS_OBJECT(node)
                                 ? json_node_get_object(node) : NULL;
        const gchar *name = object != NULL
            ? json_object_get_string_member_with_default(object, "name", NULL)
            : NULL;

        if (!clawt_view_endpoint_is_known(name))
            return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                                       "an endpoint is screen, gowl or cmacs");
    }

    drive = clawt_ipc_payload_boolean(payload, "drive", FALSE);
    if (drive && !clawt_config_get_boolean(self->config,
                                           "remote_view.allow_drive"))
        return clawt_ipc_error_new(request, CLAWT_ERROR_PERMISSION_DENIED,
                                   "driving is switched off for this fleet "
                                   "(remote_view.allow_drive); turn it on "
                                   "without Drive");

    lease = clawt_view_desk_offer(self->view_desk,
                                  clawt_ipc_server_get_current_client(self->ipc_server),
                                  room, agent, endpoints, drive,
                                  lease_end(self, payload), &error);
    if (lease == NULL)
        return clawt_ipc_error_new(request, error->code, error->message);

    return lease_reply(request, lease);
}

static JsonNode *
handle_list(ClawtDaemon *self, JsonNode *request)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GPtrArray) leases = clawt_view_desk_dup_leases(self->view_desk);
    guint i;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "leases");
    json_builder_begin_array(builder);
    for (i = 0; i < leases->len; i++)
        json_builder_add_value(builder,
                               clawt_view_lease_to_json(g_ptr_array_index(leases, i),
                                                        FALSE));
    json_builder_end_array(builder);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

JsonNode *
clawt_daemon_handle_view(ClawtDaemon *self,
                         const gchar *kind,
                         JsonNode    *request,
                         JsonObject  *payload,
                         gboolean    *handled)
{
    guint64 client;

    *handled = TRUE;

    if (!g_str_has_prefix(kind, "view.")) {
        *handled = FALSE;
        return NULL;
    }

    if (self->view_desk == NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                   "remote view is not running");

    if (g_strcmp0(kind, "view.rpc") == 0)
        return handle_rpc(self, request, payload);

    /*
     * Everything else is a client's.  An agent's socket never reaches
     * here (its filter lists view.rpc alone), so an agent cannot offer
     * itself a screen; this says so again in case the filter changes.
     */
    if (clawt_ipc_server_get_current_agent(self->ipc_server) != NULL)
        return clawt_ipc_error_new(request, CLAWT_ERROR_PERMISSION_DENIED,
                                   "an agent cannot turn remote view on");

    client = clawt_ipc_server_get_current_client(self->ipc_server);

    if (g_strcmp0(kind, "view.offer") == 0)
        return handle_offer(self, request, payload);

    if (g_strcmp0(kind, "view.list") == 0)
        return handle_list(self, request);

    if (g_strcmp0(kind, "view.renew") == 0) {
        g_autoptr(GError) error = NULL;
        ClawtViewLease *lease = clawt_view_desk_renew(
            self->view_desk, client, clawt_ipc_payload_string(payload, "lease"),
            lease_end(self, payload), &error);

        if (lease == NULL)
            return clawt_ipc_error_new(request, error->code, error->message);
        return lease_reply(request, lease);
    }

    if (g_strcmp0(kind, "view.withdraw") == 0) {
        /*
         * A client ends its own lease.  `all` and `room` without a lease
         * are the operator's kill switch (`clawtilla view off`): any
         * owner connection may end any lease, a paired device only its
         * own.
         */
        gboolean owner = clawt_ipc_server_get_current_device(self->ipc_server) == NULL;
        const gchar *lease_id = clawt_ipc_payload_string(payload, "lease");
        guint ended = 0;

        if (clawt_ipc_payload_boolean(payload, "all", FALSE)) {
            if (!owner)
                return clawt_ipc_error_new(request, CLAWT_ERROR_PERMISSION_DENIED,
                                           "only the owner may turn every "
                                           "remote view off");
            ended = clawt_view_desk_withdraw_all(self->view_desk, "off");
        } else if (clawt_view_desk_withdraw(self->view_desk,
                                            owner && lease_id == NULL ? 0 : client,
                                            lease_id,
                                            clawt_ipc_payload_string(payload, "room"),
                                            "off")) {
            ended = 1;
        } else if (owner && lease_id != NULL &&
                   clawt_view_desk_withdraw(self->view_desk, 0, lease_id,
                                            NULL, "off")) {
            ended = 1;
        }

        {
            g_autoptr(JsonBuilder) builder = json_builder_new();

            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "ended");
            json_builder_add_int_value(builder, ended);
            json_builder_end_object(builder);
            return clawt_ipc_response_new(request, json_builder_get_root(builder));
        }
    }

    if (g_strcmp0(kind, "view.result") == 0) {
        JsonNode *response = payload != NULL
            ? json_object_get_member(payload, "response") : NULL;

        /*
         * A late or foreign answer is dropped by the desk and logged
         * there; the client is told only that it was received, so it
         * cannot probe which calls exist.
         */
        if (response != NULL)
            clawt_view_desk_result(self->view_desk, client,
                                   clawt_ipc_payload_string(payload, "call_id"),
                                   response);
        return empty_reply(request);
    }

    return clawt_ipc_error_new(request, CLAWT_ERROR_INVALID_ARGUMENT,
                               "unknown remote-view request");
}
