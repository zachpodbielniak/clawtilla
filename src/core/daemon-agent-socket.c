/*
 * daemon-agent-socket.c - Each agent's own IPC socket, and what it serves
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Everything an agent's CLI starts to reach the daemon --
 * clawtilla-mcp-server, the Claude Code policy hook, the connector and
 * desktop relays -- used to dial the operator's daemon.socket, and a
 * confined agent's bwrap box bound that socket read-write so they could.
 * A unix client there is the operator: the kernel's word is the only
 * authentication, and SO_PEERCRED cannot tell an agent's process from
 * the person's, because the uid is the same.  So anything in the box
 * that could exec could answer its own policy ask, rewrite its own rules
 * and confinement, add a trigger or unblock anybody's task, all recorded
 * as the operator (VENTURE #72).
 *
 * Now each agent gets a socket of its own, which the daemon makes for
 * that agent alone, and a box binds only its own.  The identity of every
 * request on it is the socket it arrived on, never an agent named in the
 * payload, and it serves the agent verbs in the one table below and
 * refuses every other verb by name.
 */

#include "clawtilla.h"
#include "core/clawt-daemon-private.h"

#include <string.h>

#include <glib/gstdio.h>

/*
 * How a verb's payload says which agent it is about, and so what the
 * filter has to make true of it before the handler sees it.
 */
typedef enum {
    /* Names no agent (the handshake). */
    AGENT_VERB_BARE,

    /*
     * `agent` is the caller: filled in from the connection when absent,
     * and refused when it names anybody else.
     */
    AGENT_VERB_SELF,

    /*
     * As AGENT_VERB_SELF, and `name` must be a connector the calling
     * agent holds: the relay asks about its own connectors and nobody
     * else's.
     */
    AGENT_VERB_CONNECTOR
} AgentVerbScope;

/*
 * Whether a verb changes anything.  Said in the table itself, so the next
 * reader sees why each row is there: an act is one the agent's own
 * clients need to do their job, a read only reports fleet state.
 */
typedef enum {
    AGENT_VERB_READ,
    AGENT_VERB_ACT
} AgentVerbEffect;

typedef struct {
    const gchar     *kind;
    AgentVerbEffect  effect;
    AgentVerbScope   scope;
    const gchar     *why;     /* who sends it, or why it is safe to read */
} AgentVerb;

/*
 * The agent verbs -- the ONE table.  The filter, the refusal's list and
 * the tests all read it, so changing what an agent may send is a
 * one-line edit here, and a verb added to the daemon later is refused on
 * an agent socket until somebody adds a row for it.  No patterns: every
 * verb is spelled out.
 *
 * The rule (Zach's decision ba0011f1, 2026-11-28): an agent may read
 * fleet state, may not change it, and may not read secrets.
 *
 * - The act rows are exactly what an agent's own CLI and the processes it
 *   starts send today (VENTURE #72's trace): clawtilla-mcp-server, the
 *   policy hook, and the connector and desktop relays.  Each acts for the
 *   connection's agent only (AGENT_VERB_SELF / AGENT_VERB_CONNECTOR).
 * - The read rows report state and change nothing.  They answer with
 *   what the operator would get, except routine.list: on an agent
 *   socket another agent's `when` tree is left out.  The operator
 *   socket still returns it, and an agent still sees its own.  None of
 *   the other rows names an agent whose private data it would reveal:
 *   an `agent` in task.list or wait.list is a filter over fleet state,
 *   not an identity.
 * - A `room` in any row's payload must be one the agent is a member of
 *   (agent_may_name_room(), VENTURE #75): tool.rpc, policy.check,
 *   connector.result_trimmed, connector.app and decision.list all take
 *   one, and none of them may reach into somebody else's conversation.
 *   Nor may one name a derived room the daemon has not made yet, unless
 *   it would be the agent's own (derived_room_is_agents(), VENTURE #87).
 *
 * Refused although they read, because a reply can carry a secret or
 * another agent's private data (docs/security.org, "The agent socket"):
 * config.show, agent.show (every setting, env: values included),
 * connector.list, integration.list, account.list, vault.list,
 * trigger.list (a webhook's address is a bearer capability),
 * room.history, room.list (each room's last message body), event.list
 * and notice.list (every conversation, not only the agent's own),
 * mailbox.list, memory.list, memory.search, operator.get.
 * Refused although they look like reads, because they write: model.list
 * (refresh warms the cache), steps.list, orchestration.get, notice.read,
 * room.read.
 */
static const AgentVerb agent_verbs[] = {
    /* Every ClawtClient says this first; a unix one with no token. */
    { "control.hello",            AGENT_VERB_READ, AGENT_VERB_BARE,
      "every client's handshake" },

    /* ── act: what the agent's own clients send ─────────────────── */
    { "tool.rpc",                 AGENT_VERB_ACT,  AGENT_VERB_SELF,
      "clawtilla-mcp-server: the orchestration tools, token and all" },
    { "policy.check",             AGENT_VERB_ACT,  AGENT_VERB_SELF,
      "policy-hook and the relays; an ask posts a decision" },
    { "view.rpc",                 AGENT_VERB_ACT,  AGENT_VERB_SELF,
      "clawtilla-view relay: remote view's tools, for its own agent" },
    { "connector.refresh",        AGENT_VERB_ACT,  AGENT_VERB_CONNECTOR,
      "connector relay: renew its own connector's credential" },
    { "connector.unauthorized",   AGENT_VERB_ACT,  AGENT_VERB_CONNECTOR,
      "connector relay: a 401 from its own connector" },
    { "connector.tools_seen",     AGENT_VERB_ACT,  AGENT_VERB_CONNECTOR,
      "connector relay: its own connector's tool count" },
    { "connector.result_trimmed", AGENT_VERB_ACT,  AGENT_VERB_SELF,
      "connector relay: a notice in the agent's own turn" },
    { "connector.app",            AGENT_VERB_ACT,  AGENT_VERB_SELF,
      "connector relay: an app into the agent's own conversation" },
    { "computer.desktop",         AGENT_VERB_ACT,  AGENT_VERB_SELF,
      "desktop relay: the agent's own screen" },
    { "computer.control",         AGENT_VERB_ACT,  AGENT_VERB_SELF,
      "desktop relay: may the agent act on its own screen now" },
    { "rehearsal.connector",      AGENT_VERB_ACT,  AGENT_VERB_SELF,
      "a rehearsal's copy: one MCP line to its live agent's connector, "
      "through a relay the daemon runs that stubs every write" },

    /* ── read: fleet state, no secrets ──────────────────────────── */
    { "control.status",           AGENT_VERB_READ, AGENT_VERB_BARE,
      "the daemon's version and counts" },
    { "agent.list",               AGENT_VERB_READ, AGENT_VERB_BARE,
      "the roster: ids, states, teams, computers; no settings" },
    { "team.list",                AGENT_VERB_READ, AGENT_VERB_BARE,
      "teams, leads and members" },
    { "task.list",                AGENT_VERB_READ, AGENT_VERB_BARE,
      "tasks and their states" },
    { "task.show",                AGENT_VERB_READ, AGENT_VERB_BARE,
      "one task, its result and notes" },
    { "incident.list",            AGENT_VERB_READ, AGENT_VERB_BARE,
      "the incidents raised on tasks and routines" },
    { "decision.list",            AGENT_VERB_READ, AGENT_VERB_BARE,
      "the decisions it asked itself; answering is refused" },
    { "wait.list",                AGENT_VERB_READ, AGENT_VERB_BARE,
      "pending waits" },
    { "routine.list",             AGENT_VERB_READ, AGENT_VERB_BARE,
      "the roster; another agent's when tree is omitted" },
    { "routine.upcoming",         AGENT_VERB_READ, AGENT_VERB_BARE,
      "the next runs" },
    { "routine.occurrences",      AGENT_VERB_READ, AGENT_VERB_BARE,
      "runs in a window" },
    { "project.list",             AGENT_VERB_READ, AGENT_VERB_BARE,
      "projects and their budgets" },
    { "usage.summary",            AGENT_VERB_READ, AGENT_VERB_BARE,
      "spend and token counts" },
    { "skill.list",               AGENT_VERB_READ, AGENT_VERB_BARE,
      "the skill library's names and descriptions" }
};

const gchar *
clawt_daemon_agent_verb_nth(guint index)
{
    if (index >= G_N_ELEMENTS(agent_verbs))
        return NULL;

    return agent_verbs[index].kind;
}

static const AgentVerb *
find_agent_verb(const gchar *kind)
{
    guint i;

    for (i = 0; kind != NULL && i < G_N_ELEMENTS(agent_verbs); i++) {
        if (g_strcmp0(agent_verbs[i].kind, kind) == 0)
            return &agent_verbs[i];
    }

    return NULL;
}

/*
 * The verbs, comma-separated, for a refusal that says what *is* served.
 * @read_only leaves out the ones that act.
 */
static gchar *
agent_verb_list(gboolean read_only)
{
    GString *out = g_string_new(NULL);
    guint i;

    for (i = 0; i < G_N_ELEMENTS(agent_verbs); i++) {
        if (read_only && agent_verbs[i].effect != AGENT_VERB_READ)
            continue;

        if (out->len > 0)
            g_string_append(out, ", ");
        g_string_append(out, agent_verbs[i].kind);
    }

    return g_string_free(out, FALSE);
}

/*
 * Whether @agent_id holds the connector called @name.  The same answer
 * the connector handlers give for an agent's own calls, asked of the
 * config rather than of anything the request says.
 */
static gboolean
agent_holds_connector(ClawtDaemon *self, const gchar *agent_id,
                      const gchar *name)
{
    ClawtAgentConfig *agent = clawt_config_get_agent(self->config, agent_id);
    g_autoptr(GPtrArray) bindings = NULL;
    guint i;

    if (agent == NULL || name == NULL)
        return FALSE;

    bindings = clawt_integration_resolve_for_agent(self->config, agent);

    for (i = 0; bindings != NULL && i < bindings->len; i++) {
        ClawtIntegrationBinding *binding = g_ptr_array_index(bindings, i);

        if (g_strcmp0(clawt_integration_binding_get_name(binding), name) == 0 &&
            g_strcmp0(clawt_integration_binding_get_info(binding)->id,
                      "connector") == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * The room kinds whose ids the daemon derives itself (see
 * clawt-room-manager.c).  Such a room does not exist until the first
 * thing that needs it asks, so an id of one of these kinds that the
 * daemon does not have is not somebody else's channel: it is a room the
 * daemon will make later, for other agents.
 */
static const gchar *const derived_room_prefixes[] = {
    "dm:", "routine:", "trigger:", "task:", "inbox:", "skill-test:",
    "incidents:", "fed:", "fedroom:", "session:"
};

/*
 * Whether @room_id is of a kind in derived_room_prefixes[].
 */
static gboolean
room_id_is_derived(const gchar *room_id)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS(derived_room_prefixes); i++) {
        if (g_str_has_prefix(room_id, derived_room_prefixes[i]))
            return TRUE;
    }

    return FALSE;
}

/*
 * Whether the derived id @room_id, for a room the daemon does not have,
 * is one it would make for @agent_id itself.
 *
 * Routine, trigger and inbox rooms are made on first use and not again
 * at start, so a turn redelivered after a restart names a room that is
 * not there yet.  Its owner is in the configuration or the id, so that
 * is asked rather than the room being made early: a room made at start
 * keeps its members, and a routine moved to another agent before its
 * first run would still be delivering to the old one.
 *
 * - routine:<id>          the routine's `agent`
 * - trigger:<id>          the trigger's first recipient
 * - trigger:<id>:<agent>  that agent, one of the other recipients
 * - inbox:<agent>:<label> that agent
 * - skill-test:<skill>    a scratch agent testing that skill, the only
 *                         kind of agent such a room is made for
 */
static gboolean
derived_room_is_agents(
    ClawtDaemon *self,
    const gchar *agent_id,
    const gchar *room_id
){
    g_auto(GStrv) parts = g_strsplit(room_id, ":", 3);
    guint n_parts = g_strv_length(parts);

    if (n_parts < 2)
        return FALSE;

    if (g_strcmp0(parts[0], "routine") == 0) {
        ClawtRoutine *routine = clawt_config_get_routine(self->config,
                                                         parts[1]);

        return n_parts == 2 && routine != NULL &&
               g_strcmp0(clawt_routine_get_string(routine, "agent"),
                         agent_id) == 0;
    }

    if (g_strcmp0(parts[0], "trigger") == 0) {
        ClawtTrigger *trigger = clawt_config_get_trigger(self->config,
                                                         parts[1]);
        g_auto(GStrv) recipients = NULL;

        if (trigger == NULL)
            return FALSE;

        recipients = clawt_trigger_get_recipients(trigger);

        if (recipients[0] == NULL)
            return FALSE;

        if (n_parts == 2)
            return g_strcmp0(recipients[0], agent_id) == 0;

        return g_strcmp0(parts[2], agent_id) == 0 &&
               g_strcmp0(recipients[0], agent_id) != 0 &&
               g_strv_contains((const gchar *const *)recipients, agent_id);
    }

    if (g_strcmp0(parts[0], "inbox") == 0)
        return n_parts == 3 && g_strcmp0(parts[1], agent_id) == 0 &&
               *parts[2] != '\0';

    if (g_strcmp0(parts[0], "skill-test") == 0) {
        ClawtAgentConfig *agent = clawt_config_get_agent(self->config,
                                                         agent_id);
        g_auto(GStrv) skills = NULL;

        if (n_parts != 2 || agent == NULL ||
            !clawt_agent_config_is_scratch(agent))
            return FALSE;

        skills = clawt_agent_config_get_string_list(agent, "skills");

        return skills != NULL && g_strcmp0(skills[0], parts[1]) == 0;
    }

    /*
     * session:<agent>:<sid> is that agent's own named conversation.
     * The sid has no colon (clawt_generate_id's alphabet), so a third
     * part that still contains one is not a session this agent owns.
     */
    if (g_strcmp0(parts[0], "session") == 0)
        return n_parts == 3 && g_strcmp0(parts[1], agent_id) == 0 &&
               parts[2][0] != '\0' && strchr(parts[2], ':') == NULL;

    return FALSE;
}

/*
 * Whether @agent_id's turn in @room_id is the one it was having on that
 * room's task when the task was handed on.
 *
 * Its delegator can move a task while its assignee is mid-turn, and the
 * room goes with the task.  The turn is still running, and until it ends
 * its calls are judged as calls of that turn: refused for the room they
 * name, it could not even say what it had left undone.
 */
static gboolean
finishing_turn_there(
    ClawtDaemon *self,
    const gchar *agent_id,
    const gchar *room_id
){
    ClawtAgent *agent = (self->agents != NULL)
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    ClawtTask *task;
    GPtrArray *owners;
    guint i;

    if (agent == NULL || self->tasks == NULL ||
        !g_str_has_prefix(room_id, "task:") ||
        !clawt_agent_is_typing_in(agent, room_id))
        return FALSE;

    task = clawt_task_manager_get(self->tasks, room_id + strlen("task:"));
    owners = (task != NULL) ? clawt_task_get_owner_history(task) : NULL;

    for (i = 0; owners != NULL && i < owners->len; i++) {
        if (g_strcmp0(g_ptr_array_index(owners, i), agent_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Whether a request on @agent_id's socket may name the room in @payload
 * (VENTURE #75).  The one room rule, for every verb in agent_verbs[]:
 *
 * - a room the daemon has: only if @agent_id is one of its members.
 *   tool.rpc and policy.check take the room as the turn the call belongs
 *   to (read-only, consultation, federation cap, where a delegation's
 *   notices go), and the connector verbs post into it, so naming
 *   another agent's room was acting in a conversation the agent is not
 *   in -- and choosing whose read-only status applied.
 * - a room the daemon does not have, with a derived id
 *   (room_id_is_derived()): refused, unless it is an act and the room
 *   would be the agent's own (derived_room_is_agents()).  Naming
 *   another's would plant it on a task or a wait, and what follows the
 *   id would reach the room once somebody else's work made it
 *   (VENTURE #87).
 * - any other room the daemon does not have: served for an act, refused
 *   for a read.  An act may come from a turn on one of the agent's own
 *   channels, whose rooms live in libreclaw rather than here, and there
 *   is nothing of anybody else's under an id the daemon does not know
 *   (steps kept for one are capped and added to only by the agent that
 *   opened them, daemon-step.c).  A read such as
 *   decision.list room= reports a conversation, and one the daemon
 *   cannot say the agent is in is not reported.
 *
 * A room that is not a string is refused; an empty one is removed, as
 * the handlers and clawtilla-mcp-server already read "" as no room.  No
 * room at all is the handlers' business: a call that names none is held
 * to the strictest turn the agent has running
 * (clawt_mcp_tools_turn_is_read_only()).
 */
static gboolean
agent_may_name_room(ClawtDaemon      *self,
                    const gchar      *agent_id,
                    const AgentVerb  *verb,
                    JsonObject       *payload,
                    GError          **error)
{
    JsonNode *named;
    const gchar *room_id;
    ClawtRoom *room;

    if (payload == NULL || !json_object_has_member(payload, "room"))
        return TRUE;

    named = json_object_get_member(payload, "room");

    if (!JSON_NODE_HOLDS_VALUE(named) ||
        json_node_get_value_type(named) != G_TYPE_STRING) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                    "'%s' on agent '%s''s socket: room must be a room id",
                    verb->kind, agent_id);
        return FALSE;
    }

    room_id = json_node_get_string(named);

    if (room_id == NULL || *room_id == '\0') {
        json_object_remove_member(payload, "room");
        return TRUE;
    }

    room = (self->rooms != NULL)
        ? clawt_room_manager_get(self->rooms, room_id) : NULL;

    if (room != NULL) {
        if (clawt_room_has_member(room, agent_id) ||
            (verb->effect == AGENT_VERB_ACT &&
             finishing_turn_there(self, agent_id, room_id)))
            return TRUE;

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                    "'%s' on agent '%s''s socket names room '%s', and '%s' "
                    "is not a member of it: a request on this socket acts "
                    "in the agent's own conversations only",
                    verb->kind, agent_id, room_id, agent_id);
        return FALSE;
    }

    if (verb->effect == AGENT_VERB_ACT &&
        (!room_id_is_derived(room_id) ||
         derived_room_is_agents(self, agent_id, room_id)))
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                "'%s' on agent '%s''s socket names room '%s', which is not "
                "a room of this daemon's that '%s' is in",
                verb->kind, agent_id, room_id, agent_id);
    return FALSE;
}

/*
 * Whether @agent_id is one half of the direct-room id @room_id,
 * `dm:<a>:<b>` (clawt-room-manager.c sorts the pair).
 */
static gboolean
dm_room_has_half(const gchar *room_id, const gchar *agent_id)
{
    g_auto(GStrv) parts = NULL;

    if (!g_str_has_prefix(room_id, "dm:"))
        return FALSE;

    parts = g_strsplit(room_id + 3, ":", 2);

    return parts[0] != NULL && parts[1] != NULL &&
           (g_strcmp0(parts[0], agent_id) == 0 ||
            g_strcmp0(parts[1], agent_id) == 0);
}

/*
 * The act half of agent_may_name_room(), for the link socket's typing
 * frame (VENTURE #117).  The same cases in the same order, so the two
 * cannot drift into different answers for one room, plus one: an
 * unknown direct room naming the agent as one of its pair.  The router
 * makes a `dm:` room as it delivers, so libreclaw's frame can name one
 * the daemon has not made yet, and it is the agent's own conversation.
 * #87 refuses it on the agent socket because an act there stores the
 * id for later; a typing frame stores nothing past the turn.
 */
gboolean
clawt_daemon_agent_may_type_in_room(
    ClawtDaemon *self,
    const gchar *agent_id,
    const gchar *room_id
){
    ClawtAgent *agent;
    ClawtRoom *room;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (agent_id == NULL || room_id == NULL || *room_id == '\0')
        return FALSE;

    /*
     * A turn on what clawtilla itself handed it there.  It may have left
     * the room since -- its task was handed on, it was taken out of a
     * group -- and refused, the turn never began for the daemon: the agent
     * read "working" for good and nothing else was delivered to it
     * (VENTURE #1033).
     */
    agent = (self->agents != NULL)
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    if (agent != NULL && clawt_agent_awaits_turn_in(agent, room_id))
        return TRUE;

    /* A room of this daemon's: its members, and nobody else. */
    room = (self->rooms != NULL)
        ? clawt_room_manager_get(self->rooms, room_id) : NULL;

    if (room != NULL)
        return clawt_room_has_member(room, agent_id) ||
               finishing_turn_there(self, agent_id, room_id);

    /*
     * Not one of ours.  A derived id names somebody's routine, trigger,
     * inbox or skill test, and only the agent it would belong to may
     * use it; anything else is a conversation on the agent's own
     * channels, which lives in libreclaw.
     */
    if (dm_room_has_half(room_id, agent_id))
        return TRUE;

    if (room_id_is_derived(room_id))
        return derived_room_is_agents(self, agent_id, room_id);

    return TRUE;
}

/*
 * The agent filter (ClawtIpcAgentFilter): one request on @agent_id's own
 * socket, served or refused.
 *
 * Refused unless its verb is in agent_verbs[].  Served ones have their
 * payload's `agent` made the connection's -- set when it is absent,
 * refused when it names another agent -- so a handler that reads the
 * agent from the payload, as every one of these does, reads the
 * connection's.  The handlers' own checks (tool.rpc's token, the
 * per-agent gates inside the tools) still run after this.
 */
static gboolean
agent_socket_filter(ClawtIpcServer  *server,
                    const gchar     *agent_id,
                    JsonNode        *request,
                    GError         **error,
                    gpointer         user_data)
{
    ClawtDaemon *self = user_data;
    const gchar *kind = clawt_ipc_frame_get_kind(request);
    const AgentVerb *verb = find_agent_verb(kind);
    JsonObject *payload;

    /*
     * The socket in the agent's container (computer.agent_socket: read).
     * Any program there can use it, so nothing on it may act as the agent:
     * the effect in the table decides, and a verb without a row is refused
     * here as everywhere (VENTURE #1042).
     */
    if (clawt_ipc_server_filtering_read_only(server) &&
        (verb == NULL || verb->effect != AGENT_VERB_READ)) {
        g_autofree gchar *served = agent_verb_list(TRUE);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "'%s' is not served in the container: this socket reads "
                    "as agent '%s' and changes nothing (%s). What acts is "
                    "the agent's own tools",
                    kind != NULL ? kind : "(no kind)", agent_id, served);
        return FALSE;
    }

    if (verb == NULL) {
        g_autofree gchar *served = agent_verb_list(FALSE);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "'%s' is not served on this socket: it is agent '%s''s "
                    "own, and serves only the agent verbs (%s). Operator "
                    "verbs go to the operator's daemon socket, which an "
                    "agent is not given",
                    kind != NULL ? kind : "(no kind)", agent_id, served);
        return FALSE;
    }

    /*
     * The frame's own `acting_agent` (the CLI sets it from
     * CLAWTILLA_AGENT_ID) names who a save is credited to.  On this
     * socket that is the connection's agent and nobody else, for every
     * verb -- a read included -- so one naming another agent is refused
     * the way a payload's `agent` is.  The daemon credits the connection's
     * agent whatever the frame says (clawt_daemon_handle_request()).
     */
    if (JSON_NODE_HOLDS_OBJECT(request) &&
        json_object_has_member(json_node_get_object(request),
                               "acting_agent")) {
        JsonNode *named = json_object_get_member(
            json_node_get_object(request), "acting_agent");

        if (!JSON_NODE_HOLDS_VALUE(named) ||
            json_node_get_value_type(named) != G_TYPE_STRING ||
            g_strcmp0(json_node_get_string(named), agent_id) != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                        "this socket belongs to agent '%s', and a request "
                        "on it is credited to '%s' only: acting_agent "
                        "cannot name another agent", agent_id, agent_id);
            return FALSE;
        }
    }

    /*
     * A `room` is checked for every verb, a bare read's included:
     * decision.list room= names a conversation just as tool.rpc's does.
     */
    if (!agent_may_name_room(self, agent_id, verb,
                             clawt_ipc_frame_get_payload(request), error))
        return FALSE;

    if (verb->scope == AGENT_VERB_BARE)
        return TRUE;

    payload = clawt_ipc_frame_get_payload(request);

    /* No payload at all: one is made, so the agent can be put in it. */
    if (payload == NULL) {
        JsonNode *fresh = json_node_new(JSON_NODE_OBJECT);

        json_node_take_object(fresh, json_object_new());
        clawt_ipc_frame_set_payload(request, fresh);
        payload = clawt_ipc_frame_get_payload(request);
    }

    if (payload == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PROTOCOL,
                    "'%s' needs an object payload", kind);
        return FALSE;
    }

    /*
     * The identity is the connection's.  An `agent` naming somebody else
     * is refused rather than quietly overwritten, so a relay that is
     * misconfigured says so instead of acting as the wrong agent -- and
     * anything that is not a plain string is not an agent id at all.
     */
    if (json_object_has_member(payload, "agent")) {
        JsonNode *named = json_object_get_member(payload, "agent");

        if (!JSON_NODE_HOLDS_VALUE(named) ||
            json_node_get_value_type(named) != G_TYPE_STRING ||
            g_strcmp0(json_node_get_string(named), agent_id) != 0) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                        "this socket belongs to agent '%s', and a request "
                        "on it acts as '%s' only: it cannot name another "
                        "agent", agent_id, agent_id);
            return FALSE;
        }
    } else {
        json_object_set_string_member(payload, "agent", agent_id);
    }

    if (verb->scope == AGENT_VERB_CONNECTOR &&
        !agent_holds_connector(self, agent_id,
                               clawt_ipc_payload_string(payload, "name"))) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "agent '%s' holds no connector called '%s'",
                    agent_id,
                    clawt_ipc_payload_string(payload, "name") != NULL
                        ? clawt_ipc_payload_string(payload, "name") : "");
        return FALSE;
    }

    return TRUE;
}

void
clawt_daemon_agent_sockets_setup(ClawtDaemon *self)
{
    g_autofree gchar *dir = NULL;
    g_autoptr(GDir) listing = NULL;
    const gchar *name;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->ipc_server == NULL)
        return;

    clawt_ipc_server_set_agent_filter(self->ipc_server, agent_socket_filter,
                                      self, NULL);

    /*
     * Stale sockets, left by a daemon that did not shut down cleanly.
     * Every one of them is stale: this runs once the operator socket is
     * bound, which proves no other daemon is serving this directory, and
     * before any agent has started.  Only sockets are removed, so a file
     * somebody put here by hand is left alone and reported by the bind
     * that trips over it.
     */
    dir = clawt_config_agent_socket_dir(self->config);
    listing = g_dir_open(dir, 0, NULL);

    while (listing != NULL && (name = g_dir_read_name(listing)) != NULL) {
        g_autofree gchar *path = g_build_filename(dir, name, NULL);
        GStatBuf info;

        if (!g_str_has_suffix(name, ".sock") ||
            g_lstat(path, &info) != 0 || !S_ISSOCK(info.st_mode))
            continue;

        if (g_unlink(path) == 0)
            g_info("agent sockets: removed a stale socket at %s", path);
    }
}

void
clawt_daemon_agent_socket_close(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->ipc_server == NULL || agent_id == NULL)
        return;

    clawt_ipc_server_remove_agent_socket(self->ipc_server, agent_id);
    clawt_ipc_server_remove_read_socket(self->ipc_server, agent_id);

    /*
     * The client beside the read-only one, which the container's side put
     * there, and the directory: the next agent of this name gets its own.
     */
    {
        g_autofree gchar *dir =
            clawt_config_computer_socket_dir(self->config, agent_id);
        g_autofree gchar *client = g_build_filename(dir, "clawtilla", NULL);

        g_unlink(client);
        g_rmdir(dir);
    }
}
