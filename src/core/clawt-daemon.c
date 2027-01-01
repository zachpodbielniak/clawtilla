/*
 * clawt-daemon.c - The fleet, assembled
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#include "clawtilla.h"

#include <glib/gstdio.h>
#include <errno.h>
#include <sys/file.h>
#include <unistd.h>
#include <fcntl.h>
#include "core/clawt-daemon.h"
#include "core/clawt-daemon-private.h"
#include "core/daemon-matrix-verify.h"
#include "core/daemon-matrix-tools.h"
#include "usage/clawt-usage-private.h"
#include "clawt-store-writer.h"
#include "mailbox/clawt-mailbox-private.h"
#include "mcp/clawt-mcp-tools-private.h"

/* a tool's deferred work: its posts captured (VENTURE #361) */
static gpointer deferred_tool_capture_begin(gpointer user_data);
static gpointer deferred_tool_capture_end(gpointer capture, gpointer held,
                                          gpointer user_data);
static void deferred_tool_capture_finish(gpointer held, JsonNode *request,
                                         JsonNode *response, GTask *outer,
                                         gpointer user_data);

#include <string.h>

/* How often expired mailbox items and abandoned leases are cleaned up. */
#define SWEEP_INTERVAL_SECONDS 60

/*
 * How long a stopping daemon waits for the machines still going down.
 * More than podman's ten seconds, less than the 30 a unit may give.
 */
#define STOP_MACHINES_WAIT_SECONDS 20
#define STOP_RENAME_WAIT_SECONDS (20)

/* And for the qemu backend's guests, which end with the daemon. */
#define STOP_QEMUS_WAIT_SECONDS 5

/*
 * One `--bind` from the command line, already parsed.
 *
 * Parsed at the point the person typed it rather than carried as text to
 * daemon start, so `clawtillad --bind nonsense` is refused immediately
 * with the word that was wrong, instead of after the state directory and
 * every agent workspace have been written.
 */
typedef struct {
    gchar   *host;
    guint16  port;
} BindSpec;

G_DEFINE_FINAL_TYPE(ClawtDaemon, clawt_daemon, G_TYPE_OBJECT)

enum {
    SIGNAL_STARTED,
    SIGNAL_STOPPED,
    SIGNAL_RELOADED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

static gboolean deliver_for_tools(const gchar   *from_agent,
                                  const gchar   *target,
                                  const gchar   *body,
                                  const gchar   *task_id,
                                  gint           depth,
                                  ClawtPriority  priority,
                                  const gchar   *turn_room,
                                  guint          flags,
                                  gpointer       user_data,
                                  GError       **error);

/* ── Construction ────────────────────────────────────────────────── */

ClawtDaemon *
clawt_daemon_new(const gchar *config_path, GMainContext *main_context)
{
    ClawtDaemon *self = g_object_new(CLAWT_TYPE_DAEMON, NULL);

    self->config_path = (config_path != NULL)
                        ? clawt_expand_path(config_path)
                        : clawt_expand_path("~/.clawtilla/config.yaml");

    if (main_context != NULL)
        self->main_context = g_main_context_ref(main_context);

    return self;
}

void
clawt_daemon_set_libreclaw_binary(ClawtDaemon *self, const gchar *path)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    g_free(self->libreclaw_binary);
    self->libreclaw_binary = g_strdup(path);
}

ClawtConfig *
clawt_daemon_get_config(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->config;
}

ClawtAgentManager *
clawt_daemon_get_agents(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->agents;
}

ClawtRoomManager *
clawt_daemon_get_rooms(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->rooms;
}

ClawtTaskManager *
clawt_daemon_get_tasks(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->tasks;
}

ClawtMailboxRouter *
clawt_daemon_get_router(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->router;
}

ClawtEventBus *
clawt_daemon_get_event_bus(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->bus;
}

ClawtDecisionStore *
clawt_daemon_get_decisions(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    return self->decisions;
}

ClawtEventLog *
clawt_daemon_get_event_log(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->log;
}

ClawtExchange *
clawt_daemon_get_exchange(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->exchange;
}

ClawtLinkServer *
clawt_daemon_get_link_server(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->link_server;
}

ClawtIpcServer *
clawt_daemon_get_ipc_server(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->ipc_server;
}

ClawtLoopGuard *
clawt_daemon_get_loop_guard(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->guard;
}

ClawtPluginManager *
clawt_daemon_get_plugins(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->plugins;
}

ClawtMcpTools *
clawt_daemon_get_mcp_tools(ClawtDaemon *self)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    return self->mcp_tools;
}

/* ── Link plumbing ───────────────────────────────────────────────── */

/* A token's bytes, wiped before they are freed. */
static void
agent_token_free(gpointer data)
{
    gchar *token = data;

    if (token == NULL)
        return;

    explicit_bzero(token, strlen(token));
    g_free(token);
}

void
clawt_daemon_note_agent_token(ClawtDaemon *self, const gchar *agent_id,
                              const gchar *token)
{
    const gchar *known;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL || *agent_id == '\0' || token == NULL ||
        *token == '\0')
        return;

    if (self->agent_tokens == NULL)
        self->agent_tokens = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, agent_token_free);

    known = g_hash_table_lookup(self->agent_tokens, agent_id);
    if (known != NULL && g_strcmp0(known, token) == 0)
        return;

    if (known != NULL)
        g_info("link: %s's token changed on disk; the old one is refused "
               "from now on", agent_id);

    g_hash_table_replace(self->agent_tokens, g_strdup(agent_id),
                         g_strdup(token));
}

void
clawt_daemon_forget_agent_token(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->agent_tokens != NULL && agent_id != NULL)
        g_hash_table_remove(self->agent_tokens, agent_id);
}

/*
 * Checks an agent's token against the one the daemon made for it.
 *
 * The socket's permissions already keep other users out; this is what
 * stops one of your own agents claiming to be another and reading its
 * mail.
 *
 * From memory only (VENTURE #421).  This runs on the main context for
 * every link handshake and every tool.rpc -- every tool call an agent
 * makes -- and it used to open and read the token file each time.  The
 * render worker reads or mints the file (OP_TOKEN) and hands the token
 * back with its outcome, and clawt_daemon_note_agent_token() keeps it;
 * an agent's process is only started once its render has landed, so it
 * cannot present a token the daemon has not been told.  A token file
 * edited by hand is believed at the next render of that agent (a config
 * reload, or anything that re-renders it), not before.
 */
gboolean
clawt_daemon_authenticate_agent(const gchar *agent_id, const gchar *token,
                                gpointer user_data)
{
    ClawtDaemon *self = user_data;
    const gchar *expected;

    if (agent_id == NULL || token == NULL)
        return FALSE;

    if (clawt_agent_manager_get(self->agents, agent_id) == NULL)
        return FALSE;

    expected = (self->agent_tokens != NULL)
        ? g_hash_table_lookup(self->agent_tokens, agent_id) : NULL;

    if (expected == NULL)
        return FALSE;

    return clawt_secure_equals(token, expected);
}

static JsonNode *link_call_saving(ClawtDaemon *self, ClawtLink *link,
                                  JsonNode *request);

static JsonNode *
on_agent_mcp_request(ClawtLink *link, JsonNode *request, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    /*
     * The bridge link is per agent rather than per session, so a call
     * here says which turn it is of only when its payload has a `room`
     * (link_call_room()); without one the tools fold across the agent's
     * running turns.  The production route is the MCP server named in
     * .mcp.json -- ai-glib's CLI clients drop a tool list handed to them
     * -- and that one carries the room from the environment libreclaw set
     * on the CLI.
     *
     * The link answers a request later as well as now (VENTURE #248):
     * a tool that waits (clawtilla_computer_exec, clawtilla_routine_test)
     * runs on a worker and is answered when it finishes, and a tool that
     * saves the configuration is answered once the save is on disk --
     * or with the refusal, when the file had been edited by hand -- just
     * as the same call over IPC (tool.rpc) is.  Nothing here holds the
     * main context.
     */
    return link_call_saving(self, link, request);
}

/*
 * What an empty transcript index is seeded with: every message of every
 * room, already in memory -- clawt_room_manager_load() read them back
 * through clawt_room_restore().  On the daemon's context.
 */
static void
gather_transcripts(GPtrArray *room_ids, GPtrArray *messages,
                   gpointer user_data)
{
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(user_data);
    g_autoptr(GPtrArray) rooms = NULL;
    guint room_index;

    if (self == NULL || self->rooms == NULL)
        return;

    rooms = clawt_room_manager_list(self->rooms);

    for (room_index = 0; rooms != NULL && room_index < rooms->len;
         room_index++) {
        ClawtRoom *room = g_ptr_array_index(rooms, room_index);
        g_autoptr(GPtrArray) history = clawt_room_get_history(room, 0);
        guint message_index;

        for (message_index = 0;
             history != NULL && message_index < history->len;
             message_index++) {
            g_ptr_array_add(room_ids, g_strdup(clawt_room_get_id(room)));
            g_ptr_array_add(messages, clawt_message_copy(
                g_ptr_array_index(history, message_index)));
        }
    }
}

/* Any thread: the seed may be dropped on the store writer. */
static void
free_weak_daemon(gpointer data)
{
    g_weak_ref_clear(data);
    g_free(data);
}

/* ── Skill links on the store writer (VENTURE #416) ──────────────── */

typedef struct {
	gchar                  *agent_id;
	ClawtSkillProvisionJob *job;
} ProvisionWork;

static void
provision_work_free(gpointer data)
{
	ProvisionWork *work = data;

	g_free(work->agent_id);
	clawt_skill_provision_job_free(work->job);
	g_free(work);
}

/* On the writer: what clawt_skill_provision() did on the daemon's loop. */
static void
provision_work_run(gpointer data)
{
	ProvisionWork *work = data;
	g_autoptr(GPtrArray) warnings = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *unsaid = NULL;

	if (!clawt_skill_provision_run(work->job, &warnings, &error))
		g_warning("agent %s: %s", work->agent_id, error->message);

	/*
	 * Once per process and one line per agent (VENTURE #719): a line per
	 * skill per agent per start, on this thread, is what kept the writer
	 * in journald while the stop waited on it.
	 */
	unsaid = clawt_skill_provision_warnings_unsaid(work->agent_id, warnings);
	if (unsaid != NULL)
		g_warning("%s", unsaid);
}

/*
 * Takes @job.  Not for an agent whose files agent.rename is moving: the
 * job writes skill links into its old workspace, and one queued by a
 * reload during the move would make that directory again beside the
 * moved one.  The rename's own reload provisions it under the new id.
 */
static void
provision_skills_queued(ClawtDaemon *self, const gchar *agent_id,
                        ClawtSkillProvisionJob *job)
{
	ProvisionWork *work;

	if (job == NULL)
		return;

	if (self->renaming != NULL &&
	    g_hash_table_contains(self->renaming, agent_id)) {
		clawt_skill_provision_job_free(job);
		return;
	}

	work = g_new0(ProvisionWork, 1);
	work->agent_id = g_strdup(agent_id);
	work->job = job;
	clawt_store_writer_push(provision_work_run, work, provision_work_free);
}

/* Snapshot historical costs before any startup hook or mailbox can run work.
 * Priming is idempotent, so a reconnect cannot discard pending current costs. */
static void
prime_agent_usage(ClawtDaemon *self, const gchar *agent_id)
{
	g_autofree gchar *state_dir = NULL;
	g_autofree gchar *db_path = NULL;

	if (self->usage == NULL)
		return;
	state_dir = clawt_config_agent_state_dir(self->config, agent_id);
	if (state_dir == NULL)
		return;
	db_path = clawt_usage_database_path(state_dir);
	/*
	 * On the store writer, ahead of every drain this agent's replies
	 * will queue there (VENTURE #416): priming opens and reads the
	 * agent's SQLite file, and this runs on the daemon's context at
	 * every link-up and start.
	 */
	clawt_usage_prime_queued(self->usage, agent_id, db_path);
}

static void
on_link_added(ClawtLinkServer *server, const gchar *agent_id,
              gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent;
    ClawtLink *link;

    (void)server;

    agent = clawt_agent_manager_get(self->agents, agent_id);
    if (agent == NULL) {
        return;
    }

	prime_agent_usage(self, agent_id);
    link = clawt_link_server_get_link(self->link_server, agent_id);

    /*
     * A new link in place of one the daemon never saw close: whatever
     * went down the old one and was not taken is lost with it, as when
     * a link is removed (VENTURE #429) -- back to the mailbox, for the
     * drain below.
     */
    if (clawt_agent_get_link(agent) != NULL &&
        clawt_agent_get_link(agent) != link)
        clawt_daemon_untaken_link_lost(self, agent_id);

    clawt_agent_set_link(agent, link);

    if (link != NULL)
        clawt_link_set_mcp_handler(link, on_agent_mcp_request, self, NULL);

    /*
     * What its other channels have running or waiting is what this link
     * says, and nothing the one before it did: that one may have gone
     * without a word, and what it told of may have ended since.  Said
     * before the drain below, which would otherwise drop a session that
     * is due under a turn nobody had mentioned yet (VENTURE #1125).
     */
    clawt_agent_forget_channel_turns(agent);
    if (link != NULL)
        clawt_link_tell_hello_turns(link);

    /* Whether its human-facing deliveries say a reply may be a reaction. */
    clawt_daemon_reactions_refresh_link(self, agent_id);

    /* Its TOOLS.org, now that its hello said whether it has Matrix tools. */
    clawt_daemon_matrix_tools_link_added(self, agent_id);

    clawt_event_bus_emit(self->bus, "agent.connected", agent_id);

    /*
     * The backlog goes out the moment the agent connects.  Being able to
     * message an agent that is not running is the whole point of the
     * mailbox, and it is only true if starting one delivers what it
     * missed.
     */
    clawt_mailbox_router_drain(self->router, agent_id);

    /*
     * Hello has already advertised session_drop. A session archived
     * while this agent was away can be dropped now, not only at the
     * next archive.
     */
    clawt_daemon_sessions_link_up(self, agent_id);
}

/*
 * Two live processes are serving one agent id, and the link server has
 * stopped letting them take it from each other.
 *
 * Published rather than turned into agent state, because the agent is
 * not broken: on the link that survived the fence it answers normally,
 * and marking it ERROR would stop the daemon routing to an agent that
 * is working.  What is wrong is outside the agent -- a second process
 * against the same config.yaml, which only a person can go and end.
 *
 * It has to arrive on its own, because nothing else about this looks
 * wrong.  `agent list` reads running, the link reads up, and mailbox
 * items read delivered; the whole defect is that a fleet in this state
 * reports itself healthy while an agent's messages go to whichever
 * process last won the link.
 */
static void
on_link_contested(ClawtLinkServer *server, const gchar *agent_id,
                  gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtEvent) event = NULL;

    (void)server;

    event = clawt_event_new("agent.contested", agent_id);
    clawt_event_set_detail_int(
        event, "evictions",
        clawt_link_server_count_evictions(self->link_server, agent_id));

    clawt_event_bus_publish(self->bus, event);
}

/*
 * The agent moved to a fallback backend, or came back to its own.
 *
 * Recorded on the agent so status shows it for as long as it holds, and
 * published as `agent.failover` -- a notice while the agent is away,
 * because it arrives on its own and changes what the agent costs and how
 * well it answers, and routine when it comes back.  The sentence is
 * built here, once, by the library, so the alert, the log and both
 * clients say the same thing.
 */
/*
 * What became of a delivery the router asked an agent to steer.
 * Applied in daemon-turn.c, where the turn state lives.
 */
static void
on_link_steered(ClawtLinkServer *server, const gchar *agent_id,
                const gchar *room_id, const gchar *item_id,
                const gchar *outcome, const gchar *reason, gboolean asked,
                gpointer user_data)
{
    ClawtDaemon *self = user_data;

    (void)server;

    clawt_daemon_calls_steered(
        self, agent_id, room_id, item_id,
        clawt_daemon_turn_settle_steer(self, agent_id, room_id, item_id,
                                       outcome, reason, asked) ==
            CLAWT_STEER_SETTLE_JOINED);
}

/* A piece of a reply that is still being written: only a call asks. */
static void
on_link_delta(ClawtLinkServer *server, const gchar *agent_id,
              const gchar *room_id, const gchar *message_id,
              const gchar *kind, gint block, const gchar *text,
              gpointer user_data)
{
    (void)server;

    clawt_daemon_calls_delta(user_data, agent_id, room_id, message_id, kind,
                             block, text);
}

/* clawtilla_react / clawtilla_unreact: the agent's reaction (0.83.0). */
static gboolean
react_for_tools(const gchar  *agent_id,
                const gchar  *room_id,
                const gchar  *message_id,
                const gchar  *emoji,
                gboolean      add,
                gpointer      user_data,
                GError      **error)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);

    return clawt_daemon_react(self, room_id, message_id, agent_id,
                              agent != NULL ? clawt_agent_get_name(agent)
                                            : NULL,
                              emoji, add, NULL, error);
}

/*
 * A turn began or ended on a channel the daemon does not carry.
 *
 * One another agent of this fleet started there is not noted as a
 * person's: the hops between two of our own on Matrix are not counted by
 * anybody, and calling each of them a person's first word would let the
 * pair use Matrix to leave the hop limit behind.  Its calls are judged as
 * before, by the other turns the agent has.  It is a turn all the same,
 * and the agent's session is not dropped under it (VENTURE #1125).
 *
 * The last one to end drains the mailbox, as the end of a turn of the
 * daemon's own does: what waited for the session to be free has nothing
 * else to hand it over, and sat there until an unrelated delivery came.
 */
static void
on_link_channel_turn(ClawtLinkServer *server, const gchar *agent_id,
                     const gchar *turn_id, const gchar *room_id,
                     const gchar *sender, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);

    (void)server;

    if (agent == NULL)
        return;

    if (room_id != NULL &&
        clawt_config_is_fleet_matrix_user(self->config, sender)) {
        clawt_agent_note_channel_busy(agent, turn_id);
        return;
    }

    clawt_agent_note_channel_turn(agent, turn_id, room_id);

    if (room_id == NULL && !clawt_agent_is_channel_busy(agent) &&
        self->router != NULL)
        clawt_mailbox_router_drain(self->router, agent_id);
}

/*
 * A message on such a channel is in the agent and has no turn yet.  Its
 * end comes as the end of a turn, above, whether it had one or not.
 */
static void
on_link_channel_waiting(ClawtLinkServer *server, const gchar *agent_id,
                        const gchar *turn_id, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);

    (void)server;

    if (agent != NULL)
        clawt_agent_note_channel_busy(agent, turn_id);
}

/*
 * An agent's own reaction from its libreclaw (chat.reaction): a plugin or
 * a podomation rule reacting through lc_channel_react().  The same door
 * as clawtilla_react (Since 0.83.0).
 */
static void
on_link_reaction(ClawtLinkServer *server, const gchar *agent_id,
                 const gchar *room_id, const gchar *message_id,
                 const gchar *key, gboolean added, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent;
    g_autoptr(GError) error = NULL;

    (void)server;

    agent = clawt_agent_manager_get(self->agents, agent_id);
    if (agent == NULL)
        return;
    if (!clawt_daemon_react(self, room_id, message_id, agent_id,
                            clawt_agent_get_name(agent), key, added, NULL,
                            &error))
        g_debug("reaction: %s's chat.reaction refused: %s", agent_id,
                error->message);
}

static void
on_link_failover(ClawtLinkServer *server, const gchar *agent_id,
                 JsonObject *payload, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtEvent) event = NULL;
    g_autofree gchar *line = NULL;
    ClawtAgent *agent;
    JsonObject *backend;
    const gchar *name = NULL;

    (void)server;

    agent = clawt_agent_manager_get(self->agents, agent_id);
    if (agent == NULL || payload == NULL)
        return;

    if (clawt_agent_get_config(agent) != NULL)
        name = clawt_agent_config_get_string(clawt_agent_get_config(agent),
                                             "name");

    clawt_agent_set_failover(agent, payload);
    clawt_daemon_held_changed(self, agent);
    line = clawt_failover_describe(name != NULL ? name : agent_id, payload);

    g_message("agent %s: %s", agent_id, line);

    event = clawt_event_new("agent.failover", agent_id);
    clawt_event_set_detail(event, "state",
        json_object_get_string_member_with_default(payload, "state", ""));
    clawt_event_set_detail(event, "reason",
        json_object_get_string_member_with_default(payload, "reason", ""));

    backend = json_object_has_member(payload, "active")
        ? json_object_get_object_member(payload, "active") : NULL;
    if (backend != NULL) {
        clawt_event_set_detail(event, "provider",
            json_object_get_string_member_with_default(backend, "provider",
                                                       NULL));
        clawt_event_set_detail(event, "model",
            json_object_get_string_member_with_default(backend, "model",
                                                       NULL));
    }

    backend = json_object_has_member(payload, "primary")
        ? json_object_get_object_member(payload, "primary") : NULL;
    if (backend != NULL) {
        clawt_event_set_detail(event, "primary_provider",
            json_object_get_string_member_with_default(backend, "provider",
                                                       NULL));
        clawt_event_set_detail(event, "primary_model",
            json_object_get_string_member_with_default(backend, "model",
                                                       NULL));
    }

    clawt_event_set_detail_int(event, "reset_at",
        json_object_get_int_member_with_default(payload, "reset_at", 0));
    clawt_event_set_detail_int(event, "retry_at",
        json_object_get_int_member_with_default(payload, "retry_at", 0));
    clawt_event_set_detail(event, "context_lost",
        json_object_get_boolean_member_with_default(payload, "context_lost",
                                                    FALSE)
            ? "true" : "false");
    clawt_event_set_detail(event, "message", line);

    clawt_event_bus_publish(self->bus, event);
    clawt_event_bus_emit(self->bus, "agent.changed", agent_id);
}

static void
on_link_removed(ClawtLinkServer *server, const gchar *agent_id,
                gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent;

    (void)server;

    agent = clawt_agent_manager_get(self->agents, agent_id);

    if (agent != NULL)
        clawt_agent_set_link(agent, NULL);

    /*
     * What it was handed and never took goes back to its mailbox: the
     * frame reached the socket, so it was acknowledged, and the link
     * went before libreclaw read it (VENTURE #429).  The next link's
     * drain hands it over again.
     */
    clawt_daemon_untaken_link_lost(self, agent_id);

    /*
     * Which backend a process is on dies with the process.  An agent
     * that only lost its link repeats the state after it reconnects; a
     * restarted one starts on its primary and says so by saying nothing.
     */
    if (agent != NULL) {
        clawt_agent_set_failover(agent, NULL);
        clawt_agent_forget_channel_turns(agent);
        clawt_daemon_held_changed(self, agent);
    }

    /*
     * A session.reset whose drop already went out has nobody left to
     * answer it. Fail that wait here, or the operator's client hangs.
     */
    clawt_daemon_sessions_link_closed(self, agent_id);

    /* Its Matrix verification cards close with it (VENTURE #476). */
    clawt_daemon_matrix_verify_link_lost(self, agent_id);

    /* And its Matrix tool calls are answered as failed (VENTURE #735). */
    clawt_daemon_matrix_tools_link_lost(self, agent_id);

    /* A caller would be talking to nobody. */
    clawt_daemon_calls_agent_gone(self, agent_id);
    clawt_event_bus_emit(self->bus, "agent.disconnected", agent_id);
}

/* ── The state directory as a repository ─────────────────────────── */

/*
 * The patterns clawtilla insists on, between markers.
 *
 * A marked block rather than a whole file, because this is written on
 * every start and people edit .gitignore. Everything outside the
 * markers is left exactly as it was found; everything inside is ours to
 * keep current. It is the same shape shell installers use on rc files,
 * and for the same reason.
 */
#define GIT_BLOCK_BEGIN "# >>> clawtilla >>>"
#define GIT_BLOCK_END   "# <<< clawtilla <<<"

static const gchar GIT_BLOCK_HEAD[] =
    GIT_BLOCK_BEGIN "\n"
    "# Everything below is a secret, a database, or a socket. None of it\n"
    "# belongs in history. Edit outside these markers; clawtilla rewrites\n"
    "# what is between them on every start.\n"
    "\n"
    "# Credentials, logins, keys and cookies, and copies of them.\n";

/* Between the two: clawt_backup_git_patterns(), one to a line. */
static const gchar GIT_BLOCK_TAIL[] =
    "\n"
    "*.db\n"
    "*.db-wal\n"
    "*.db-shm\n"
    "agents/*/sessions/\n"
    "stores/\n"
    "agents/*.discarded/\n"
    "sessions.reset-*/\n"
    "spent/\n"
    "renames/\n"
    "\n"
    "*.sock\n"
    "daemon.lock\n"
    "/.gitignore.bak\n"
    "events/\n"
    "task-sources.tsv\n"
    "exchange/\n"
    GIT_BLOCK_END "\n";

/*
 * The block as it is written.
 *
 * The middle is the table a backup leaves out by, because a second list
 * lacked every confined agent's live login, the broker's keys and the
 * browsers' cookies: `git add` staged them all (#1031).  A path is
 * anchored, so a workspace may have a `browsers/` of its own.
 */
static gchar *
git_block(void)
{
    g_auto(GStrv) paths = clawt_backup_git_patterns();
    GString *block = g_string_new(GIT_BLOCK_HEAD);
    guint i;

    for (i = 0; paths[i] != NULL; i++)
        g_string_append_printf(block, "%s%s\n",
                               g_str_has_prefix(paths[i], "**/") ? "" : "/",
                               paths[i]);

    g_string_append(block, GIT_BLOCK_TAIL);
    return g_string_free(block, FALSE);
}

/*
 * Replaces clawtilla's block in an existing .gitignore, or appends it.
 *
 * Returns: (transfer full): the file's new contents
 */
static gchar *
merge_gitignore(const gchar *existing)
{
    g_autofree gchar *block = git_block();
    const gchar *begin;
    const gchar *end;

    if (existing == NULL || existing[0] == '\0')
        return g_steal_pointer(&block);

    /*
     * The last beginning before the first end after one.  A beginning
     * whose end somebody deleted would otherwise reach to the end of the
     * next block, and take every line of theirs in between with it.
     */
    begin = strstr(existing, GIT_BLOCK_BEGIN);
    end = (begin != NULL) ? strstr(begin, GIT_BLOCK_END) : NULL;
    if (end != NULL)
        begin = g_strrstr_len(begin, end - begin, GIT_BLOCK_BEGIN);

    if (begin == NULL || end == NULL) {
        /* Theirs, then ours, with a blank line between. */
        return g_strconcat(existing,
                           g_str_has_suffix(existing, "\n") ? "" : "\n",
                           "\n", block, NULL);
    }

    {
        g_autofree gchar *before = g_strndup(existing,
                                             (gsize)(begin - existing));
        const gchar *after = end + strlen(GIT_BLOCK_END);

        /* Skip the newline that closed the old block. */
        if (after[0] == '\n')
            after++;

        return g_strconcat(before, block, after, NULL);
    }
}

/* ── Credentials git already has ─────────────────────────────────── */

/* How many tracked files the warning names. */
#define TRACKED_NAMED (5)

/* Whether @dir is in a git repository, without running git. */
static gboolean
inside_a_repository(const gchar *dir)
{
    g_autofree gchar *at = g_strdup(dir);

    for (;;) {
        g_autofree gchar *git = g_build_filename(at, ".git", NULL);
        gchar *parent;

        if (g_file_test(git, G_FILE_TEST_EXISTS))
            return TRUE;

        parent = g_path_get_dirname(at);
        if (g_strcmp0(parent, at) == 0) {
            g_free(parent);
            return FALSE;
        }
        g_free(at);
        at = parent;
    }
}

/*
 * An ignore rule does nothing for a file git already tracks, so a state
 * directory committed before the rule was written keeps committing the
 * login it holds, under an ignore file that says it does not (#1031).
 * Said, and nothing more: the index and the history are the operator's.
 */
gchar *
clawt_daemon_state_git_tracked(const gchar *state_dir)
{
    g_auto(GStrv) paths = clawt_backup_git_patterns();
    g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GSubprocess) git = NULL;
    g_autoptr(GString) named = NULL;
    g_autofree gchar *listed = NULL;
    g_auto(GStrv) files = NULL;
    guint n;
    guint i;

    if (!inside_a_repository(state_dir))
        return NULL;

    g_ptr_array_add(argv, g_strdup("git"));
    g_ptr_array_add(argv, g_strdup("-c"));
    g_ptr_array_add(argv, g_strdup("core.fsmonitor=false"));
    g_ptr_array_add(argv, g_strdup("-C"));
    g_ptr_array_add(argv, g_strdup(state_dir));
    g_ptr_array_add(argv, g_strdup("ls-files"));
    g_ptr_array_add(argv, g_strdup("--"));

    /* A `*` in git's glob magic stops at a slash, as it does here. */
    for (i = 0; paths[i] != NULL; i++) {
        g_ptr_array_add(argv, g_strconcat(":(glob)", paths[i], NULL));
        g_ptr_array_add(argv, g_strconcat(":(glob)", paths[i], "/**", NULL));
    }
    g_ptr_array_add(argv, NULL);

    git = g_subprocess_newv((const gchar *const *)argv->pdata,
                            G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                            G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);

    if (git == NULL ||
        !g_subprocess_communicate_utf8(git, NULL, NULL, &listed, NULL, NULL) ||
        !g_subprocess_get_successful(git) || listed == NULL)
        return NULL;

    files = g_strsplit(g_strchomp(listed), "\n", -1);
    n = g_strv_length(files);

    if (n == 0 || files[0][0] == '\0')
        return NULL;

    named = g_string_new(NULL);
    for (i = 0; i < n && i < TRACKED_NAMED; i++)
        g_string_append_printf(named, "%s%s", i > 0 ? ", " : "", files[i]);
    if (n > TRACKED_NAMED)
        g_string_append_printf(named, " and %u more", n - TRACKED_NAMED);

    return g_strdup_printf(
        "%u file(s) in %s that hold credentials are tracked by git, and an "
        "ignore file does not reach a tracked file: %s. `git rm --cached` "
        "stops the next commit; what was committed is still in the history, "
        "so change those credentials if it was ever shared. clawtilla "
        "changes neither", n, state_dir, named->str);
}

/* Checks still on their threads (clawt_daemon_state_git_wait_checked()). */
static GMutex tracked_lock;
static GCond  tracked_cond;
static guint  tracked_running = 0;

static void
state_git_tracked_done(void)
{
    g_mutex_lock(&tracked_lock);
    tracked_running--;
    g_cond_broadcast(&tracked_cond);
    g_mutex_unlock(&tracked_lock);
}

/*
 * A thread and not a GTask: nobody wants its answer, and a task's comes
 * back to the daemon's context, which a stopped daemon no longer runs.
 */
static gpointer
state_git_tracked_thread(gpointer data)
{
    g_autofree gchar *state_dir = data;
    g_autofree gchar *said = clawt_daemon_state_git_tracked(state_dir);

    if (said != NULL)
        g_warning("state: %s", said);

    g_clear_pointer(&said, g_free);
    g_clear_pointer(&state_dir, g_free);
    state_git_tracked_done();

    return NULL;
}

/* Test only.  See clawt-daemon-private.h. */
gboolean
clawt_daemon_state_git_wait_checked(gint64 timeout_usec)
{
    gint64 deadline = g_get_monotonic_time() + timeout_usec;
    gboolean done;

    g_mutex_lock(&tracked_lock);

    while (tracked_running > 0 &&
           g_cond_wait_until(&tracked_cond, &tracked_lock, deadline))
        ;

    done = tracked_running == 0;
    g_mutex_unlock(&tracked_lock);

    return done;
}

/* Asks on a worker: a start does not wait for git to read an index. */
static void
state_git_tracked_start(const gchar *state_dir)
{
    g_autoptr(GError) error = NULL;
    GThread *thread;
    gchar *dir;

    if (!inside_a_repository(state_dir))
        return;

    dir = g_strdup(state_dir);

    g_mutex_lock(&tracked_lock);
    tracked_running++;
    g_mutex_unlock(&tracked_lock);

    thread = g_thread_try_new("clawt-git-tracked", state_git_tracked_thread,
                              dir, &error);

    if (thread != NULL) {
        g_thread_unref(thread);
        return;
    }

    /* The next start asks again. */
    state_git_tracked_done();
    g_warning("state: git was not asked whether it tracks credentials: %s",
              error->message);
    g_free(dir);
}

/*
 * Makes the state directory a git repository, and keeps its ignore file
 * current.
 *
 * The ignore file is the point. The state directory holds credentials,
 * link tokens, the agents' mailboxes and memory databases right beside
 * the workspaces somebody actually wants to version -- a state
 * directory in git without it is an accident waiting to be pushed. So
 * the ignore file is written even when the repository is not created,
 * which also protects the case below.
 *
 * Not initialised when the directory is already inside somebody else's
 * repository: a nested repository there is a surprise, and their outer
 * repository is the one that needs the ignore rules anyway.
 */
/*
 * Publishes a download's progress.
 *
 * The subject is the image's name so a client can match a row to a bar
 * without keeping its own bookkeeping, the same way a message event
 * carries its room.
 */
static void
on_image_progress(ClawtVmImageStore *store,
                  const gchar       *name,
                  gint64             done,
                  gint64             total,
                  gpointer           user_data)
{
    ClawtDaemon *self = user_data;
    ClawtEvent *event = clawt_event_new("image.progress", name);

    (void)store;

    clawt_event_set_detail_int(event, "done", done);
    clawt_event_set_detail_int(event, "total", total);
    clawt_event_bus_publish(self->bus, event);
    clawt_event_free(event);
}

static void
on_image_finished(ClawtVmImageStore *store,
                  const gchar       *name,
                  const gchar       *path,
                  const gchar       *error_message,
                  gpointer           user_data)
{
    ClawtDaemon *self = user_data;
    ClawtEvent *event = clawt_event_new("image.finished", name);

    (void)store;

    if (path != NULL)
        clawt_event_set_detail(event, "path", path);

    if (error_message != NULL)
        clawt_event_set_detail(event, "error", error_message);

    clawt_event_bus_publish(self->bus, event);
    clawt_event_free(event);

    if (error_message != NULL)
        g_warning("image %s: %s", name, error_message);
    else
        g_message("image %s is ready", name);
}

/*
 * One daemon per state directory, enforced by the kernel.
 *
 * Two daemons sharing a state directory is not a degraded mode, it is
 * data loss: each keeps its own room manager and save_room() rewrites
 * the *whole* transcript from memory on every message, so the last one
 * to write wins and the other's messages are gone.  It has happened on
 * a real fleet -- four messages of a conversation with the chief of
 * staff, routed correctly, delivered, and then deleted by the other
 * daemon's next flush.
 *
 * The socket was already guarded, by a connect probe, and a probe is the
 * wrong instrument: it answers "did anything reply just now", which a
 * busy daemon fails.  One that has been wrong once unlinks a live socket
 * and leaves the running daemon's clients talking to a path that no
 * longer exists -- exactly what clear_stale_socket()'s own comment says
 * must not happen, and exactly what did happen.
 *
 * A lock cannot be wrong that way: the kernel holds it, it is released
 * when the last descriptor closes, and that includes a daemon killed
 * with SIGKILL, so there is no stale lock to reason about.  The state
 * directory is the thing that must not be shared, so it is what carries
 * the lock -- not the socket, which is only one of the things two
 * daemons would fight over.
 *
 * The pid is written in so the refusal can name who holds it. It is a
 * courtesy for the person reading the error, never a check: the lock is
 * what excludes, and the file's contents are not consulted.
 */
static gboolean
acquire_state_lock(const gchar *state_dir, gint *out_fd, GError **error)
{
    g_autofree gchar *path = g_build_filename(state_dir, "daemon.lock", NULL);
    g_autofree gchar *held_by = NULL;
    g_autofree gchar *pid_text = NULL;
    gint fd;

    fd = g_open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);

    if (fd < 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "could not open the state lock %s: %s",
                    path, g_strerror(errno));
        return FALSE;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        gint saved = errno;

        if (g_file_get_contents(path, &held_by, NULL, NULL) &&
            held_by != NULL && held_by[0] != '\0')
            g_strstrip(held_by);

        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_ALREADY_EXISTS,
                    "another clawtilla daemon is using the state directory "
                    "%s%s%s%s. Two daemons sharing one state directory "
                    "overwrite each other's transcripts, so this one will "
                    "not start; use a different daemon.state_dir, or stop "
                    "the other one (%s)",
                    state_dir,
                    (held_by != NULL && held_by[0] != '\0') ? " (held by pid " : "",
                    (held_by != NULL && held_by[0] != '\0') ? held_by : "",
                    (held_by != NULL && held_by[0] != '\0') ? ")" : "",
                    g_strerror(saved));
        close(fd);
        return FALSE;
    }

    /*
     * Truncated and rewritten only after the lock is ours, so a refused
     * daemon never overwrites the pid of the one that holds it.
     */
    if (ftruncate(fd, 0) == 0) {
        pid_text = g_strdup_printf("%d\n", (gint)getpid());
        if (write(fd, pid_text, strlen(pid_text)) < 0)
            g_debug("state lock: could not record the pid: %s",
                    g_strerror(errno));
    }

    *out_fd = fd;
    return TRUE;
}

/*
 * The file @path is, when it is a link: the end of the chain, there yet or
 * not.  Renaming a new file over the link would leave the operator's own,
 * in their dotfiles say, as it was, and the state directory's with a copy
 * nobody edits.
 */
static gchar *
end_of_link(const gchar *path)
{
    gchar *at = g_strdup(path);
    guint hops;

    for (hops = 0; hops < 40; hops++) {
        g_autofree gchar *target = g_file_read_link(at, NULL);
        g_autofree gchar *parent = NULL;
        gchar *next;

        if (target == NULL)
            return at;
        parent = g_path_get_dirname(at);
        next = g_path_is_absolute(target)
            ? g_strdup(target) : g_build_filename(parent, target, NULL);
        g_free(at);
        at = next;
    }

    return at;
}

gboolean
clawt_daemon_prepare_state_git(const gchar *state_dir, gboolean init_repo,
                               gboolean *created, gchar **ignore_path,
                               GError **error)
{
    g_autofree gchar *path = g_build_filename(state_dir, ".gitignore", NULL);
    g_autofree gchar *git_dir = g_build_filename(state_dir, ".git", NULL);
    g_autofree gchar *existing = NULL;
    g_autofree gchar *merged = NULL;
    g_autoptr(GError) read_error = NULL;
    gboolean is_repo = g_file_test(git_dir, G_FILE_TEST_IS_DIR);

    if (created != NULL)
        *created = FALSE;

    /* One that is there and cannot be read is not one to write over. */
    if (!g_file_get_contents(path, &existing, NULL, &read_error) &&
        !g_error_matches(read_error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
        g_propagate_error(error, g_steal_pointer(&read_error));
        return FALSE;
    }
    merged = merge_gitignore(existing);

    /*
     * Only written when it differs, so an editor with the file open
     * does not see it change on every daemon start.
     */
    if (g_strcmp0(existing, merged) != 0) {
        g_autofree gchar *file = end_of_link(path);
        gboolean linked = g_strcmp0(file, path) != 0;
        GStatBuf st;

        /*
         * Somebody else's file keeps its mode.  No .bak: only the block
         * between the markers changes, and one lay in the repository as a
         * file git does not know.
         */
        if (!clawt_write_file_atomic(file, merged, -1,
                                     linked && g_stat(file, &st) == 0
                                         ? (gint)(st.st_mode & 07777) : 0600,
                                     FALSE, error))
            return FALSE;
    }

    if (ignore_path != NULL)
        *ignore_path = g_steal_pointer(&path);

    /*
     * The ignore file is written above whatever @init_repo says: a
     * state directory somebody has put in git by hand needs those rules
     * more than one clawtilla made itself, not less.
     */
    if (!init_repo || is_repo)
        return TRUE;

    {
        g_autoptr(GSubprocess) git = NULL;
        g_autoptr(GError) local = NULL;
        g_autofree gchar *toplevel = NULL;

        /*
         * Already inside a repository?  Then leave it alone: the ignore
         * rules above are what that repository needed, and a nested
         * repository is not something to create behind somebody's back.
         */
        git = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                               G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
                               "git", "-C", state_dir, "rev-parse",
                               "--show-toplevel", NULL);

        if (git != NULL &&
            g_subprocess_communicate_utf8(git, NULL, NULL, &toplevel, NULL,
                                          NULL) &&
            g_subprocess_get_successful(git)) {
            g_info("state: %s is already inside the git repository at %s; "
                   "not creating another", state_dir, g_strstrip(toplevel));
            return TRUE;
        }

        g_clear_object(&git);

        git = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                               G_SUBPROCESS_FLAGS_STDERR_SILENCE, &local,
                               "git", "-C", state_dir, "init", "-q", NULL);

        if (git == NULL || !g_subprocess_wait_check(git, NULL, &local)) {
            /*
             * Not fatal. A daemon that refuses to start because git is
             * missing would be trading a real service for a
             * convenience.
             */
            g_info("state: could not make %s a git repository (%s); "
                   "the ignore file is written either way", state_dir,
                   local != NULL ? local->message : "unknown");
            return TRUE;
        }

        if (created != NULL)
            *created = TRUE;
    }

    return TRUE;
}

/*
 * Everything a pod is allowed to do.
 *
 * A closed list rather than the daemon's whole IPC surface. A pod runs
 * unattended and reacts to the fleet's own events, so a mistake in one
 * is a mistake nobody is watching -- `agent.remove` behind an automation
 * rule is not a feature anybody asked for, and adding it later is easier
 * than taking it back.
 */
gboolean
clawt_daemon_pod_action(const gchar *action, GHashTable *params,
                        GHashTable **out_result, gpointer user_data,
                        GError **error)
{
    ClawtDaemon *self = user_data;
    const gchar *agent = g_hash_table_lookup(params, "agent");
    GHashTable *result = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, g_free);

    *out_result = result;
    g_hash_table_insert(result, g_strdup("ok"), g_strdup("true"));

    if (g_strcmp0(action, "message_agent") == 0 ||
        g_strcmp0(action, "post_room") == 0) {
        const gchar *target = (agent != NULL)
            ? agent : g_hash_table_lookup(params, "room");
        const gchar *body = g_hash_table_lookup(params, "body");
        const gchar *band = g_hash_table_lookup(params, "priority");
        ClawtPriority priority = CLAWT_PRIORITY_NORMAL;
        g_autofree gchar *refusal = NULL;

        if (target == NULL || body == NULL) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "a target and a body are both needed");
            return FALSE;
        }

        /*
         * post_room names a room.  The router resolves an agent id as
         * well, so `room: "researcher"` messaged that agent as the
         * operator -- past a pod's scope, which is checked on `agent`
         * and is all message_agent has (VENTURE #906 item 9).
         */
        if (agent == NULL && g_strcmp0(action, "post_room") == 0 &&
            (self->rooms == NULL ||
             clawt_room_manager_get(self->rooms, target) == NULL) &&
            clawt_agent_manager_get(self->agents, target) != NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "'%s' is an agent, not a room: message_agent "
                        "reaches an agent", target);
            return FALSE;
        }

        /*
         * `priority` has been in message_agent's declared parameters for
         * as long as the pod module has existed, and nothing here read
         * it -- so a pod that set it was accepted, reported ok, and
         * queued at NORMAL like everything else.  Judged by the same
         * function the tool uses, so a pod and an agent cannot come to
         * mean different things by "urgent".
         *
         * Refused rather than defaulted, and refused *before* anything is
         * queued.  A pod runs unattended: a band nobody noticed was
         * wrong would be wrong on every run of that rule, and the one
         * message written to be expedited would sit at the band
         * `drop-oldest` sheds first.
         */
        if (!clawt_message_priority_from_nick(band, &priority, &refusal)) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT, refusal);
            return FALSE;
        }

        return clawt_mailbox_router_send_to_full(self->router, "user", target,
                                                 body, NULL, 0, priority,
                                                 error) >= 0;
    }

    if (g_strcmp0(action, "delegate") == 0) {
        const gchar *prompt = g_hash_table_lookup(params, "prompt");
        g_autoptr(GError) refused = NULL;
        ClawtTask *task;

        if (agent == NULL || prompt == NULL) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "an agent and a prompt are both needed");
            return FALSE;
        }

        task = clawt_task_manager_create(self->tasks, "user", agent, prompt,
                                         NULL, error);

        if (task == NULL)
            return FALSE;

        clawt_task_manager_start(self->tasks, clawt_task_get_id(task));

        if (clawt_mailbox_router_send_brief(self->router, "user", agent,
                                            prompt, task, &refused) < 0) {
            /* Nobody has it, so it is not left running. */
            clawt_task_manager_fail(self->tasks, clawt_task_get_id(task),
                                    refused->message);
            g_propagate_error(error, g_steal_pointer(&refused));
            return FALSE;
        }

        g_hash_table_insert(result, g_strdup("id"),
                            g_strdup(clawt_task_get_id(task)));
        return TRUE;
    }

    if (g_strcmp0(action, "start_agent") == 0 ||
        g_strcmp0(action, "stop_agent") == 0 ||
        g_strcmp0(action, "restart_agent") == 0) {
        /*
         * Checked here as well as in the callee, and named for the
         * action.
         *
         * These three used to hand the parameter straight through:
         * start_agent onto a g_return_val_if_fail() that printed a GLib
         * critical and returned FALSE with no #GError, and stop_agent
         * onto a lookup that simply answered FALSE. So a pod that forgot
         * the argument got "it did not work", which is what every other
         * failure here says too. Refusing at the action is what puts the
         * action's own name in the sentence.
         */
        if (agent == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "%s needs an agent", action);
            return FALSE;
        }

        if (g_strcmp0(action, "stop_agent") == 0)
            return clawt_daemon_stop_agent_then(self, agent, NULL, NULL,
                                                NULL);

        /*
         * Started without holding the loop (VENTURE #358): a pod runs on
         * the main context, and a start writes the agent's files and may
         * wait on its computer.  Only an agent that does not exist is
         * refused here; anything that stops the start later is warned
         * about by the start itself, as the fleet's autostart is.
         */
        if (clawt_agent_manager_get(self->agents, agent) == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                        "there is no agent called '%s'", agent);
            return FALSE;
        }

        /* Its machine goes down off this loop too (VENTURE #1014). */
        if (g_strcmp0(action, "start_agent") != 0)
            clawt_daemon_restart_agent(self, agent);
        else
            clawt_daemon_start_agent_then(self, agent, NULL, NULL, NULL);
        return TRUE;
    }

    if (g_strcmp0(action, "run_routine") == 0) {
        const gchar *routine = g_hash_table_lookup(params, "routine");
        const gchar *task_id;

        if (self->routines == NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                                "this daemon has no scheduler");
            return FALSE;
        }

        /*
         * An automation is not a person: measured by every limit a
         * scheduled run is, and its refusals are incidents as theirs are.
         */
        task_id = clawt_routine_runner_run_unscheduled(self->routines,
                                                       routine, FALSE, error);

        if (task_id == NULL)
            return FALSE;

        g_hash_table_insert(result, g_strdup("id"), g_strdup(task_id));
        return TRUE;
    }

    if (g_strcmp0(action, "notify") == 0) {
        const gchar *title = g_hash_table_lookup(params, "title");
        g_autoptr(ClawtNotification) notification = NULL;

        if (self->notifier == NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                                "this daemon has no notifier");
            return FALSE;
        }

        if (title == NULL) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "a notification needs a title");
            return FALSE;
        }

        /*
         * Raised as a question, which is the one event notifiers are on
         * for by default: a pod that took the trouble to say something
         * meant it to arrive.
         */
        notification = clawt_notification_new(
            CLAWT_NOTIFY_EVENTS_QUESTION, agent, NULL, title,
            g_hash_table_lookup(params, "body"));

        clawt_daemon_notify(self, notification);
        return TRUE;
    }

    if (g_strcmp0(action, "memory_add") == 0) {
        const gchar *content = g_hash_table_lookup(params, "content");
        ClawtMemoryStore *store;
        ClawtAgent *target;

        if (agent == NULL || content == NULL) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "an agent and something to remember are "
                                "both needed");
            return FALSE;
        }

        target = clawt_agent_manager_get(self->agents, agent);
        store = (target != NULL) ? clawt_agent_get_memory(target) : NULL;

        if (store == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                        "%s has no memory store; memories.enabled is off",
                        agent);
            return FALSE;
        }

        {
            g_autoptr(ClawtMemory) memory = clawt_memory_new(content);
            const gchar *category = g_hash_table_lookup(params, "category");
            const gchar *summary = g_hash_table_lookup(params, "summary");
            const gchar *tags = g_hash_table_lookup(params, "tags");
            g_autofree gchar *importance = NULL;
            g_autofree gchar *refusal = NULL;
            g_autofree gchar *id = NULL;

            /*
             * Assigned, not set through g_object_set().
             *
             * #ClawtMemory is a G_DEFINE_BOXED_TYPE with public fields
             * and no properties at all, so g_object_set() was reading a
             * GTypeInstance out of a plain struct: it does not warn and
             * return, it takes the daemon down with SIGSEGV.  Any pod
             * that classified what it was recording killed the process
             * that was running it, and the fleet came back without the
             * memory, without the pod's remaining actions, and with
             * nothing in the log naming the line.
             *
             * Not judged against clawt_memory_categories(): that list is
             * a shared vocabulary and says of itself that it is not a
             * constraint, so refusing an unlisted one here would quietly
             * make it one.
             */
            if (category != NULL && category[0] != '\0') {
                g_free(memory->category);
                memory->category = g_strdup(category);
            }

            /*
             * The level *is* judged, by the same function
             * clawtilla_memory_add calls -- so a pod and an agent cannot
             * come to mean different things by "critical", and neither can
             * be the one that is wrong because it gets less use.
             *
             * Refused before anything is written rather than defaulted.
             * The column is plain text and the store binds what it is
             * handed, so a mistyped level is stored, sorts as nothing, and
             * is invisible from both ends -- and a pod runs unattended, so
             * it would be wrong on every run of that rule.  This is the
             * decision `priority` on message_agent above already takes.
             */
            if (!clawt_memory_importance_from_nick(
                    g_hash_table_lookup(params, "importance"),
                    &importance, &refusal)) {
                g_set_error_literal(error, CLAWT_ERROR,
                                    CLAWT_ERROR_INVALID_ARGUMENT, refusal);
                return FALSE;
            }

            if (importance != NULL) {
                g_free(memory->importance);
                memory->importance = g_steal_pointer(&importance);
            }

            if (summary != NULL && summary[0] != '\0')
                memory->summary = g_strdup(summary);

            if (tags != NULL && tags[0] != '\0')
                memory->tags = g_strdup(tags);

            /*
             * Stamped as the pod, not as the agent whose store it landed
             * in -- which is what clawtilla_memory_add records, because
             * there the agent really did write it.
             *
             * An automation files a memory out of an event payload, and
             * clawt_memory_provenance_rule() is the whole reason that
             * distinction is kept: a row with no source reads back in a
             * later session as something the agent worked out itself.
             * There is no pod name to give -- the action callback is
             * handed the action and its parameters and nothing about the
             * rule that fired -- so this says the category of writer it
             * can honestly say.
             */
            memory->source = g_strdup("pod");

            id = clawt_memory_store_add(store, memory, error);

            if (id == NULL)
                return FALSE;

            g_hash_table_insert(result, g_strdup("id"),
                                g_steal_pointer(&id));
            return TRUE;
        }
    }

    if (g_strcmp0(action, "computer_exec") == 0) {
        const gchar *command = g_hash_table_lookup(params, "command");

        /*
         * Deliberately refused rather than run. Every other action here
         * is a fleet operation the daemon already owns; this one is
         * arbitrary code on somebody's machine, triggered by an event,
         * with nobody watching -- and podomation can already run a
         * command through its own modules, where it is at least visible
         * as one in the pod.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "computer_exec is not available to a pod: use "
                    "podomation's own command module, or delegate it to "
                    "the agent (%s)", command != NULL ? command : "");
        return FALSE;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                "there is no action called '%s'", action);

    return FALSE;
}

/*
 * Whether this routine asked for a conversation of its own.
 *
 * Read from the config each run rather than remembered, so turning it on
 * takes effect at the next run rather than at the next daemon start --
 * which is when somebody would look for it, having just changed it.
 */
static ClawtRoutine *
routine_by_id(ClawtDaemon *self, const gchar *routine_id)
{
    GPtrArray *routines = clawt_config_get_routines(self->config);
    guint i;

    for (i = 0; routines != NULL && i < routines->len; i++)
        if (g_strcmp0(clawt_routine_get_id(g_ptr_array_index(routines, i)), routine_id) == 0)
            return g_ptr_array_index(routines, i);

    return NULL;
}

/*
 * Makes sure the room a routine's or a trigger's run answers into
 * exists before its words are recorded there.
 *
 * The room is made when a run is delivered and kept in memory, and a
 * daemon start rebuilds only the declared rooms and the direct ones.  A
 * run whose turn outlived the daemon that started it -- rerun after a
 * restart, or answered once a new daemon had the link -- answered into
 * `routine:<id>` with no such room, and every result and progress note
 * was dropped with "there is no agent or room called" (VENTURE #438), so
 * the next run could not see what the last one did.  Made again here,
 * from the id and the agent that answered, the way the run made it; the
 * room reads its transcript back when it is made, so nothing earlier is
 * lost.  Any other room is left to the router.
 */
static void
ensure_owned_room(ClawtDaemon *self, const gchar *room_id,
                  const gchar *agent_id)
{
    if (room_id == NULL || agent_id == NULL || self->rooms == NULL ||
        clawt_room_manager_get(self->rooms, room_id) != NULL)
        return;

    if (g_str_has_prefix(room_id, "routine:") && room_id[8] != '\0')
        clawt_room_manager_get_routine(self->rooms, room_id + 8, agent_id);
    else if (g_str_has_prefix(room_id, "trigger:") && room_id[8] != '\0')
        clawt_room_manager_get_trigger(self->rooms, room_id + 8, agent_id);
}

/*
 * What the configuration says of every routine's room, told to the tools
 * (VENTURE #115).
 *
 * run_routine() marks a room read-only when the routine fires, but that
 * mark lives in memory and the leased mailbox item it delivered does
 * not: after a restart the item is delivered again into a room nobody
 * had marked, and the turn ran with every tool.  So at start, and again
 * whenever the configuration is reloaded, each routine's room is noted
 * from its routine -- only ever stricter, so a reload never lifts
 * read-only from a turn already running (clawt_mcp_tools_note_routine_room()).
 * A routine room left with no decision at all is one whose routine is no
 * longer configured, and the tools treat that as read-only.
 *
 * The room id is the one clawt_room_manager_get_routine() makes,
 * `routine:<id>`, worked out here rather than by making the room, so a
 * routine that has never run gets no room early.
 */
static void
note_routine_rooms(ClawtDaemon *self)
{
    GPtrArray *routines;
    guint i;

    if (self->mcp_tools == NULL || self->config == NULL)
        return;

    routines = clawt_config_get_routines(self->config);

    for (i = 0; routines != NULL && i < routines->len; i++) {
        ClawtRoutine *routine = g_ptr_array_index(routines, i);
        const gchar *id = clawt_routine_get_id(routine);
        g_autofree gchar *room_id = NULL;

        if (id == NULL || *id == '\0')
            continue;

        room_id = g_strconcat("routine:", id, NULL);
        clawt_mcp_tools_note_routine_room(
            self->mcp_tools, room_id,
            clawt_policy_routine_is_read_only(routine));
    }
}

static gboolean
routine_is_isolated(ClawtDaemon *self, const gchar *routine_id)
{
    GPtrArray *routines = clawt_config_get_routines(self->config);
    guint i;

    for (i = 0; routines != NULL && i < routines->len; i++) {
        ClawtRoutine *routine = g_ptr_array_index(routines, i);

        if (g_strcmp0(clawt_routine_get_id(routine), routine_id) == 0)
            return clawt_routine_get_boolean(routine, "isolate");
    }

    return FALSE;
}

/* A routine's own model, or NULL for the agent's (also when it is gone). */
static const gchar *
routine_model(ClawtDaemon *self, const gchar *routine_id)
{
    ClawtRoutine *routine = routine_by_id(self, routine_id);
    const gchar *model;

    if (routine == NULL)
        return NULL;
    model = clawt_routine_get_string(routine, "model");
    return (model != NULL && *model != '\0') ? model : NULL;
}

/*
 * A routine run that never became a task, filed as an incident.
 *
 * Only the refusals before a task exists come here.  A run whose
 * delivery fails has a task by then, and failing it reaches the desk
 * through ::task-changed with the routine attached -- the same incident,
 * found by the routine's key, rather than a second one.
 */
static void
report_routine_refusal(
	ClawtDaemon  *self,
	const gchar  *routine_id,
	const gchar  *agent_id,
	gboolean      by_hand,
	GError      **error
){
	/*
	 * Not for a person's Run now: the refusal goes straight back to the
	 * person who pressed it, as the reply to routine.run, and filing it
	 * as well made one press two reports -- the second a "problem to
	 * look at" about something they were already looking at.
	 */
	if (self->incidents == NULL || by_hand)
		return;

	clawt_incident_desk_raise(self->incidents, CLAWT_INCIDENT_ROUTINE_FAILED,
	                          agent_id, NULL, routine_id,
	                          (error != NULL && *error != NULL)
	                              ? (*error)->message : "it did not start");
}

const ClawtUsageOrigin *
clawt_daemon_task_run_source(
	ClawtDaemon *self,
	const gchar *task_id
){
	ClawtTask *task;

	if (self->task_sources == NULL || task_id == NULL)
		return NULL;

	/*
	 * A run is a root.  An entry on a task with a parent was written by
	 * task_source() so the run pays for it, and reading that as "this is
	 * the run" made retrying a delegated task run the whole routine
	 * (VENTURE #1040).
	 */
	task = (self->tasks != NULL)
		? clawt_task_manager_get(self->tasks, task_id) : NULL;
	if (task != NULL && clawt_task_get_parent_id(task) != NULL)
		return NULL;

	return clawt_task_sources_lookup(self->task_sources, task_id);
}

/* The task manager's ClawtTaskRunFunc. */
static gboolean
task_is_a_run(
	ClawtTask *task,
	gpointer   user_data
){
	const gchar *origin = clawt_task_get_origin(task);

	return g_strcmp0(origin, "routine") == 0 ||
	       g_strcmp0(origin, "trigger") == 0 ||
	       clawt_daemon_task_run_source(user_data,
	                                    clawt_task_get_id(task)) != NULL;
}

/*
 * Which routine a task is a run of -- the task itself, not its
 * ancestors.  task_source() walks up the chain because a routine pays
 * for what its run delegates; an incident about a delegated child is
 * about that child, and retrying it must not run the whole routine.
 */
static const gchar *
incident_routine_of(
	const gchar *task_id,
	gpointer     user_data
){
	ClawtDaemon *self = user_data;
	const ClawtUsageOrigin *source =
		clawt_daemon_task_run_source(self, task_id);

	if (source == NULL || source->kind != CLAWT_USAGE_ORIGIN_ROUTINE)
		return NULL;

	return source->id;
}

/*
 * Runs a routine again for a retry, through the runner's own run-now --
 * as a person's action, because the retry is bounded by the desk's own
 * limits (an agent's retries are counted; the operator's have looked),
 * and the run it repeats sent the very prompt the cycle detector would
 * refuse inside its window.
 */
static gchar *
incident_rerun(
	const gchar  *routine_id,
	gpointer      user_data,
	GError      **error
){
	ClawtDaemon *self = user_data;

	if (self->routines == NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
		                    "routines are not running in this daemon");
		return NULL;
	}

	return g_strdup(clawt_routine_runner_run_now(self->routines, routine_id,
	                                             error));
}

static gboolean
routine_agent_withheld(const gchar *agent_id, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent;

    if (self->hold != NULL && clawt_hold_covers(self->hold, agent_id))
        return TRUE;

    agent = clawt_agent_manager_get(self->agents, agent_id);

    return agent != NULL &&
           clawt_agent_is_withheld(agent, g_get_real_time() / G_USEC_PER_SEC);
}

/*
 * Starting one scheduled run.
 *
 * A routine is a delegated task rather than a message: it appears in the
 * task list while it runs and has a result afterwards.
 *
 * It does *not* get a libreclaw session of its own, whatever this
 * comment and docs/routines.org used to claim.  libreclaw keys a session
 * on channel, room and sender and deliberately not on the thread --
 * lc_router_resolve_session_key() says so in a note of its own -- and
 * this sends from "user" to the agent, which is the operator's own room.
 * So a run shares the operator's session and its queue: it inherits the
 * last conversation's context and waits for whatever is in flight.
 *
 * ...unless `routines.isolate` is set, which is what makes the isolation
 * real: a room of its own and a sender of its own is a session key of
 * its own, so no shared context and no waiting behind a conversation.
 * It is opt-in because it moves the run's output out of the operator's
 * transcript into the task result and the Flow tab, and moving somebody's
 * output is not a thing to do to them silently.
 */
/*
 * A worktree routine's delivery, once its checkout exists.
 *
 * The run already returned the task id: the runner has recorded it as
 * started, and the prompt it was given is gone.  Everything here is a
 * copy taken before that return.  A checkout that cannot be made fails
 * the task with the same sentence the blocking path used to return.
 */
typedef struct {
    gchar   *routine_id;
    gchar   *agent_id;
    gchar   *task_id;
    gchar   *prompt;
    gchar   *sender;
    gchar   *target;
    gchar   *directory;
    gboolean by_hand;
    gint64   run_at_us;
} RoutineCheckout;

static void
routine_checkout_free(gpointer data)
{
    RoutineCheckout *job = data;

    if (job == NULL)
        return;

    g_free(job->routine_id);
    g_free(job->agent_id);
    g_free(job->task_id);
    g_free(job->prompt);
    g_free(job->sender);
    g_free(job->target);
    g_free(job->directory);
    g_free(job);
}

static void
on_routine_checkout(ClawtDaemon *self, ClawtTask *task,
                    ClawtCheckoutThenKind kind, const GError *error,
                    gpointer data)
{
    RoutineCheckout *job = data;
    g_autoptr(GError) deliver_error = NULL;
    g_autofree gchar *why = NULL;

    if (kind == CLAWT_CHECKOUT_THEN_DROPPED || self->tasks == NULL)
        return;

    if (kind == CLAWT_CHECKOUT_THEN_FAILED || task == NULL) {
        why = g_strdup_printf(
            "its checkout of %s could not be made: %s", job->directory,
            (error != NULL && error->message != NULL)
                ? error->message : "it failed");
        clawt_task_manager_fail(self->tasks, job->task_id, why);
        return;
    }

    if (!clawt_daemon_project_place(self, task, NULL, job->directory,
                                    FALSE, &deliver_error)) {
        clawt_task_manager_fail(self->tasks, job->task_id,
                                deliver_error->message);
        return;
    }

    clawt_task_manager_save(self->tasks, task, NULL);

    {
        g_autofree gchar *where = clawt_task_checkout_guidance(task);
        g_autofree gchar *body = g_strconcat(job->prompt, where, NULL);
        g_autoptr(ClawtMessage) message = clawt_message_new(job->target,
                                                            job->sender,
                                                            body);
        const gchar *fail_why;

        clawt_message_set_task_id(message, job->task_id);
        clawt_message_set_brief(message, clawt_task_get_owner_round(task));
        clawt_message_set_model(message, routine_model(self, job->routine_id));
        clawt_message_set_by_hand(message, job->by_hand);

        if (clawt_mailbox_router_send(self->router, message,
                                      &deliver_error) < 0) {
            fail_why = (deliver_error != NULL) ? deliver_error->message
                                               : "it could not be delivered";

            if (job->by_hand ||
                g_error_matches(deliver_error, CLAWT_ERROR,
                                CLAWT_ERROR_LOOP_LIMIT))
                clawt_task_manager_cancel(self->tasks, job->task_id, fail_why,
                                          CLAWT_SYSTEM_SENDER);
            else
                clawt_task_manager_fail(self->tasks, job->task_id, fail_why);

            return;
        }
    }

    clawt_event_bus_emit(self->bus, "routine.ran", job->routine_id);
    clawt_daemon_routine_start_watch(self, job->routine_id, job->agent_id,
                                     job->run_at_us);
}

static const gchar *
run_routine(const gchar *routine_id, const gchar *agent_id,
            const gchar *prompt, gboolean by_hand, gpointer user_data,
            GError **error)
{
    ClawtDaemon *self = user_data;
    ClawtTask *task;
    g_autofree gchar *room_id = NULL;
    const gchar *sender = "user";
    const gchar *target = agent_id;
    gboolean read_only = FALSE;
    /* Taken first, so an edit saved while this runs is after it. */
    gint64 run_at_us = g_get_real_time();

    if (clawt_agent_manager_get(self->agents, agent_id) == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "routine '%s' names '%s', which is not an agent",
                    routine_id, agent_id);
        report_routine_refusal(self, routine_id, agent_id, by_hand,
                               error);
        return NULL;
    }

    /*
     * A room and a sender of its own, when the routine asked for them.
     *
     * Both, not either: libreclaw's session key is channel, room and
     * sender together, so a distinct room reached from `user` would
     * still be a distinct session but every routine on that agent would
     * share one, and a distinct sender in the operator's room would put
     * the run in their transcript anyway.
     *
     * One room per routine rather than per run.  A room per run would
     * give perfect isolation and no continuity at all -- and continuity
     * between a routine's own runs is the thing worth having, since it
     * is what lets Tuesday's brief know what Monday's said.
     */
    /*
     * A read-only run must be told apart from the operator's turns, so it
     * always gets its own room -- and runs only where the CLI's own tools
     * can be refused at all.
     */
    {
        ClawtRoutine *routine = routine_by_id(self, routine_id);
        ClawtAgentConfig *config = clawt_config_get_agent(self->config, agent_id);

        read_only = clawt_policy_routine_is_read_only(routine);
        if (read_only && (config == NULL || !clawt_policy_provider_gates_native_tools(
                              clawt_agent_config_get_string(config, "model.provider")))) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "routine '%s' is read-only, and '%s' runs a CLI whose own tools "
                        "clawtilla cannot refuse (only claude-code and claude-tmux take "
                        "the hook); it was not run", routine_id, agent_id);
            report_routine_refusal(self, routine_id, agent_id, by_hand,
                                   error);
            return NULL;
        }
    }

    if (read_only || routine_is_isolated(self, routine_id)) {
        ClawtRoom *room = clawt_room_manager_get_routine(self->rooms,
                                                         routine_id,
                                                         agent_id);

        if (room != NULL) {
            room_id = g_strdup(clawt_room_get_id(room));
            sender = "routine";
            target = room_id;
            /* Set either way, so a routine made writable again is. */
            if (self->mcp_tools != NULL)
                clawt_mcp_tools_set_room_read_only(self->mcp_tools, room_id, read_only);
        } else if (read_only) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                        "routine '%s' is read-only and its room could not be made, so "
                        "it was not run", routine_id);
            report_routine_refusal(self, routine_id, agent_id, by_hand,
                                   error);
            return NULL;
        }
    }

    task = clawt_task_manager_create(self->tasks, sender, agent_id, prompt,
                                     NULL, error);

    if (task == NULL) {
        report_routine_refusal(self, routine_id, agent_id, by_hand,
                               error);
        return NULL;
    }

    /*
     * Started before it is delivered.  An agent that answers instantly
     * would otherwise complete a task that had not been marked as
     * running, which reads in the task list as a run that never happened.
     */
    clawt_task_manager_start(self->tasks, clawt_task_get_id(task));

    /* before delivery: the ledger asks about the first turn it causes */
    clawt_daemon_note_task_source(self, clawt_task_get_id(task),
                                  CLAWT_USAGE_ORIGIN_ROUTINE, routine_id);

    /*
     * `worktree: true`: the run's own checkout of `directory`, made here
     * rather than asked of the agent, so a scheduled run cannot land on
     * whatever is checked out in the directory itself.  If it cannot be
     * made the run fails -- running in place is exactly what the routine
     * said not to do.
     */
    {
        ClawtRoutine *routine = routine_by_id(self, routine_id);
        const gchar *directory = (routine != NULL)
            ? clawt_routine_get_string(routine, "directory") : NULL;

        if (routine != NULL && directory != NULL && *directory != '\0' &&
            clawt_routine_get_boolean(routine, "worktree")) {
            RoutineCheckout *job = g_new0(RoutineCheckout, 1);
            const gchar *task_id = clawt_task_get_id(task);

            /*
             * The id goes back now, before git.  The runner records the
             * run as started, and a checkout that cannot be made fails
             * that task afterwards instead of holding the loop.  Delivery,
             * the project and routine.ran wait until the checkout exists.
             */
            job->routine_id = g_strdup(routine_id);
            job->agent_id = g_strdup(agent_id);
            job->task_id = g_strdup(task_id);
            job->prompt = g_strdup(prompt);
            job->sender = g_strdup(sender);
            job->target = g_strdup(target);
            job->directory = g_strdup(directory);
            job->by_hand = by_hand;
            job->run_at_us = run_at_us;
            clawt_daemon_checkout_then(self, task, directory, NULL,
                                       on_routine_checkout, job,
                                       routine_checkout_free);
            return task_id;
        }
    }

    /*
     * With the routine's own model, when it names one: that turn only,
     * applied by libreclaw when the turn starts and put back after.
     */
    {
        g_autoptr(ClawtMessage) message = clawt_message_new(target, sender,
                                                            prompt);
        const gchar *why;

        clawt_message_set_task_id(message, clawt_task_get_id(task));
        clawt_message_set_brief(message, clawt_task_get_owner_round(task));
        clawt_message_set_model(message, routine_model(self, routine_id));

        /*
         * A person's Run now is a person's action: the loop guard's
         * cycle detector does not measure it (clawt_message_set_by_hand()).
         * The routine's prompt is the same text every run, so a second
         * press inside orchestration.cycle_seconds was refused as a
         * conversation going in circles.
         */
        clawt_message_set_by_hand(message, by_hand);

        if (clawt_mailbox_router_send(self->router, message, error) < 0) {
            why = (error != NULL && *error != NULL)
                ? (*error)->message : "it could not be delivered";

            /*
             * A refusal is an answer, not a broken run.  The loop guard
             * and the spending caps refuse on purpose and say why (both
             * are CLAWT_ERROR_LOOP_LIMIT), and a person's Run now is
             * refused to that person, who reads the answer as it comes
             * back.  Failing the task filed each of those as an
             * incident -- Run now pressed twice became a problem to
             * look at.  Cancelled instead, by clawtilla, with the
             * reason, so the task list still says what happened and
             * nothing raises an incident.  A scheduled run that could
             * not be delivered for any other reason still fails, which
             * is what an incident is for.
             */
            if (by_hand ||
                (error != NULL && *error != NULL &&
                 g_error_matches(*error, CLAWT_ERROR,
                                 CLAWT_ERROR_LOOP_LIMIT)))
                clawt_task_manager_cancel(self->tasks,
                                          clawt_task_get_id(task), why,
                                          CLAWT_SYSTEM_SENDER);
            else
                clawt_task_manager_fail(self->tasks,
                                        clawt_task_get_id(task), why);

            return NULL;
        }
    }

    clawt_event_bus_emit(self->bus, "routine.ran", routine_id);

    /*
     * Delivered is not started: an agent whose computer will not come
     * up holds the run in its mailbox for good.  Watched until its
     * computer answers one way or the other (routines.max_start_failures).
     */
    clawt_daemon_routine_start_watch(self, routine_id, agent_id, run_at_us);

    return clawt_task_get_id(task);
}

/* ── What is worth interrupting somebody for ─────────────────────── */

/*
 * An agent that was working and is now in error: its process died.
 *
 * Its running tasks are failed, with the reason, because the work they
 * describe died with it -- deliveries are acknowledged at the socket and
 * libreclaw's queue is in memory, so nothing will come back to finish
 * them, and a task left `running` behind a dead process is one a
 * delegator waits on for ever.  Pending ones are left: they are still in
 * the mailbox and run when the agent does.  Failing them is what files
 * the incident, with the agent's last log lines, which is the moment
 * those are worth having.
 *
 * Only from running or degraded.  An agent whose start failed goes from
 * starting to error, and that is clawt_incident_desk_note_unstartable()'s,
 * with the work still queued.
 */
static void
note_agent_crash(
	ClawtDaemon *self,
	const gchar *agent_id,
	gint         state,
	const gchar *detail
){
	gpointer stored = NULL;
	gint previous = -1;
	g_autoptr(GPtrArray) running = NULL;
	g_autofree gchar *reason = NULL;
	guint i;

	if (agent_id == NULL)
		return;

	if (self->agent_last_state == NULL)
		self->agent_last_state = g_hash_table_new_full(g_str_hash,
		                                               g_str_equal, g_free,
		                                               NULL);

	if (g_hash_table_lookup_extended(self->agent_last_state, agent_id, NULL,
	                                 &stored))
		previous = GPOINTER_TO_INT(stored);

	g_hash_table_replace(self->agent_last_state, g_strdup(agent_id),
	                     GINT_TO_POINTER(state));

	if (state != CLAWT_AGENT_STATE_ERROR ||
	    (previous != CLAWT_AGENT_STATE_RUNNING &&
	     previous != CLAWT_AGENT_STATE_DEGRADED) ||
	    self->tasks == NULL)
		return;

	running = clawt_task_manager_list(self->tasks, agent_id, FALSE);
	reason = g_strdup_printf("%s stopped with an error in the middle of the "
	                         "run: %s", agent_id,
	                         detail != NULL ? detail : "no reason was given");

	for (i = 0; running != NULL && i < running->len; i++) {
		ClawtTask *task = g_ptr_array_index(running, i);

		if (clawt_task_get_state(task) == CLAWT_TASK_RUNNING)
			clawt_task_manager_fail(self->tasks, clawt_task_get_id(task),
			                        reason);
	}
}

/* A removed agent's own socket goes with it (daemon-agent-socket.c). */
static void
on_agent_removed_close_socket(ClawtAgentManager *manager,
                              const gchar       *agent_id,
                              gpointer           user_data)
{
    (void)manager;

    clawt_daemon_agent_socket_close(CLAWT_DAEMON(user_data), agent_id);
}

/*
 * An agent left the fleet: said once, here, for every way it can leave.
 *
 * `agent.removed` used to be published by each caller that removed one
 * -- agent.remove, a reaped helper, a skill test's scratch agent, a
 * rehearsal's copy -- and by nothing when a reload dropped an agent from
 * a hand-edited config, which is how an agent is renamed.  So a client
 * with the old id open kept asking for it ("no agent '<old>'"), and its
 * notices stayed unread in every client for good (VENTURE #440).  Every
 * one of those goes through the manager's reload, so this is the one
 * place: the event, and the agent's open notices dismissed.
 */
static void
on_agent_removed_announce(ClawtAgentManager *manager,
                          const gchar       *agent_id,
                          gpointer           user_data)
{
    ClawtDaemon *self = CLAWT_DAEMON(user_data);

    (void)manager;

    if (self->degraded_said != NULL)
        g_hash_table_remove(self->degraded_said, agent_id);

    clawt_daemon_missing_removed(self, agent_id);
    clawt_daemon_notices_forget_agent(self, agent_id);
    if (self->turn_replies != NULL)
        g_hash_table_remove(self->turn_replies, agent_id);

    /*
     * Its work.  A removal through the daemon has ended it already, and
     * only the review cards about what it did are asked again.  One that a
     * reload did not find in the file may be back at the next: somebody is
     * editing it (#1034).
     */
    if (self->gone_for_good != NULL &&
        g_hash_table_remove(self->gone_for_good, agent_id)) {
        if (self->running)
            clawt_daemon_tasks_agent_gone(self, agent_id,
                                          "the agent handling this was "
                                          "removed");
    } else if (self->running) {
        clawt_daemon_missing_check(self, g_get_real_time() / G_USEC_PER_SEC,
                                   FALSE);
    }

    clawt_event_bus_emit(self->bus, "agent.removed", agent_id);
}

/* What an earlier agent of this id left half removed is this one's now. */
static void
on_agent_added_keeps_its_machine(ClawtAgentManager *manager,
                                 const gchar       *agent_id,
                                 gpointer           user_data)
{
    ClawtDaemon *self = CLAWT_DAEMON(user_data);

    (void)manager;

    clawt_daemon_teardown_adopted(self, agent_id);
    if (self->running)
        clawt_daemon_missing_added(self, agent_id);
}

/*
 * Whether an agent entering DEGRADED now is a repeat nobody should be
 * told about again: inside notices.degraded_cooldown_seconds of the last
 * time it was, or while the daemon is in its stop drain.
 *
 * A link that drops and comes back puts the agent through DEGRADED each
 * time, and each entry was a notice and a push -- 427 in three minutes
 * for 38 agents during a drain (VENTURE #439).  The time is kept across
 * a recovery on purpose: cleared when the agent came back, a flapping
 * link would be one notice per flap again.  The state itself is still
 * published every time; only the telling is held back.
 */
static gboolean
degraded_is_repeat(ClawtDaemon *self, const gchar *agent_id)
{
    gint64 cooldown;
    gint64 now = g_get_monotonic_time();
    gint64 *last;

    if (self->stop_draining)
        return TRUE;

    cooldown = clawt_config_get_int(self->config,
                                    "notices.degraded_cooldown_seconds");

    if (cooldown <= 0 || agent_id == NULL)
        return FALSE;

    if (self->degraded_said == NULL)
        self->degraded_said = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                    g_free, g_free);

    last = g_hash_table_lookup(self->degraded_said, agent_id);

    if (last != NULL && now - *last < cooldown * G_USEC_PER_SEC)
        return TRUE;

    last = g_new(gint64, 1);
    *last = now;
    g_hash_table_replace(self->degraded_said, g_strdup(agent_id), last);

    return FALSE;
}

/*
 * An agent's state changed.
 *
 * Published for every state, because a client that has to poll to find
 * out an agent crashed is a client that shows a running agent that is
 * not -- but notified about only for the states nobody asked for.
 */
static void
on_agent_state_changed(ClawtAgentManager *manager,
                       const gchar       *agent_id,
                       gint               state,
                       const gchar       *detail,
                       gpointer           user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtEvent) event = NULL;
    ClawtAgentConfig *config;
    g_autoptr(ClawtNotification) notification = NULL;
    const gchar *nick;
    gboolean repeat = FALSE;

    (void)manager;

    nick = clawt_enum_to_nick(CLAWT_TYPE_AGENT_STATE, state);

    if (state == CLAWT_AGENT_STATE_DEGRADED)
        repeat = degraded_is_repeat(self, agent_id);

    event = clawt_event_new("agent.state", agent_id);
    clawt_event_set_detail(event, "state", nick != NULL ? nick : "unknown");

    if (detail != NULL)
        clawt_event_set_detail(event, "detail", detail);

    /* A client still redraws the state; the notice list skips it. */
    if (repeat)
        clawt_event_set_detail(event, "repeat", "true");

    clawt_event_bus_publish(self->bus, event);

    /*
     * A process ending clears its busy flag inside the agent, where no
     * typing edge says so -- the activity is read again here.
     */
    clawt_daemon_activity_refresh(self, agent_id);

    note_agent_crash(self, agent_id, state, detail);

    /*
     * The process is gone, and so is every turn it was running: settle
     * them now, while the room is still on the screen of whoever asked.
     * STOPPED and ERROR are the two states a process ending leaves --
     * the restart policy's respawn included, which passes through ERROR
     * first -- so a rerun is queued before the new process links.
     */
    if (state == CLAWT_AGENT_STATE_STOPPED || state == CLAWT_AGENT_STATE_ERROR) {
        clawt_daemon_turns_recover(self, agent_id);
        clawt_daemon_task_scope_sweep(self);
    }

    if (state != CLAWT_AGENT_STATE_ERROR &&
        state != CLAWT_AGENT_STATE_DEGRADED)
        return;

    if (self->notifier == NULL)
        return;

    /*
     * Degraded because it is held -- every turn refused for its
     * account's reason -- is told once per account, in daemon-held.c,
     * after the hold has lasted.  One per agent here would be eight
     * notifications for one dead login.
     */
    if (repeat)
        return;

    if (state == CLAWT_AGENT_STATE_DEGRADED) {
        ClawtAgent *held = clawt_agent_manager_get(self->agents, agent_id);

        if (held != NULL &&
            clawt_failover_is_held(clawt_agent_get_failover(held)))
            return;
    }

    config = clawt_config_get_agent(self->config, agent_id);

    notification = clawt_notification_new(
        CLAWT_NOTIFY_EVENTS_ERROR, agent_id,
        config != NULL ? clawt_agent_config_get_string(config, "name") : NULL,
        state == CLAWT_AGENT_STATE_ERROR ? "stopped with an error"
                                         : "is degraded",
        detail);

    clawt_daemon_notify(self, notification);
}

/*
 * A task changed state.
 *
 * Published for every state, and notified about only for a finished one
 * -- and that only because somebody asked, since `done` is off by
 * default and a fleet that works is a fleet finishing tasks all day.
 *
 * Deciding the notification used to be the whole of this function, so
 * `ClawtTaskManager::task-changed` reached the daemon and stopped there:
 * nothing put a `task.` kind on the bus at all. Following a task meant
 * polling `task.list`, and podomation's `on_task_changed` binding --
 * declared, documented and mapped to `task.changed` -- named an event
 * that could never once fire.
 */
/*
 * A finished task, distilled into the assignee's memories.
 *
 * Off by default -- `memories.summarise` -- because it is a model call
 * nobody asked for, billed to whoever turned it on.  Asynchronous
 * because this runs on the daemon's main context: a completion is an
 * HTTP round trip, and taken synchronously here the whole fleet would
 * stop answering for the length of it.
 *
 * The result and the prompt, rather than the room transcript: a task
 * runs in a session of its own and what it *concluded* is the part
 * worth remembering.  Reading the room would fold in every unrelated
 * message the operator sent while it ran.
 */
static void
on_summary_finished(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtSummariser *summariser = CLAWT_SUMMARISER(source);
    g_autofree gchar *task_id = user_data;
    g_autoptr(GError) error = NULL;
    guint written;

    written = clawt_summariser_summarise_finish(summariser, result, &error);

    if (error != NULL) {
        /*
         * A warning and nothing else.  A summary that did not happen is
         * a fleet that remembers less, not a fleet that is broken, and
         * the task itself completed regardless.
         */
        g_warning("summarise %s: %s", task_id, error->message);
        return;
    }

    if (written > 0)
        g_message("summarise %s: %u memor%s recorded", task_id, written,
                  written == 1 ? "y" : "ies");
}

static void
summarise_finished_work(ClawtDaemon *self, ClawtTask *task)
{
    const gchar *assignee = clawt_task_get_assignee(task);
    ClawtAgentConfig *config;
    ClawtMemoryStore *store;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *source = NULL;
    g_autofree gchar *asked = NULL;
    g_autofree gchar *result = NULL;
    g_autofree gchar *transcript = NULL;

    if (assignee == NULL)
        return;

    config = clawt_config_get_agent(self->config, assignee);

    if (config == NULL ||
        !clawt_agent_config_get_boolean(config, "memories.summarise"))
        return;

    /*
     * Written to wherever this agent's memories.scope says, so a
     * summary of team work lands where the team can read it.
     */
    store = clawt_agent_manager_memory_write_store(self->agents, assignee,
                                                   &error);

    if (store == NULL) {
        g_warning("summarise %s: %s", clawt_task_get_id(task),
                  error->message);
        return;
    }

    if (self->summariser == NULL) {
        self->summariser = clawt_summariser_new(self->config);
        clawt_summariser_set_main_context(self->summariser,
                                          self->main_context);

        if (!clawt_summariser_use_configured_provider(self->summariser,
                                                      &error)) {
            /*
             * Dropped rather than kept in a state where every summary
             * fails the same way: the provider is built from config, and
             * a config edit should be enough to make the next one work.
             */
            g_warning("summarise: %s", error->message);
            g_clear_object(&self->summariser);
            return;
        }
    }

    source = g_strdup_printf("task:%s", clawt_task_get_id(task));
    /*
     * Another fleet's half is fenced: the summary is a memory of ours, and
     * what a stranger wrote may not steer the model that writes it.
     */
    asked = clawt_fed_task_asked(task, clawt_task_get_prompt(task));
    result = clawt_fed_task_words(task, clawt_task_get_result(task));
    transcript = g_strdup_printf("Task: %s\n\nResult:\n%s",
                                 asked != NULL ? asked : "(none)",
                                 result != NULL ? result : "(none)");

    clawt_summariser_summarise_async(
        self->summariser, store, source, transcript,
        clawt_task_get_created_at(task),
        g_get_real_time() / G_USEC_PER_SEC, NULL, on_summary_finished,
        g_strdup(clawt_task_get_id(task)));
}

/*
 * Whether @agent's turn in @room_id, which carried @task, was another
 * turn than the one working on it (VENTURE #932).
 *
 * An assignee can be in several rooms at once, and more than one of its
 * turns can carry a task's id: a notice about it answered in the pair's
 * direct room while the work goes on in the task's own.  Only the end of
 * the working turn says anything about the work.  That is the turn in
 * the task's own room when it has one -- a retry goes there too, unless
 * the delegator has left the fleet, since it is the room's other member
 * -- and while any other turn of the task still runs, no ending is the
 * work's.  A reply that names no room cannot be told apart.
 */
static gboolean
turn_is_beside_the_work(
	ClawtDaemon *self,
	ClawtAgent  *agent,
	ClawtTask   *task,
	const gchar *room_id
){
	g_autoptr(GPtrArray) running = NULL;
	const gchar *thread;
	const gchar *origin;
	guint i;

	if (agent == NULL || task == NULL || room_id == NULL)
		return FALSE;

	thread = clawt_task_get_thread_room(task);
	origin = clawt_task_get_origin(task);

	if (thread != NULL && g_strcmp0(thread, room_id) != 0 &&
	    clawt_room_manager_get(self->rooms, thread) != NULL &&
	    origin != NULL && clawt_agent_manager_get(self->agents, origin) != NULL)
		return TRUE;

	running = clawt_agent_dup_running_rooms(agent);

	for (i = 0; i < running->len; i++) {
		const gchar *other = g_ptr_array_index(running, i);

		if (g_strcmp0(other, room_id) != 0 &&
		    g_strcmp0(clawt_agent_get_running_task_id_in(agent, other),
		              clawt_task_get_id(task)) == 0)
			return TRUE;
	}

	return FALSE;
}

/*
 * Whether an assignee's reply about a task in @state can still be its
 * result, and so crosses a closed exchange.  Not once the task has
 * ended -- the settle notice carries the result -- and not while a
 * result is with its reviewer (VENTURE #491): the review notice or the
 * inbox decision quotes it, and what the assignee writes after is a
 * sign-off.  Every state named, so -Wswitch asks about the next one.
 */
static gboolean
reply_may_carry_result(ClawtTaskState state)
{
    switch (state) {
    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_RUNNING:
    case CLAWT_TASK_UNASSIGNED:
    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_AWAITING_PICK:
        return TRUE;

    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_COMPLETED:
    case CLAWT_TASK_FAILED:
    case CLAWT_TASK_CANCELLED:
    case CLAWT_TASK_STALLED:
    case CLAWT_TASK_CHOSEN:
    case CLAWT_TASK_NOT_CHOSEN:
        return FALSE;
    }

    return FALSE;
}

/*
 * Who a settling task's notice is for, or NULL for no notice.
 *
 * The delegator, when the delegator is an agent that still exists and
 * is not also the assignee.  Tasks the operator or a routine created
 * have no agent waiting on a mailbox -- the task events and the clients
 * are their surfacing -- and a cancellation is not news to whoever
 * performed it.
 */
static ClawtAgent *
settle_notice_target(ClawtDaemon *self, ClawtTask *task, gint state)
{
    const gchar *origin = clawt_task_get_origin(task);

    /*
     * A candidate's own ending is not news.  The group settles once,
     * and that notice is the one the delegator gets.
     */
    if (clawt_task_is_best_of_candidate(task))
        return NULL;

    /*
     * The group is assigned to the delegator, so origin and assignee
     * are the same person and the test below would swallow the only
     * notice the fan-out owes.  A cancel the delegator performed is
     * still not news to them.
     */
    if (clawt_task_is_best_of_group(task)) {
        if (origin == NULL)
            return NULL;

        if (state == CLAWT_TASK_CANCELLED &&
            g_strcmp0(clawt_task_get_cancelled_by(task), origin) == 0)
            return NULL;

        return clawt_agent_manager_get(self->agents, origin);
    }

    if (origin == NULL ||
        g_strcmp0(origin, clawt_task_get_assignee(task)) == 0)
        return NULL;

    /*
     * Reviewed by its own delegator: the accept was theirs, so a notice
     * saying it is done would be news to nobody.
     */
    if (state == CLAWT_TASK_COMPLETED &&
        g_strcmp0(clawt_task_get_reviewer(task), origin) == 0)
        return NULL;

    if (state == CLAWT_TASK_CANCELLED &&
        g_strcmp0(clawt_task_get_cancelled_by(task), origin) == 0)
        return NULL;

    return clawt_agent_manager_get(self->agents, origin);
}

/*
 * The room a settling task's notice goes into: the one the delegation was
 * made in, or the delegator's direct room with the assignee.
 *
 * Only a room the delegator is in.  The recorded room is an id an agent
 * supplied, and the system sender may post anywhere, so this is the one
 * check between the notice and a stranger's transcript (VENTURE #87).
 */
static ClawtRoom *
settle_notice_room(ClawtDaemon *self, ClawtTask *task)
{
    ClawtRoom *room = NULL;

    if (clawt_task_get_room(task) != NULL)
        room = clawt_room_manager_get(self->rooms,
                                      clawt_task_get_room(task));

    if (room != NULL &&
        !clawt_room_has_member(room, clawt_task_get_origin(task)))
        room = NULL;

    if (room == NULL)
        room = clawt_room_manager_get_direct(self->rooms,
                                             clawt_task_get_origin(task),
                                             clawt_task_get_assignee(task));

    return room;
}

/*
 * Tells a delegator its task has settled.
 *
 * This is what makes a delegated task report itself: the assignee just
 * finishes, and clawtilla carries the result up.  Nothing here is the
 * assignee's message -- the notice is composed by the daemon, signed by
 * the system, delivered with the exchange closed, and addressed to the
 * delegator alone.  The chief-of-staff this was built for said "I'll
 * relay it when it lands" and then ended its turn, which made its
 * operator the polling mechanism: the result existed, was correct, and
 * was invisible until somebody asked.
 *
 * Into the room the delegation was *made* in -- the calling turn's
 * room, recorded on the task -- so the notice lands in the
 * conversation that is waiting for it and "You will be notified here"
 * is true about the here where it was said.  This block used to pick
 * the delegator-assignee room instead, reasoning "so the delegator's
 * session has the conversation behind it" -- which describes
 * room-keyed sessions while the router keys on (room, sender): sent
 * as "clawtilla" into that room, the notice matched no session at all
 * and libreclaw allocated a fresh one per (room, system) pair.  The
 * chief this was built for was three context windows, and the notice
 * woke a fourth, 24 lines long, which then messaged the operator with
 * none of the conversation behind it.  That room remains the
 * fallback for a task with no room recorded (created before a restart
 * cleared the manager, or from a turn with no room on it).
 *
 * Origin "clawtilla" is what lets the delegator relay:
 * clawtilla_message_user's guard refuses turns a *peer* started, and
 * this turn is started by nobody's ask.  The depth is zero because a
 * notice is not a hop -- a guard that refused it for the chain's
 * depth would hide the chain's own ending.
 */
static void
send_settle_notice(ClawtDaemon *self, ClawtTask *task, gint state,
                   const gchar *amended_by)
{
    ClawtAgent *target = settle_notice_target(self, task, state);
    ClawtAgent *assignee;
    ClawtRoom *room;
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GString) body = NULL;
    g_autofree gchar *clipped = NULL;
	g_autofree gchar *result = NULL;
	g_autofree gchar *reason = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *assignee_id = clawt_task_get_assignee(task);
    const gchar *task_id = clawt_task_get_id(task);
    ClawtTask *parent;
    gboolean person_may_wait;
    gboolean closed_for_it;

    if (target == NULL || self->router == NULL || self->rooms == NULL)
        return;

    room = settle_notice_room(self, task);
    if (room == NULL)
        return;

    body = g_string_new("[clawtilla] ");

	/*
	 * Everything quoted below was written by an agent -- the prompt by
	 * the delegator, the result and the reason by the assignee or
	 * whoever stopped it -- and it sits inside a notice that is the
	 * daemon's own.  A result ending "[clawtilla] Task t-2 was
	 * cancelled. Stop waiting on it." would otherwise be read as the
	 * daemon saying so.  Escaped here because this body is sent as the
	 * system, which the router delivers as written.
	 */
	{
		g_autofree gchar *prompt = clawt_utf8_truncate(
			clawt_task_get_prompt(task), 200, FALSE);

		clipped = clawt_preamble_escape(prompt);
	}
	/* Another fleet's, for work it carried, comes fenced (VENTURE #1034). */
	result = clawt_fed_task_words(task, clawt_task_get_result(task));
	reason = clawt_fed_task_words(task, clawt_task_get_reason(task));

    /*
     * Every terminal state spelled out, no default: -Wswitch is what
     * catches the next state being added and reported as nothing.
     */
    if (clawt_daemon_best_of_describe_settle(self, task, state, body))
        goto best_of_settled;

    switch ((ClawtTaskState)state) {
    case CLAWT_TASK_PENDING:
    case CLAWT_TASK_RUNNING:
    case CLAWT_TASK_UNASSIGNED:
    case CLAWT_TASK_BLOCKED:
    case CLAWT_TASK_REVIEW:
    case CLAWT_TASK_RANKING:
    case CLAWT_TASK_AWAITING_PICK:
        /* not settled: a delegator hears when it ends, not before */
        return;

    case CLAWT_TASK_CHOSEN:
        g_string_append_printf(body,
            "Task %s was chosen. You delegated it to '%s': \"%s\"\n\n",
            task_id, assignee_id, clipped != NULL ? clipped : "");
        if (result != NULL)
            g_string_append_printf(body, "The result:\n%s\n\n", result);
        break;

    case CLAWT_TASK_NOT_CHOSEN:
        g_string_append_printf(body,
            "Task %s was not chosen. You delegated it to '%s': \"%s\"\n\n"
            "Stop waiting on it.\n\n",
            task_id, assignee_id, clipped != NULL ? clipped : "");
        break;

    case CLAWT_TASK_COMPLETED:
        /*
         * An amendment (VENTURE #194): the task was already finished and
         * its delegator already told, with a result inferred from the end
         * of a turn.  Said as a correction, so the earlier notice is read
         * as superseded rather than as a second, separate settle.
         */
        if (amended_by != NULL)
            g_string_append_printf(body,
                "Task %s, which you delegated to '%s', has an amended "
                "result: \"%s\"\n\n'%s' reported on it after the task "
                "had been closed by the end of one of its turns. This "
                "result replaces the one the earlier notice gave you.\n\n",
                task_id, assignee_id, clipped != NULL ? clipped : "",
                amended_by);
        else
            g_string_append_printf(body,
                "Task %s is finished. You delegated it to '%s': \"%s\"\n\n",
                task_id, assignee_id, clipped != NULL ? clipped : "");

        if (result != NULL)
            g_string_append_printf(body, "The result:\n%s\n\n", result);

        /* A limit had stopped it, and somebody else said it was done. */
        closed_for_it = clawt_task_get_stopped_by(task) != NULL &&
                        clawt_task_get_reviewer(task) != NULL;

        /*
         * "They said so" and "they stopped talking" need different
         * follow-ups, so the notice says which this is rather than
         * leaving the delegator to relay an interim note as an answer.
         */
        if (clawt_task_get_result_inferred(task))
            g_string_append(body,
                "The result was not written as a report: the assignee's "
                "turn ended and its last words became it. If they read "
                "like an interim note rather than an answer, the work may "
                "not be finished -- check before passing them on.\n\n");
        else if (closed_for_it)
            g_string_append_printf(body,
                "It had stalled, and %s closed it as done with that "
                "result; the assignee did not report it.\n\n",
                g_strcmp0(clawt_task_get_reviewer(task), "user") == 0
                    ? "the operator" : clawt_task_get_reviewer(task));
        else
            g_string_append(body,
                "The assignee reported it done itself.\n\n");

        /* A delegator that was to review it is told nothing is owed. */
        if (!closed_for_it &&
            g_strcmp0(clawt_task_get_reviewer(task), "user") == 0)
            g_string_append(body,
                "The operator accepted it, so there is nothing left to "
                "review.\n\n");
        break;

    case CLAWT_TASK_FAILED:
        g_string_append_printf(body,
            "Task %s failed. You delegated it to '%s': \"%s\"\n\n"
            "Why: %s\n\nThis needs diagnosing or re-delegating; nobody is "
            "working on it any more.\n\n",
            task_id, assignee_id, clipped != NULL ? clipped : "",
            reason != NULL ? reason : "no reason was recorded");
        break;

    case CLAWT_TASK_STALLED:
        g_string_append_printf(body,
            "Task %s was stopped by %s. You delegated it to '%s': "
            "\"%s\"\n\nWhy: %s\n\n",
            task_id,
            clawt_task_get_stopped_by(task) != NULL
                ? clawt_task_get_stopped_by(task) : CLAWT_SYSTEM_SENDER,
            assignee_id, clipped != NULL ? clipped : "",
            reason != NULL ? reason : "it stopped making progress");

        /*
         * The remedy has to be one that works.  Delegating again goes
         * into the conversation that was just ended, and is refused.
         */
        if (clawt_task_get_stalled_room(task) != NULL)
            g_string_append_printf(body,
                "%s is closed between agents until a person writes in it, "
                "so delegating this again there would be refused. If the "
                "work is still wanted, clawtilla_task_retry with task_id "
                "%s hands it back in a room of its own.\n\n",
                clawt_task_get_stalled_room(task), task_id);
        else
            g_string_append(body,
                "Stalled work can be picked up again -- "
                "re-delegate it with what you now know, or do it "
                "yourself.\n\n");
        break;

    case CLAWT_TASK_CANCELLED:
        g_string_append_printf(body,
            "Task %s was cancelled by %s. You delegated it to '%s': "
            "\"%s\"\n\nWhy: %s\n\nStop waiting on it.\n\n",
            task_id,
            clawt_task_get_cancelled_by(task) != NULL
                ? clawt_task_get_cancelled_by(task) : "somebody",
            assignee_id, clipped != NULL ? clipped : "",
            reason != NULL ? reason : "no reason was recorded");
        break;
    }

best_of_settled:
    /*
     * Which way the report goes next.  The daemon knows whether this
     * task is itself part of a larger one, and the wrong steer is what
     * sent every agent in a chain into the operator's chat once before.
     */
    parent = clawt_task_manager_get(self->tasks,
                                    clawt_task_get_parent_id(task));

    /*
     * Whether a person may be waiting on this outcome: no open parent
     * (the notice tells the delegator to pass it on now), or an open
     * parent that a person -- not an agent -- asked for.
     */
    person_may_wait = parent == NULL || clawt_task_is_finished(parent) ||
        clawt_agent_manager_get(self->agents,
                                clawt_task_get_origin(parent)) == NULL;

    /*
     * Delegated from a turn on work that is somebody else's: the parent
     * is not the receiver's to report on, and told it was, an agent went
     * to finish a task its assignee was still doing (VENTURE #1063).
     */
    if (parent != NULL && !clawt_task_is_finished(parent) &&
        g_strcmp0(clawt_task_get_assignee(parent),
                  clawt_agent_get_id(target)) != 0)
        g_string_append_printf(body,
            "This work is part of task %s, which is '%s''s and is %s: it is "
            "not yours to finish. '%s' has not been told of this outcome. "
            "If it needs it, send it with clawtilla_message_agent and "
            "task_id %s; otherwise end your turn.",
            clawt_task_get_id(parent),
            clawt_task_get_assignee(parent) != NULL
                ? clawt_task_get_assignee(parent) : "nobody",
            clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                               clawt_task_get_state(parent)),
            clawt_task_get_assignee(parent) != NULL
                ? clawt_task_get_assignee(parent) : "nobody",
            clawt_task_get_id(parent));
    else if (parent != NULL && !clawt_task_is_finished(parent))
        g_string_append_printf(body,
            "This work belongs to your own task %s for '%s'. Fold the "
            "outcome in: clawtilla_task_progress to keep yours open, or "
            "clawtilla_task_complete when yours is now done. '%s' is who "
            "is waiting -- do not route this to your operator.",
            clawt_task_get_id(parent),
            clawt_task_get_origin(parent) != NULL
                ? clawt_task_get_origin(parent) : "somebody",
            clawt_task_get_origin(parent) != NULL
                ? clawt_task_get_origin(parent) : "they");
    else
        g_string_append(body,
            "If your operator asked for this, pass the outcome on now "
            "with clawtilla_message_user. If nobody is waiting, end your "
            "turn.");

    g_string_append_printf(body,
        "\n\n[clawtilla] This conversation is room '%s'; pass turn_room: "
        "\"%s\" on any clawtilla tool you call while handling it. This "
        "notice closes the exchange -- nothing you write at the end of "
        "this turn is sent anywhere. If '%s' needs to hear from you, "
        "clawtilla_message_agent starts a fresh exchange.",
        clawt_room_get_id(room), clawt_room_get_id(room), assignee_id);

    message = clawt_message_new(clawt_room_get_id(room),
                                CLAWT_SYSTEM_SENDER, body->str);
    clawt_message_set_task_id(message, task_id);
    clawt_message_set_depth(message, 0);
    clawt_message_set_invites_reply(message, FALSE);
    clawt_message_set_only_for(message, clawt_task_get_origin(task));

    /*
     * The delegation's answer, and so -- when a person may be waiting on
     * it -- not a notice a digest may hold (orchestration.mailbox.
     * digest_seconds): high, like an ask's answer or a fired wait.  A
     * coordinator defaults to a 600 s digest, which would otherwise sit
     * on "person -> chief -> worker -> done" for up to that long.  A
     * settle inside an agent-to-agent chain stays normal and may be
     * folded into a digest with the rest of that chain's news.
     */
    if (person_may_wait)
        clawt_message_set_priority(message, CLAWT_PRIORITY_HIGH);

    if (clawt_daemon_send_or_record(self, message, &error) < 0) {
        g_warning("daemon: task %s settled and its delegator %s could not "
                  "be told: %s", task_id, clawt_task_get_origin(task),
                  error->message);
        return;
    }

    /*
     * The notice is the delegation's answer, so the invite of whatever
     * turn the assignee has running in this room is spent: its sign-off
     * is no longer the result.  Here as well as at the settle sites,
     * because a task can settle from paths that never see the turn --
     * a cancel, an orphaning -- and an unspent invite there routes one
     * sign-off nobody needs.
     */
    assignee = clawt_agent_manager_get(self->agents, assignee_id);

    if (assignee != NULL)
        clawt_agent_close_turn_exchange(assignee,
                                        clawt_room_get_id(room));
}

/*
 * ClawtTaskManager::task-amended: an assignee's report replaced the
 * result a turn ending had inferred (VENTURE #194).
 *
 * Not a settle, so none of on_task_changed()'s settle work runs again --
 * the tree, the blockers and the triggers were released when the task
 * first finished, and releasing them twice is the bug that rule exists
 * to prevent.  What a delegator needs is the correction: a notice that
 * the result it was given has been replaced, an event for the clients
 * and pods, and the VENTURE mirror told the task's record changed.
 */
static void
on_task_amended(ClawtTaskManager *manager,
                const gchar      *task_id,
                const gchar      *by,
                gpointer          user_data)
{
    ClawtDaemon *self = user_data;
    ClawtTask *task;
    g_autoptr(ClawtEvent) event = NULL;

    (void)manager;

    task = clawt_task_manager_get(self->tasks, task_id);

    if (task == NULL)
        return;

    event = clawt_event_new("task.amended", task_id);
    clawt_event_set_detail(event, "agent", clawt_task_get_assignee(task));
    if (by != NULL)
        clawt_event_set_detail(event, "by", by);
    clawt_event_bus_publish(self->bus, event);

    send_settle_notice(self, task, clawt_task_get_state(task), by);

    if (self->venture_mirror != NULL && self->task_store != NULL &&
        clawt_task_store_get_mirror(self->task_store))
        clawt_venture_mirror_kick(self->venture_mirror);
}

static void
on_task_changed(ClawtTaskManager *manager,
                const gchar      *task_id,
                gint              state,
                gpointer          user_data)
{
    ClawtDaemon *self = user_data;
    ClawtTask *task;
    ClawtAgentConfig *config;
    g_autoptr(ClawtNotification) notification = NULL;
    g_autofree gchar *summary = NULL;
    ClawtRoutineNotify notify = CLAWT_ROUTINE_NOTIFY_FULL;

    (void)manager;

    task = clawt_task_manager_get(self->tasks, task_id);

    /*
     * An open task is half of what makes an agent waiting on the roster
     * (#198/#306): its holder, and whoever held it before, are read
     * again.  In-memory, and declined when nothing a row draws moved.
     */
    clawt_daemon_activity_task_changed(self, task_id);

    /*
     * A finished task's checkout gives back its build output and its
     * submodules, on a worker (VENTURE #430).  Never pending, running or
     * in review: none of those is finished.
     */
    if (clawt_task_state_is_finished((ClawtTaskState)state))
        clawt_daemon_tasks_checkout_finished(self, task_id);

    /*
     * A finished task has no review left to answer, however it finished:
     * its assignee reporting an inferred result done (VENTURE #491), a
     * cancel, a failure.  A verdict withdraws the decision itself.
     */
    if (clawt_task_state_is_finished((ClawtTaskState)state))
        clawt_daemon_tasks_withdraw_review(self, task_id);

    {
        g_autoptr(ClawtEvent) event = clawt_event_new("task.changed",
                                                      task_id);
        const gchar *nick = clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE, state);

        clawt_event_set_detail(event, "state",
                               nick != NULL ? nick : "unknown");

        /*
         * The assignee goes with it, and it is load-bearing rather than
         * decoration: the pod module resolves an event's agent from this
         * detail for any kind that is not `agent.*` or `message`, and
         * that is what a pod's scope is matched against. Without it
         * `Clawtilla.New("researcher")` would hear every task in the
         * fleet change state, which is precisely what naming an agent in
         * the constructor asks not to happen.
         */
        if (task != NULL)
            clawt_event_set_detail(event, "agent",
                                   clawt_task_get_assignee(task));

        /* who a blocked task waits on, for a rule to tell them */
        if (task != NULL && clawt_task_get_waiting_on(task) != NULL) {
            clawt_event_set_detail(event, "waiting_on",
                                   clawt_task_get_waiting_on(task));
            if (clawt_task_get_question(task) != NULL)
                clawt_event_set_detail(event, "question",
                                       clawt_task_get_question(task));
        }

        clawt_event_bus_publish(self->bus, event);
    }

    /*
     * Every terminal transition tells the delegator, not only the happy
     * one.  A failure is the notice most worth having -- "the agent
     * handling this stopped" is exactly what a delegator cannot learn
     * by waiting -- and a settle is one-shot, so this cannot repeat:
     * every terminal setter refuses a task that is already finished.
     */
    if (task != NULL)
        clawt_daemon_best_of_on_changed(self, task);

    /* a skill test's run, checked against its expectations */
    if (task != NULL && clawt_task_is_finished(task))
        clawt_daemon_skill_tests_settled(self, task);

    /* a rehearsal's work, settled: its report written (VENTURE #148) */
    if (task != NULL && clawt_task_is_finished(task))
        clawt_daemon_rehearsal_settled(self, task);

    if (task == NULL || clawt_task_is_finished(task))
        clawt_daemon_task_scope_sweep(self);

    if (task != NULL && clawt_task_is_finished(task)) {
        /* a trigger's run gives its max_pending slot back */
        clawt_daemon_triggers_task_settled(self, task);
        /*
         * The tree renews first: see clawt_daemon_tree_settled() for why the
         * order is what keeps a delegator's owed follow-up from being
         * refused.
         */
        clawt_daemon_tree_settled(self, task);
        send_settle_notice(self, task, state, NULL);

        /* What was waiting for it: released, or told why it still waits. */
        clawt_daemon_tasks_blocker_settled(self, task);
    }

    if (!clawt_task_state_is_success(state))
        return;

    if (task == NULL)
        return;

    summarise_finished_work(self, task);

    if (self->notifier == NULL && self->notify_sink == NULL)
        return;

    config = clawt_config_get_agent(self->config,
                                    clawt_task_get_assignee(task));

    /*
     * A routine's run says how much of its result is sent
     * (`notify_result`, VENTURE #246): all of it, the gist, or nothing.
     */
    {
        const ClawtUsageOrigin *origin =
            clawt_daemon_task_run_source(self, clawt_task_get_id(task));
        ClawtRoutine *routine = (origin != NULL &&
                                 origin->kind == CLAWT_USAGE_ORIGIN_ROUTINE)
            ? routine_by_id(self, origin->id) : NULL;
        gint value = CLAWT_ROUTINE_NOTIFY_FULL;

        if (routine != NULL)
            clawt_enum_from_nick(CLAWT_TYPE_ROUTINE_NOTIFY,
                                 clawt_routine_get_string(routine,
                                                          "notify_result"),
                                 &value);

        if (value == CLAWT_ROUTINE_NOTIFY_NONE)
            return;

        notify = (ClawtRoutineNotify)value;
    }

    summary = clawt_notify_summarize(clawt_task_get_result(task), 0);

    /*
     * The gist as the title, the whole result as the body (VENTURE
     * #223).  The 140-character summary used to be the body, so a
     * routine's report reached a phone cut wherever 140 fell, with the
     * rest nowhere; every backend keeps a body.
     */
    notification = clawt_notification_new(
        CLAWT_NOTIFY_EVENTS_DONE, clawt_task_get_assignee(task),
        config != NULL ? clawt_agent_config_get_string(config, "name") : NULL,
        summary != NULL && *summary != '\0' ? summary : "finished a task",
        notify == CLAWT_ROUTINE_NOTIFY_SUMMARY ? NULL
                                               : clawt_task_get_result(task));

    clawt_daemon_notify(self, notification);
}

/*
 * Whether a room is the private conversation between an agent and the
 * person running it.
 *
 * Every room has the human as an implicit member, so membership cannot
 * answer this -- by that test every message an agent ever sent would be
 * worth a buzz. A direct room is `dm:<a>:<b>` with the pair sorted, so
 * the question is whether one half of it is the operator.
 */
static gboolean
is_operator_room(const gchar *room_id)
{
    g_auto(GStrv) parts = NULL;

    if (room_id == NULL || !g_str_has_prefix(room_id, "dm:"))
        return FALSE;

    parts = g_strsplit(room_id + 3, ":", 2);

    return g_strcmp0(parts[0], "user") == 0 ||
           g_strcmp0(parts[1], "user") == 0;
}

/*
 * An agent said something to its operator.
 *
 * This is the one that matters. `clawtilla_message_user` is the only way
 * an agent can reach a person, and until now it put the message
 * somewhere they would see it *if they looked* -- so an agent that asked
 * a question and waited was an agent that had silently stopped.
 */
static void
notify_user_message(ClawtDaemon *self, const gchar *from, const gchar *body,
                    const gchar *room_id)
{
    ClawtAgentConfig *config;
    g_autoptr(ClawtNotification) notification = NULL;
    g_autofree gchar *summary = NULL;

    if ((self->notifier == NULL && self->notify_sink == NULL) || from == NULL)
        return;

    config = clawt_config_get_agent(self->config, from);
    summary = clawt_notify_summarize(body, 0);

    /* The gist as the title, and the message whole (VENTURE #223). */
    notification = clawt_notification_new(
        CLAWT_NOTIFY_EVENTS_QUESTION, from,
        config != NULL ? clawt_agent_config_get_string(config, "name") : NULL,
        summary, body);

    notification->room_id = g_strdup(room_id);

    clawt_daemon_notify(self, notification);
}

/*
 * An agent's typing indicator becomes an agent.typing event.
 *
 * libreclaw raises it for the whole turn -- from the moment the message
 * is picked up to the moment the reply is posted -- so it is what tells
 * a client the difference between an agent that is working and one that
 * is never going to answer.  Not persisted: it describes right now, and
 * a client that connects late learns the state from the next transition.
 */
/*
 * One step of an agent's running turn.
 *
 * A thin forward on purpose: everything the daemon does with a step is
 * in daemon-step.c, so there is one place to read when asking what a
 * step can reach -- and the answer is the event bus and a bounded
 * per-room list, never the router.
 */
static void
on_link_step(ClawtLinkServer *server,
             ClawtTurnStep   *step,
             gpointer         user_data)
{
    ClawtDaemon *self = user_data;

    (void)server;

    clawt_daemon_note_step(self, step);

    /* The turn takes a steer by now: see clawt_mailbox_router_turn_acts(). */
    if (self->router != NULL)
        clawt_mailbox_router_turn_acts(self->router,
                                       clawt_turn_step_get_agent_id(step));
}

static void turn_was_capped(ClawtDaemon *self, ClawtAgent *agent,
                            const gchar *room_id);

/*
 * The task @agent's turn in @room_id is work on, or NULL.
 *
 * Only its assignee starts a task.  A turn is also about a task when it
 * answers a notice to its delegator, or a brief its agent was handed just
 * before the task went to somebody else (VENTURE #1033).
 */
static const gchar *
task_worked_on(ClawtDaemon *self, ClawtAgent *agent, const gchar *room_id)
{
    const gchar *task_id = clawt_agent_get_turn_task_id_in(agent, room_id);
    ClawtTask *task = (task_id != NULL)
        ? clawt_task_manager_get(self->tasks, task_id) : NULL;

    return (task != NULL && g_strcmp0(clawt_task_get_assignee(task),
                                      clawt_agent_get_id(agent)) == 0)
        ? task_id : NULL;
}

static void
on_link_typing(ClawtLinkServer *server,
               const gchar     *agent_id,
               const gchar     *room_id,
               gboolean         typing,
               gpointer         user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent;
    ClawtEvent *event;
    ClawtTypingEdge edge = CLAWT_TYPING_EDGE_NONE;

    (void)server;

    if (agent_id == NULL)
        return;

    agent = clawt_agent_manager_get(self->agents, agent_id);

    /*
     * Only a room the agent may act in (VENTURE #117).  The frame's
     * room_id is whatever the link client wrote, and a confined agent
     * holds the link token.  Taken as given, a frame naming another
     * agent's room started that room's turn budget -- whose expiry
     * stalls a two-member room -- and made clawt_agent_is_typing_in()
     * TRUE for it, which is the check call_room() trusts a tool's
     * turn_room by.  Dropped before anything is recorded or published.
     *
     * A FALSE for a room the agent is already typing in is let through
     * whatever the membership says now: the agent may have been
     * removed from the room mid-turn, and refusing the settle would
     * leave that turn and its budget open for good.
     */
    if (agent != NULL && room_id != NULL &&
        !clawt_daemon_agent_may_type_in_room(self, agent_id, room_id) &&
        !(!typing && clawt_agent_is_typing_in(agent, room_id))) {
        g_message("link: agent '%s' sent a typing frame for room '%s', "
                  "which it is not in; ignored", agent_id, room_id);
        return;
    }

    /*
     * A turn starting in this room ends the wait for the last one's
     * reply (VENTURE #194): a part still held from it is that turn's
     * answer, and is settled now, against the turn it belongs to.
     *
     * Only on the room's edge, read before clawt_agent_note_typing()
     * below records it: libreclaw refreshes typing=true every 25 s, and
     * reading a refresh as a new turn forgot the steps a long turn had
     * streamed so far, so its earlier parts matched nothing and the
     * first of them settled the task -- the bug this is here to fix.
     */
    if (typing && room_id != NULL &&
        (agent == NULL || !clawt_agent_is_typing_in(agent, room_id)))
        clawt_daemon_reply_parts_turn_began(self, agent_id, room_id);

    /*
     * A turn ending in this room: the commits it made in its task's
     * checkout are recorded (VENTURE #366), on a worker.  Read here,
     * before clawt_agent_note_typing() below settles the room, because
     * the turn's start -- the window a commit is judged by -- is gone
     * once it has.
     */
    if (!typing && agent != NULL && room_id != NULL &&
        clawt_agent_is_typing_in(agent, room_id))
        clawt_daemon_provenance_turn_ending(self, agent, room_id);

    /*
     * Which begins this room's turn if the room was not already typing,
     * and reports whether the *agent* went from idle to busy or back.
     *
     * The indicator is a level and not an edge.  libreclaw holds it up
     * for the whole of a turn and refreshes it every 25 seconds, and an
     * agent in three rooms raises three of them independently -- so the
     * frame on its own says "a turn is running somewhere", never "a turn
     * is starting here".  Reading it as the latter is what reset the
     * turn state mid-turn every 25 seconds.
     *
     * The room's edge starts a turn; the agent's edge is what the
     * watchdogs below take, because they hold one number per agent.
     */
    if (agent != NULL)
        edge = clawt_agent_note_typing(agent, room_id, typing);

    /*
     * Recorded on the agent as well as published, so a client that
     * connects while a turn is already running is not left thinking
     * the agent is idle until the next transition.
     *
     * From the set rather than from the frame: a FALSE from one room
     * while another is still going does not make the agent idle, and
     * busy is what stops a message arriving mid-turn from being taken
     * as a task's result.
     */
    if (agent != NULL)
        clawt_agent_set_activity(agent,
                                 clawt_agent_get_typing_rooms(agent) > 0,
                                 NULL);

    /*
     * The agent's edge is the one that moves it between working and
     * waiting or idle; a frame that changed nothing is not looked at.
     */
    if (agent != NULL && (edge & CLAWT_TYPING_EDGE_AGENT) != 0)
        clawt_daemon_activity_refresh(self, agent_id);

    /*
     * A turn is starting, which is the moment that decides how far the
     * message being answered had come. Every message this turn sends
     * counts from there.
     */
    if (agent != NULL && typing) {
        /*
         * And if that turn is a delegated task, it is now running.
         *
         * This is the only moment anybody actually knows: creating a
         * task says work was handed out, and delivering it says the
         * message reached a mailbox, but neither says the assignee
         * looked at it -- an agent that is stopped has a full mailbox
         * and does nothing.  clawtilla_delegate therefore left every
         * task it created reading `pending` from creation until it went
         * straight to `completed`, and a delegator reading that as
         * "nobody picked it up" delegates the work again.  The tool
         * output had to carry a paragraph apologising for the column.
         *
         * A no-op for a task already running, so the operator and
         * routine paths that start theirs at delivery are unaffected.
         *
         * On the room's rising edge the journal entry also names the
         * turn (VENTURE #149), and the task's checkout is told which
         * turn its next commit belongs to.  Only on the edge: libreclaw
         * repeats the same TRUE every 25 seconds, and a journal row per
         * keepalive is a history nobody can read.
         */
        if (self->tasks != NULL && (edge & CLAWT_TYPING_EDGE_ROOM) != 0) {
            clawt_task_manager_start_in_turn(
                self->tasks, task_worked_on(self, agent, room_id),
                clawt_agent_get_turn_id_in(agent, room_id));
            clawt_daemon_provenance_turn_began(self, agent, room_id);
            /* a rehearsal's copy: its turn limit (VENTURE #148) */
            clawt_daemon_rehearsal_turn_began(self,
                                              clawt_agent_get_id(agent));
        } else if (self->tasks != NULL) {
            clawt_task_manager_start(self->tasks,
                                     task_worked_on(self, agent, room_id));
        }
    }

    /*
     * And the budgets that end a turn nothing else would.  Both edges of
     * the same frame: this is the only place the daemon is told a turn
     * began or ended, so it is the only place either can be started or
     * stopped from.
     *
     * On the edge, not on the frame, and the begin half is why the
     * watchdog was never seen to fire.  clawt_turn_watch_begin()
     * installs a *fresh* deadline, so a refresh every 25 seconds moved
     * it every 25 seconds: `runtime.turn_timeout_seconds` and
     * `rooms.turn_timeout_seconds` could not be reached by any turn
     * that ran longer than the refresh interval, which is every turn
     * they were written for.  A keepalive is a timer firing, not a sign
     * of life -- clawt_daemon_turn_activity() is what an agent doing
     * something actually calls.
     *
     * And the settle half: this takes no room, so a FALSE from one room
     * ended the watch while another was still mid-turn, and the next
     * frame from that one looked like a fresh turn.
     */
    if (typing && (edge & CLAWT_TYPING_EDGE_AGENT) != 0)
        clawt_daemon_turn_begin(self, agent_id, room_id);
    else if (!typing && (edge & CLAWT_TYPING_EDGE_AGENT) != 0)
        clawt_daemon_turn_settle(self, agent_id);

    /*
     * And the room half, on the room's own edge.
     *
     * These used to hang off the agent edge above, so a second room
     * opening while the agent was already busy registered nothing: no
     * budget, no holder, and `rooms.turn_timeout_seconds` unreachable
     * for every room but the first.  The agent settle still releases
     * every room the agent held, since a stopped agent holds none.
     */
    if (typing && (edge & CLAWT_TYPING_EDGE_ROOM) != 0)
        clawt_daemon_turn_begin_room(self, agent_id, room_id);
    else if (!typing && (edge & CLAWT_TYPING_EDGE_ROOM) != 0) {
        clawt_daemon_turn_settle_room(self, agent_id, room_id);
        clawt_daemon_task_scope_sweep(self);

        /*
         * And whatever was held for this room while its turn ran --
         * results, and what was said about another task -- handed over
         * now (the router's result_is_held()).  Without this drain they would wait for
         * the next unrelated delivery to come along.
         */
        if (self->router != NULL)
            clawt_mailbox_router_drain(self->router, agent_id);
    }

    /*
     * And the moment that decides whether the last frame is worth
     * taking.  Only a turn that actually went near the screen settles
     * one -- a one-word reply must not end with a fresh picture of an
     * idle desktop, grabbed down the connection the agent works over.
     */
    if (agent != NULL && !typing && self->observer != NULL)
        clawt_observer_settle_turn(self->observer, agent_id);

    event = clawt_event_new("agent.typing", agent_id);
    clawt_event_set_detail(event, "typing", typing ? "true" : "false");

    /*
     * Who the turn is for travels with it, because that is the part a
     * client cannot work out: an agent busy for three minutes on a
     * peer's question looks exactly like one busy on yours.
     */
    if (agent != NULL && clawt_agent_get_activity_peer(agent) != NULL)
        clawt_event_set_detail(event, "peer",
                               clawt_agent_get_activity_peer(agent));

    if (room_id != NULL)
        clawt_event_set_detail(event, "room", room_id);

    clawt_event_bus_publish(self->bus, event);
    clawt_event_free(event);

    /*
     * And a turn that ended with no answer because a Stop hook refused
     * every draft says so (VENTURE #975).  Last, where the reply would
     * have come, and on the room's own edge: a frame repeated for a room
     * whose turn is already over tells nobody a second time.
     */
    if (agent != NULL && room_id != NULL && !typing &&
        (edge & CLAWT_TYPING_EDGE_ROOM) != 0) {
        ClawtLink *link = clawt_agent_get_link(agent);

        if (link != NULL &&
            g_strcmp0(clawt_link_get_turn_ended(link),
                      CLAWT_LINK_ENDED_STOP_HOOK_CAPPED) == 0)
            turn_was_capped(self, agent, room_id);
    }

    if (agent != NULL && room_id != NULL && !typing &&
        (edge & CLAWT_TYPING_EDGE_ROOM) != 0)
        clawt_daemon_calls_turn_over(self, agent_id, room_id);
}

/*
 * `failover` and `failover_message` on an agent's object, while it runs
 * on one of its fallbacks.  One function for every reply that describes
 * an agent -- agent.list and usage.summary -- because the Fleet page read
 * the second and a copy of this block written for it would be the place
 * the two drift.
 */
void
clawt_daemon_add_failover_members(
	JsonBuilder *builder,
	ClawtAgent  *agent
){
	JsonObject *failover = clawt_agent_get_failover(agent);
	ClawtAgentConfig *config;
	g_autofree gchar *line = NULL;
	JsonNode *node;

	if (failover == NULL)
		return;

	config = clawt_agent_get_config(agent);
	line = clawt_failover_describe(
		(config != NULL && clawt_agent_config_get_string(config, "name") != NULL)
			? clawt_agent_config_get_string(config, "name")
			: clawt_agent_get_id(agent),
		failover);

	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, failover);
	json_builder_set_member_name(builder, "failover");
	json_builder_add_value(builder, node);

	json_builder_set_member_name(builder, "failover_message");
	json_builder_add_string_value(builder, line);
}

/* When the task-source table is swept of tasks that have finished. */
#define TASK_SOURCE_PRUNE_AT (1024)

/* The #ClawtTaskSourcesLiveFunc the sweep asks: known, and not finished. */
static gboolean
task_source_is_live(
	const gchar *task_id,
	gboolean    *known,
	gpointer     user_data
){
	ClawtDaemon *self = user_data;
	ClawtTask *task = (self->tasks != NULL)
		? clawt_task_manager_get(self->tasks, task_id) : NULL;

	*known = (task != NULL);

	return task != NULL && !clawt_task_is_finished(task);
}

void
clawt_daemon_note_task_source(
	ClawtDaemon          *self,
	const gchar          *task_id,
	ClawtUsageOriginKind  kind,
	const gchar          *id
){
	if (self->task_sources == NULL || task_id == NULL || id == NULL)
		return;

	/*
	 * A routine on a five-minute schedule adds an entry every five
	 * minutes for as long as the daemon runs.  A finished task's turns
	 * have all been drained by the time a thousand more runs have
	 * started, so those entries go; one this daemon never knew -- from
	 * before a restart -- stays for a week, because a turn about it can
	 * still arrive from a mailbox that outlived the last daemon.
	 */
	if (clawt_task_sources_get_count(self->task_sources) >= TASK_SOURCE_PRUNE_AT)
		clawt_task_sources_prune(self->task_sources, task_source_is_live,
					 self, g_get_real_time() / G_USEC_PER_SEC);

	clawt_task_sources_note(self->task_sources, task_id, kind, id);
}

/* How far up a delegation chain to look for the run that began it. */
#define TASK_SOURCE_MAX_DEPTH (32)

/*
 * The routine or trigger run whose tree @task_id belongs to, or NULL.
 *
 * Up the parent chain, because a routine that delegates is still the
 * routine's bill: the assignee's turns carry the child task, and only
 * its root was created by the run.  Bounded, since a parent link is
 * data and a cycle in it must not hang the reply path.
 *
 * A hit found through an ancestor is recorded against @task_id too.
 * The parent chain lives in the task manager, which a restart empties,
 * while the child's turns can outlive it in a mailbox: recorded now,
 * the child is still charged to the run after the chain is gone.
 */
static const ClawtUsageOrigin *
task_source(
	ClawtDaemon *self,
	const gchar *task_id
){
	const gchar *cursor = task_id;
	guint depth;

	if (self->task_sources == NULL)
		return NULL;

	for (depth = 0; cursor != NULL && depth < TASK_SOURCE_MAX_DEPTH; depth++) {
		const ClawtUsageOrigin *source;
		ClawtTask *task;

		source = clawt_task_sources_lookup(self->task_sources, cursor);
		if (source != NULL) {
			if (depth > 0 &&
				clawt_task_sources_note(self->task_sources, task_id,
							source->kind, source->id))
				return clawt_task_sources_lookup(self->task_sources,
								 task_id);
			return source;
		}

		task = (self->tasks != NULL)
			? clawt_task_manager_get(self->tasks, cursor) : NULL;
		cursor = (task != NULL) ? clawt_task_get_parent_id(task) : NULL;
	}

	return NULL;
}

/*
 * What started one turn, for the usage ledger.
 *
 * The turn is looked up by the room libreclaw recorded it in, and only
 * there: an agent runs a turn per room, and the fold the other getters
 * fall back to would hand this turn whichever room's description was
 * written last.
 */
/*
 * A turn, as the agent described it while it ran: what
 * clawt_agent_describe_turn_in() and clawt_agent_get_turn_id_in() said.
 * Taken when a reply arrives, so a drain that lands later still tags the
 * turn that replied and not one that has started since (VENTURE #361).
 */
typedef struct {
	gchar *sender;
	gchar *task_id;
	gchar *model;
	gchar *turn;
	gint64 began_at;           /* unix seconds, 0 when not known */
} TurnSnapshot;

/* The origin of one turn in @room, from a description of it. */
static ClawtUsageOrigin *
usage_origin_described(
	ClawtDaemon        *self,
	const gchar        *agent_id,
	const gchar        *channel,
	const TurnSnapshot *turn_state
){
	ClawtAgentConfig *config = clawt_config_get_agent(self->config, agent_id);
	const ClawtUsageOrigin *source;
	ClawtUsageOrigin *origin;
	const gchar *sender = turn_state->sender;
	const gchar *task_id = turn_state->task_id;
	const gchar *model = turn_state->model;
	const gchar *id = NULL;
	ClawtUsageOriginKind kind;

	source = task_source(self, task_id);
	kind = clawt_usage_origin_classify(
		sender,
		sender != NULL && clawt_agent_manager_get(self->agents, sender) != NULL,
		task_id,
		(source != NULL && source->kind == CLAWT_USAGE_ORIGIN_ROUTINE)
			? source->id : NULL,
		(source != NULL && source->kind == CLAWT_USAGE_ORIGIN_TRIGGER)
			? source->id : NULL,
		channel, &id);

	/*
	 * A rehearsal's copy is charged to the rehearsal, rehearsal:<id>,
	 * whoever delivered the turn (VENTURE #148): its spend shows in the
	 * fleet's spending and belongs to nothing real.
	 */
	if (clawt_daemon_rehearsal_of(self, agent_id) != NULL) {
		kind = CLAWT_USAGE_ORIGIN_REHEARSAL;
		id = clawt_daemon_rehearsal_of(self, agent_id);
	}

	origin = clawt_usage_origin_new(kind, id);
	origin->sender = g_strdup(sender);
	origin->task_id = g_strdup(task_id);
	origin->model = g_strdup(model);
	origin->turn = g_strdup(turn_state->turn);
	if (config != NULL)
		origin->provider = g_strdup(
			clawt_agent_config_get_string(config, "model.provider"));

	if (task_id != NULL && self->tasks != NULL) {
		ClawtTask *task = clawt_task_manager_get(self->tasks, task_id);

		if (task != NULL)
			origin->tags = g_strdupv(
				(gchar **)clawt_task_get_tags(task));
	}

	return origin;
}

/* What @agent_id says, now, about its turn in @room. */
static void
turn_snapshot_take(
	ClawtDaemon  *self,
	const gchar  *agent_id,
	const gchar  *room,
	TurnSnapshot *out
){
	ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);
	const gchar *sender = NULL;
	const gchar *task_id = NULL;
	const gchar *model = NULL;

	memset(out, 0, sizeof(*out));
	if (agent == NULL || room == NULL)
		return;

	clawt_agent_describe_turn_in(agent, room, &sender, &task_id, &model);
	out->sender = g_strdup(sender);
	out->task_id = g_strdup(task_id);
	out->model = g_strdup(model);
	out->turn = g_strdup(clawt_agent_get_turn_id_in(agent, room));
	out->began_at = clawt_agent_get_turn_began_in(agent, room) /
	                G_USEC_PER_SEC;
}

static void
turn_snapshot_clear(
	TurnSnapshot *snapshot
){
	g_clear_pointer(&snapshot->sender, g_free);
	g_clear_pointer(&snapshot->task_id, g_free);
	g_clear_pointer(&snapshot->model, g_free);
	g_clear_pointer(&snapshot->turn, g_free);
}

ClawtUsageOrigin *
clawt_daemon_usage_origin(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *room,
	const gchar *channel
){
	TurnSnapshot now;
	ClawtUsageOrigin *origin;

	turn_snapshot_take(self, agent_id, room, &now);
	origin = usage_origin_described(self, agent_id, channel, &now);
	turn_snapshot_clear(&now);

	return origin;
}

/*
 * A turn that replied: whose task it was, and when.  Kept after the reply
 * because what the turn cost is a row libreclaw may write a moment later,
 * and the row says only which room and when the turn ended (VENTURE #1034).
 */
typedef struct {
	gchar        *room_id;
	gchar        *task_id;
	TurnSnapshot  turn;        /* the turn, as it was at the reply */
	gint64        began_at;    /* unix seconds, 0 when not known */
	gint64        replied_at;  /* unix seconds, as libreclaw's rows are */
	gboolean      paid;        /* a row has been found for it */
} RepliedTurn;

/* An agent's last turns that replied, and the look for a row still owed. */
typedef struct {
	ClawtDaemon *daemon;       /* unowned: it owns this */
	gchar       *agent_id;
	GQueue       turns;        /* RepliedTurn references, oldest first */
	GSource     *again;        /* owned: the next look, or NULL */
	guint        looks;        /* since the last reply */
} TurnReplies;

/* How many turns are remembered for an agent; a row is late by moments. */
#define REPLIED_TURNS_MAX (64)

static void
replied_turn_clear(
	gpointer data
){
	RepliedTurn *turn = data;

	g_free(turn->room_id);
	g_free(turn->task_id);
	turn_snapshot_clear(&turn->turn);
}

static void
replied_turn_unref(
	gpointer data
){
	g_rc_box_release_full(data, replied_turn_clear);
}

static void
turn_replies_free(
	gpointer data
){
	TurnReplies *replies = data;

	if (replies->again != NULL) {
		g_source_destroy(replies->again);
		g_source_unref(replies->again);
	}
	g_queue_clear_full(&replies->turns, replied_turn_unref);
	g_free(replies->agent_id);
	g_free(replies);
}

static TurnReplies *
turn_replies_of(
	ClawtDaemon *self,
	const gchar *agent_id
){
	return self->turn_replies != NULL
		? g_hash_table_lookup(self->turn_replies, agent_id) : NULL;
}

/* Now, in the seconds libreclaw dates a row in; a test may move it. */
static gint64
usage_now(
	ClawtDaemon *self
){
	return g_get_real_time() / G_USEC_PER_SEC + self->usage_clock_skew;
}

/*
 * Remembers the turn that has just replied.  A turn that speaks in parts
 * is one turn, dated from its last part.
 *
 * Returns: (transfer full): the turn
 */
static RepliedTurn *
turn_replies_note(
	ClawtDaemon *self,
	const gchar *agent_id,
	const gchar *task_id,
	const gchar *turn_id,
	const gchar *room_id
){
	TurnReplies *replies = turn_replies_of(self, agent_id);
	gint64 now = usage_now(self);
	RepliedTurn *turn = NULL;
	GList *l;

	if (replies == NULL) {
		if (self->turn_replies == NULL)
			self->turn_replies = g_hash_table_new_full(
				g_str_hash, g_str_equal, NULL, turn_replies_free);
		replies = g_new0(TurnReplies, 1);
		replies->daemon = self;
		replies->agent_id = g_strdup(agent_id);
		g_queue_init(&replies->turns);
		g_hash_table_insert(self->turn_replies, replies->agent_id, replies);
	}
	replies->looks = 0;

	for (l = replies->turns.tail; turn_id != NULL && l != NULL; l = l->prev) {
		RepliedTurn *known = l->data;

		if (g_strcmp0(known->turn.turn, turn_id) == 0 &&
		    g_strcmp0(known->room_id, room_id) == 0) {
			turn = known;
			g_queue_delete_link(&replies->turns, l);
			break;
		}
	}

	/*
	 * The clock has been set back, so the turns before say they are yet
	 * to come and any row from now on would fit them.  Forgotten: a row
	 * one of them is still owed goes to this turn, as it once did.
	 */
	if (!g_queue_is_empty(&replies->turns) &&
	    ((RepliedTurn *)replies->turns.tail->data)->replied_at > now)
		g_queue_clear_full(&replies->turns, replied_turn_unref);

	if (turn == NULL) {
		turn = g_rc_box_new0(RepliedTurn);
		turn->room_id = g_strdup(room_id);
		turn_snapshot_take(self, agent_id, room_id, &turn->turn);
		if (turn->turn.turn == NULL)
			turn->turn.turn = g_strdup(turn_id);
		turn->began_at = turn->turn.began_at;
	}
	if (task_id != NULL) {
		g_free(turn->task_id);
		turn->task_id = g_strdup(task_id);
	}
	turn->replied_at = now;
	if (turn->began_at > now)
		turn->began_at = 0;
	g_queue_push_tail(&replies->turns, turn);

	while (g_queue_get_length(&replies->turns) > REPLIED_TURNS_MAX)
		replied_turn_unref(g_queue_pop_head(&replies->turns));

	return g_rc_box_acquire(turn);
}

/* What one turn is charged by one drain. */
typedef struct {
	RepliedTurn *turn;         /* a reference */
	gint64       cost_micros;
} TurnBill;

static void
turn_bill_free(
	gpointer data
){
	TurnBill *bill = data;

	replied_turn_unref(bill->turn);
	g_free(bill);
}

/*
 * One drain, from the reply that asked for it to where it lands (VENTURE
 * #361).  The daemon is held weakly: a drain landing after the daemon has
 * gone charges nothing.
 */
typedef struct {
	GWeakRef     daemon;
	gchar       *agent_id;
	RepliedTurn *turn;         /* the turn that replied: a reference */
	GPtrArray   *bills;        /* TurnBill, filled as it lands */
} TurnCharge;

static void
turn_charge_free(
	gpointer data
){
	TurnCharge *charge = data;

	g_weak_ref_clear(&charge->daemon);
	g_free(charge->agent_id);
	replied_turn_unref(charge->turn);
	g_ptr_array_unref(charge->bills);
	g_free(charge);
}

/*
 * The turn a row is, by the room it was recorded in and when it ended.
 *
 * A turn ends before its reply is sent, so the row is the first turn to
 * have replied there since it ended -- one with no row yet before one that
 * has, for two in a second.  When none has, it is the turn that room is on
 * now, whose reply is still to come.  A row whose room says nothing (a
 * subagent's) is the replying turn's, as every row once was.
 *
 * And never a turn that began after it was recorded: a turn may write more
 * than one row, and the second, late, is the turn's before.  In the very
 * second a turn began it is the one before's too, if that one had not
 * replied earlier: a room has one turn at a time, and none is that short.
 *
 * Returns: (transfer full): the turn
 */
static RepliedTurn *
turn_of_row(
	ClawtDaemon *self,
	TurnCharge  *charge,
	const gchar *room,
	gint64       recorded_at
){
	TurnReplies *replies = turn_replies_of(self, charge->agent_id);
	RepliedTurn *paid = NULL;
	RepliedTurn *latest = NULL;
	RepliedTurn *turn;
	guint i;
	GList *l;

	if (room == NULL)
		return g_rc_box_acquire(charge->turn);

	for (l = replies != NULL ? replies->turns.head : NULL; l != NULL;
	     l = l->next) {
		RepliedTurn *known = l->data;

		if (g_strcmp0(known->room_id, room) != 0)
			continue;
		if (latest != NULL && known->began_at != 0 &&
		    (known->began_at > recorded_at ||
		     (known->began_at == recorded_at && paid != NULL)))
			return g_rc_box_acquire(paid != NULL ? paid : latest);
		latest = known;
		if (known->replied_at < recorded_at)
			continue;
		if (!known->paid)
			return g_rc_box_acquire(known);
		if (paid == NULL)
			paid = known;
	}
	if (paid != NULL)
		return g_rc_box_acquire(paid);

	turn = g_rc_box_new0(RepliedTurn);
	turn->room_id = g_strdup(room);
	turn_snapshot_take(self, charge->agent_id, room, &turn->turn);
	turn->task_id = g_strdup(turn->turn.task_id);

	if (turn->turn.turn == NULL ||
	    (latest != NULL && turn->turn.began_at > recorded_at &&
	     turn->turn.began_at <= usage_now(self)) ||
	    (latest != NULL &&
	     g_strcmp0(latest->turn.turn, turn->turn.turn) == 0)) {
		replied_turn_unref(turn);
		return g_rc_box_acquire(latest != NULL ? latest : charge->turn);
	}

	/* The same turn twice in one drain is one bill. */
	for (i = 0; i < charge->bills->len; i++) {
		TurnBill *bill = g_ptr_array_index(charge->bills, i);

		if (g_strcmp0(bill->turn->turn.turn, turn->turn.turn) == 0) {
			replied_turn_unref(turn);
			return g_rc_box_acquire(bill->turn);
		}
	}

	return turn;
}

/*
 * The #ClawtUsageRowFunc for a drain: puts the row on its turn's bill, and
 * describes it as that turn was.  One charged to the replying turn though
 * recorded in another room is described as that room is now.
 */
static ClawtUsageOrigin *
bill_row(
	const gchar *agent_id,
	const gchar *room,
	const gchar *channel,
	gint64       recorded_at,
	gint64       cost_micros,
	gpointer     user_data
){
	TurnCharge *charge = user_data;
	g_autoptr(ClawtDaemon) self = g_weak_ref_get(&charge->daemon);
	RepliedTurn *turn;
	TurnBill *bill = NULL;
	guint i;

	if (self == NULL)
		return NULL;

	turn = turn_of_row(self, charge, room, recorded_at);
	turn->paid = TRUE;

	for (i = 0; i < charge->bills->len && bill == NULL; i++) {
		TurnBill *open = g_ptr_array_index(charge->bills, i);

		if (open->turn == turn)
			bill = open;
	}
	if (bill == NULL) {
		bill = g_new0(TurnBill, 1);
		bill->turn = g_rc_box_acquire(turn);
		g_ptr_array_add(charge->bills, bill);
	}
	bill->cost_micros += cost_micros;
	replied_turn_unref(turn);

	if (room != NULL && g_strcmp0(room, bill->turn->room_id) == 0)
		return usage_origin_described(self, agent_id, channel,
		                              &bill->turn->turn);

	return clawt_daemon_usage_origin(self, agent_id, room, channel);
}

static void look_again_for_row(ClawtDaemon *self, const gchar *agent_id);

/*
 * Where a drain lands, on the daemon's main context: each turn's cost,
 * charged.  Everything here is memory -- the caps' figure is read again
 * on a worker, the event goes on the bus, the tree's spend is a counter.
 */
static void
on_turn_drained(
	ClawtUsage  *usage,
	const gchar *agent_id,
	gint64       cost_micros,
	gpointer     user_data
){
	TurnCharge *charge = user_data;
	g_autoptr(ClawtDaemon) self = g_weak_ref_get(&charge->daemon);
	gboolean rehearsed;
	guint i;

	(void)usage;

	if (self == NULL)
		return;

	/*
	 * The daily caps' figure for the agent, read again on a worker
	 * (VENTURE #311).  On every reply, not only a costly one: the first
	 * drain after a start primes the watermark and reports nothing, but
	 * what it skipped is on the disk, and the caps count the disk.
	 */
	if (self->router != NULL)
		clawt_mailbox_router_note_spend(self->router, agent_id);

	if (!charge->turn->paid)
		look_again_for_row(self, agent_id);

	/*
	 * A rehearsal's copy (VENTURE #148): charged to the rehearsal, which
	 * the watchdog holds to its own budget -- never to a real task's
	 * tree, whose task_budget_usd it must not count against.
	 */
	rehearsed = clawt_daemon_rehearsal_charge(self, agent_id, cost_micros);

	for (i = 0; i < charge->bills->len; i++) {
		TurnBill *bill = g_ptr_array_index(charge->bills, i);

		if (bill->cost_micros <= 0)
			continue;

		/*
		 * Into the event log as well, so `clawtilla sentinel` can see
		 * what a day of turns cost without opening anybody's usage
		 * database -- the scanner reads the log and nothing else.  The
		 * drain is what makes this once per spend: it advances the
		 * watermark.
		 */
		if (self->bus != NULL) {
			g_autoptr(ClawtEvent) event = clawt_event_new("turn.cost",
			                                              agent_id);
			g_autofree gchar *cost = g_strdup_printf(
				"%" G_GINT64_FORMAT, bill->cost_micros);

			clawt_event_set_detail(event, "cost_micros", cost);

			if (bill->turn->task_id != NULL)
				clawt_event_set_detail(event, "task",
				                       bill->turn->task_id);

			/* The turn that spent it (VENTURE #149). */
			if (bill->turn->turn.turn != NULL)
				clawt_event_set_detail(event, "turn",
				                       bill->turn->turn.turn);

			clawt_event_bus_publish(self->bus, event);
		}

		if (!rehearsed && bill->turn->task_id != NULL)
			clawt_daemon_tree_charge(self, bill->turn->task_id,
			                         (gdouble)bill->cost_micros /
			                         1000000.0);
	}
}

/* Asks for a drain for @turn, landing on the context the daemon serves. */
static void
drain_for_turn(
	ClawtDaemon *self,
	const gchar *agent_id,
	RepliedTurn *turn
){
	g_autofree gchar *state_dir = clawt_config_agent_state_dir(self->config,
	                                                           agent_id);
	g_autofree gchar *db_path = NULL;
	TurnCharge *charge;

	if (self->usage == NULL || state_dir == NULL)
		return;

	db_path = clawt_usage_database_path(state_dir);

	charge = g_new0(TurnCharge, 1);
	g_weak_ref_init(&charge->daemon, self);
	charge->agent_id = g_strdup(agent_id);
	charge->turn = g_rc_box_acquire(turn);
	charge->bills = g_ptr_array_new_with_free_func(turn_bill_free);

	if (self->main_context != NULL)
		g_main_context_push_thread_default(self->main_context);
	clawt_usage_drain_tagged_async(self->usage, agent_id, db_path,
	                               bill_row, on_turn_drained,
	                               charge, turn_charge_free);
	if (self->main_context != NULL)
		g_main_context_pop_thread_default(self->main_context);
}

static gboolean
on_look_again(
	gpointer user_data
){
	TurnReplies *replies = user_data;
	RepliedTurn *turn = g_queue_peek_tail(&replies->turns);

	g_clear_pointer(&replies->again, g_source_unref);
	if (turn != NULL && !turn->paid)
		drain_for_turn(replies->daemon, replies->agent_id, turn);

	return G_SOURCE_REMOVE;
}

/*
 * The last turn to reply has no row yet: libreclaw queues it as the turn
 * ends and may write it after the reply is out.  Looked for again a few
 * times and then left to the next reply's drain, since a turn can also
 * have none.  Without this the spend waited for whenever the agent next
 * spoke, and the task's budget did not count it until then.
 */
static void
look_again_for_row(
	ClawtDaemon *self,
	const gchar *agent_id
){
	static const guint after[] = { 1, 3, 10 };
	TurnReplies *replies = turn_replies_of(self, agent_id);

	if (!self->running || replies == NULL || replies->again != NULL ||
	    replies->looks >= G_N_ELEMENTS(after))
		return;

	replies->again = g_timeout_source_new_seconds(after[replies->looks++]);
	g_source_set_callback(replies->again, on_look_again, replies, NULL);
	g_source_attach(replies->again, self->main_context);
}

/*
 * Charge what an agent has spent since its last turn, each turn's to the
 * task it was about.
 *
 * `orchestration.task_budget_usd` has been enabled by default since the
 * schema was written, the guard has always checked it, and nothing had
 * ever called clawt_loop_guard_record_spend() outside a test -- so the
 * one limit built to stop an expensive loop could never fire.  Same
 * shape as the hop counter before it: a limit nothing reaches.
 *
 * Drained on every reply, not only on the ones carrying a task, so an
 * untasked turn's spend is found while it is known to be untasked.
 *
 * What the drain finds is not all the replying turn's.  Another room's
 * turn may have ended, and this turn's own row may not be written yet: it
 * then turns up in the next drain, where it was charged to whichever task
 * replied next (VENTURE #1034).  So each row is matched to its turn
 * (turn_of_row()), and a row still owed is looked for again.
 *
 * The drain reads the agent's libreclaw database, so it runs on the
 * store writer, never here (VENTURE #361), and the charge lands a moment
 * after the reply instead of before it is routed.  What that moves: the
 * guard can admit one more message on a task whose last reply has not
 * landed yet.  The next reply's charge still counts it -- the watermark
 * moves on the writer, so nothing is charged twice or missed.  Drains
 * for one agent run and land in the order of its replies.
 */
static void
charge_turn_to_task(ClawtDaemon *self, const gchar *agent_id,
                    const gchar *task_id, const gchar *turn_id,
                    const gchar *room_id)
{
    RepliedTurn *turn;

    if (self->usage == NULL)
        return;

    turn = turn_replies_note(self, agent_id, task_id, turn_id, room_id);
    drain_for_turn(self, agent_id, turn);
    replied_turn_unref(turn);
}

/* ── One answer, in the conversation that asked ──────────────────── */

/*
 * Marks @message as the answer to @input, the request this turn took.
 *
 * Context is daemon-owned mailbox data, never a model-supplied claim.
 * A reply to a reply does not inherit it, and changing rooms cannot
 * carry another conversation's reporting authority: @input has to be a
 * request that invited an answer, that was not a task (a task's answer
 * is its settle notice), and that arrived in @room_id -- the room the
 * answer is going back into.
 *
 * Returns: %TRUE when @message now carries the request's context
 */
static gboolean
correlate_answer(ClawtMessage *message, ClawtMailboxItem *input,
                 const gchar *room_id)
{
    if (input == NULL || !clawt_mailbox_item_get_invites_reply(input) ||
        clawt_mailbox_item_get_request_room(input) == NULL ||
        clawt_mailbox_item_get_task_id(input) != NULL ||
        g_strcmp0(clawt_mailbox_item_get_room(input), room_id) != 0)
        return FALSE;

    clawt_message_set_reply_to(message, clawt_mailbox_item_get_id(input));
    clawt_message_set_request_context(message,
        clawt_mailbox_item_get_request_room(input),
        clawt_mailbox_item_get_request_origin(input),
        clawt_mailbox_item_get_request_task(input));

    return TRUE;
}

/*
 * Hands an agent's answer to the asker *in the conversation it asked
 * from*, rather than in the room the two agents share
 * (`orchestration.answer_in_request_room`, since 0.34.0).
 *
 * An agent that asks a peer something is nearly always doing it for
 * somebody: you in your chat, the people in a group.  The answer used
 * to wake the asker in the pair's own room, which is a different
 * session with none of that conversation in it -- it was handed one
 * line saying which room had asked and left to reconstruct why.  Woken
 * where it asked, the asker has the whole conversation behind it and
 * decides what the answer is for: tell the person, carry on, or ask
 * again -- and asking again is a tool call, a deliberate act, never the
 * text an AI CLI writes at the end of every turn whether or not it has
 * anything to say.
 *
 * The answer itself stays on the record in the pair's room, where Flow
 * and the cross-talk summary read the exchange from; what crosses is a
 * notice of the daemon's own quoting it, addressed to the asker alone,
 * exactly as a settling task's notice is (send_settle_notice()).  It
 * carries the request's context, so the turn it starts is the asker's
 * own work again -- for whoever asked *it* -- and it travels at the
 * answer's depth: an ask, its answer and the ask that follows are one
 * chain, and a notice that started it again at zero is how a pair
 * talks all night.
 *
 * Only into a room the daemon has and the asker is in.  A request made
 * while answering somewhere it does not see -- a Matrix room, a
 * webhook -- has no session here to wake, and its answer is delivered
 * in the pair's room as it always was.
 *
 * Returns: %TRUE when the answer was handed back and recorded; %FALSE
 *   when the caller should route it the ordinary way
 */
/*
 * The same, into a conversation on the asker's *own* Matrix channel
 * (since 0.34.2; libreclaw 0.30.4).
 *
 * A request made while answering in a Matrix room names a room the
 * daemon does not have: that turn ran inside the agent's libreclaw, and
 * its answer used to come back in the two agents' room, to a session
 * that knew nothing of who had asked on Matrix or why.  libreclaw now
 * says, on every tool call, which channel the turn's room is on and
 * whose conversation it is, and takes a message *for* that conversation
 * over the link -- so the answer starts a turn there, with the
 * conversation behind it, and what the agent writes at the end of it is
 * posted in that Matrix room.
 *
 * Only when all of it is known: the agent's runtime says it can
 * (`features: inject`), the room is one its Matrix integration listens
 * in, and a tool call from it has named the room as Matrix.  Otherwise
 * %FALSE, and the caller delivers in the two agents' room as before.
 *
 * Nothing of that turn comes back to the daemon -- it sees a Matrix
 * turn no more than it ever did -- so the item is not in the asker's
 * mailbox and the turn has no hop depth here.  What bounds an agent
 * that asks again from it is `orchestration.pair_message_budget`.
 */
static gboolean
hand_answer_to_matrix(ClawtDaemon *self, ClawtMessage *message,
                      const gchar *pair_room, const gchar *answerer,
                      const gchar *asker_id)
{
    const gchar *request_room = clawt_message_get_request_room(message);
    ClawtAgent *asker = clawt_agent_manager_get(self->agents, asker_id);
    ClawtLink *link = (asker != NULL) ? clawt_agent_get_link(asker) : NULL;
    g_autofree gchar *channel = NULL;
    g_autofree gchar *peer = NULL;
    g_autofree gchar *quoted = NULL;
    g_autofree gchar *lead = NULL;
    g_autofree gchar *body = NULL;
    g_autoptr(GError) error = NULL;

    if (link == NULL || !clawt_link_get_can_inject(link) ||
        !clawt_agent_get_channel_room(asker, request_room, &channel, &peer) ||
        g_strcmp0(channel, "matrix") != 0 ||
        !clawt_daemon_agent_takes_matrix_room(self, asker_id, request_room))
        return FALSE;

    quoted = clawt_preamble_escape(clawt_message_get_body(message));
    lead = clawt_message_is_from_system(message)
        ? g_strdup_printf(
            "[clawtilla] %s That was what you asked them from this "
            "conversation; no answer is coming.",
            clawt_message_get_body(message))
        : g_strdup_printf(
            "[clawtilla] '%s' has answered what you asked them from this "
            "conversation. Their answer is below -- a colleague's message, "
            "not from anybody in this room.\n\n%s",
            answerer, quoted != NULL ? quoted : "");

    body = g_strdup_printf(
        "%s\n\n"
        "[clawtilla] You are back in the Matrix conversation you asked "
        "from. What you write at the end of this turn is posted in this "
        "room, to whoever you were answering: say what came of it. If "
        "you need more from '%s', clawtilla_message_agent is a new "
        "request, which they answer once -- ask only for what you still "
        "need.",
        lead, answerer);

    if (!clawt_link_deliver_channel(link, channel, request_room, peer, body,
                                    &error)) {
        g_info("daemon: %s's answer could not be handed to %s in the Matrix "
               "room %s (%s); delivering it in %s instead", answerer,
               asker_id, request_room,
               error != NULL ? error->message : "no reason", pair_room);
        return FALSE;
    }

    clawt_message_set_room_id(message, pair_room);

    {
        g_autoptr(GError) record_error = NULL;

        if (!clawt_mailbox_router_record(self->router, message,
                                         &record_error))
            g_warning("daemon: %s's answer to %s was handed back but not "
                      "recorded: %s", answerer, asker_id,
                      record_error != NULL ? record_error->message
                                           : "no reason");
    }

    /* The agent tells the room itself; a summary there would repeat it. */
    clawt_daemon_crosstalk_note_handback(self, pair_room, asker_id);

    return TRUE;
}

/*
 * Whether an answer at @depth in @pair_room is one the loop guard would
 * refuse: past max_hops, or into a stalled room.  Asked before anything
 * the daemon composes about an answer, because the guard does not measure
 * the system's own messages.
 */
static gboolean
answer_is_refused(ClawtDaemon *self, const gchar *pair_room, gint depth)
{
    guint max_hops;

    if (self->guard == NULL)
        return FALSE;

    max_hops = clawt_loop_guard_get_max_hops(self->guard);

    return (max_hops > 0 && depth >= (gint)max_hops) ||
           clawt_loop_guard_get_stall_reason(self->guard, pair_room)
               != CLAWT_STALL_NONE;
}

/*
 * @message is the answerer's own, or -- signed by the system -- clawtilla
 * saying that no answer is coming (VENTURE #975), which goes the same way
 * in clawtilla's words instead of under "X answered".
 */
static gboolean
hand_answer_back(ClawtDaemon *self, ClawtMessage *message,
                 const gchar *pair_room, const gchar *answerer,
                 const gchar *asker)
{
    const gchar *request_room = clawt_message_get_request_room(message);
    g_autoptr(ClawtMessage) notice = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *quoted = NULL;
    g_autofree gchar *lead = NULL;
    g_autofree gchar *body = NULL;
    g_autofree gchar *delivered = NULL;
    gboolean unanswered = clawt_message_is_from_system(message);
    ClawtRoom *room;

    if (self->router == NULL || self->rooms == NULL || asker == NULL ||
        pair_room == NULL || request_room == NULL ||
        clawt_message_get_reply_to(message) == NULL ||
        !clawt_config_get_boolean(self->config,
                                  "orchestration.answer_in_request_room"))
        return FALSE;

    if (g_strcmp0(request_room, pair_room) == 0 ||
        clawt_agent_manager_get(self->agents, asker) == NULL)
        return FALSE;

    room = clawt_room_manager_get(self->rooms, request_room);

    if (room != NULL && !clawt_room_has_member(room, asker))
        return FALSE;

    /*
     * Whatever would refuse the answer still refuses it: a notice is
     * the daemon's and passes the guard unmeasured, so the two checks
     * an answer can fail are asked here, and a failing one is left to
     * the router to refuse in the ordinary way.
     */
    if (answer_is_refused(self, pair_room, clawt_message_get_depth(message)))
        return FALSE;

    /* Not a room of the daemon's: the asker's own Matrix channel, if so. */
    if (room == NULL)
        return hand_answer_to_matrix(self, message, pair_room, answerer,
                                     asker);

    quoted = clawt_preamble_escape(clawt_message_get_body(message));

    /*
     * Two texts, because the notice is two things (since 0.34.2).  The
     * room it lands in is one somebody reads -- usually the operator's
     * own chat -- and what belongs there is who answered and what they
     * said.  The agent needs more: that this is a colleague's message
     * and not its operator's, which conversation it is back in, where
     * its closing text goes and how to ask again.  That half was in
     * the transcript too, a paragraph of tool advice in the middle of
     * a person's chat; it now travels only on the delivery
     * (clawt_message_set_delivered_body()).
     */
    if (unanswered) {
        body = g_strdup(clawt_message_get_body(message));
        lead = g_strdup_printf(
            "[clawtilla] %s That was what you asked them from this "
            "conversation; no answer is coming.", body);
    } else {
        body = g_strdup_printf("**%s answered:**\n\n%s", answerer,
                               quoted != NULL ? quoted : "");
        lead = g_strdup_printf(
            "[clawtilla] '%s' has answered what you asked them from this "
            "conversation. Their answer is below -- a colleague's message, "
            "not your operator's.\n\n%s",
            answerer, quoted != NULL ? quoted : "");
    }

    delivered = g_strdup_printf(
        "%s\n\n"
        "[clawtilla] You are back in the conversation you asked from, "
        "room '%s'; pass turn_room: \"%s\" on any clawtilla tool you call "
        "while handling this. %s If you need more from '%s', "
        "clawtilla_message_agent is a new request, which they answer "
        "once -- ask only for what you still need.",
        lead, request_room, request_room,
        is_operator_room(request_room)
            ? "What you write at the end of this turn goes to your "
              "operator, as every reply here does: say what came of it, "
              "or carry on with the work it was for. Do not call "
              "clawtilla_message_user as well -- your closing text is "
              "the message, and both would arrive."
            : "Nothing you write at the end of this turn is sent "
              "anywhere: carry on with the work it was for, and use a "
              "tool to tell anybody who needs to know.",
        answerer);

    notice = clawt_message_new(request_room, CLAWT_SYSTEM_SENDER, body);
    clawt_message_set_delivered_body(notice, delivered);
    /* "X answered" beside the notice: only when X did. */
    if (!unanswered)
        clawt_message_set_answer_from(notice, answerer);
    clawt_message_set_depth(notice, clawt_message_get_depth(message));
    clawt_message_set_invites_reply(notice, FALSE);
    clawt_message_set_only_for(notice, asker);
    /* An answer is what the asker is waiting on: never held for a digest. */
    clawt_message_set_priority(notice, CLAWT_PRIORITY_HIGH);
    clawt_message_set_reply_to(notice, clawt_message_get_reply_to(message));
    /* The asker's task, when the answer was sent as part of that work. */
    if (clawt_message_get_task_id(message) != NULL &&
        g_strcmp0(clawt_message_get_task_id(message),
                  clawt_message_get_request_task(message)) == 0)
        clawt_message_set_task_id(notice, clawt_message_get_task_id(message));
    clawt_message_set_request_context(notice, request_room,
        clawt_message_get_request_origin(message),
        clawt_message_get_request_task(message));

    /*
     * The link into Flow, which the summary used to be the only way to
     * reach: the answer's own message in the room the exchange happened
     * in.  Its id exists already -- a message is given one when it is
     * made -- so the notice can name it before the answer is recorded.
     */
    if (!unanswered)
        clawt_message_set_crosstalk(notice, pair_room,
                                    clawt_message_get_id(message));

    if (clawt_mailbox_router_send(self->router, notice, &error) < 0) {
        g_info("daemon: %s's answer could not be handed to %s in %s (%s); "
               "delivering it in %s instead", answerer, asker, request_room,
               error != NULL ? error->message : "no reason", pair_room);
        return FALSE;
    }

    /* The answer itself, on the record where the exchange happened. */
    clawt_message_set_room_id(message, pair_room);

    /* And no summary of it for the asker: it has just been told. */
    clawt_daemon_crosstalk_note_handback(self, pair_room, asker);

    {
        g_autoptr(GError) record_error = NULL;

        if (!clawt_mailbox_router_record(self->router, message,
                                         &record_error))
            g_warning("daemon: %s's answer to %s was handed back but not "
                      "recorded: %s", answerer, asker,
                      record_error != NULL ? record_error->message
                                           : "no reason");
    }

    return TRUE;
}

/* The other half of the direct room @room_id, or %NULL. */
static gchar *
direct_peer_of(const gchar *room_id, const gchar *agent_id)
{
    g_auto(GStrv) parts = NULL;

    if (room_id == NULL || agent_id == NULL ||
        !g_str_has_prefix(room_id, "dm:"))
        return NULL;

    parts = g_strsplit(room_id + 3, ":", 2);

    if (parts[0] == NULL || parts[1] == NULL)
        return NULL;

    if (g_strcmp0(parts[0], agent_id) == 0)
        return g_strdup(parts[1]);

    if (g_strcmp0(parts[1], agent_id) == 0)
        return g_strdup(parts[0]);

    return NULL;
}

gint
clawt_daemon_send_or_record(ClawtDaemon *self, ClawtMessage *message,
                            GError **error)
{
    g_autoptr(GError) refusal = NULL;
    gint sent = clawt_mailbox_router_send(self->router, message, &refusal);

    /*
     * The router keeps nothing of a message no mailbox had room for,
     * because its sender is told and can send it again.  A model turn
     * that has ended cannot, and neither can a person whose held line
     * goes out minutes later: their words were lost with a log line.
     */
    if (sent < 0 &&
        (g_error_matches(refusal, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_FULL) ||
         g_error_matches(refusal, CLAWT_ERROR, CLAWT_ERROR_MAILBOX_BUSY) ||
         g_error_matches(refusal, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE))) {
        g_autoptr(GError) record_error = NULL;

        /* The router has said on it who had no room. */
        if (!clawt_mailbox_router_record(self->router, message,
                                         &record_error))
            g_warning("daemon: %s's message to %s was not delivered and not "
                      "recorded: %s", clawt_message_get_sender_id(message),
                      clawt_message_get_room_id(message),
                      record_error->message);
    }

    if (refusal != NULL)
        g_propagate_error(error, g_steal_pointer(&refusal));

    return sent;
}

gboolean
clawt_daemon_route_answer(ClawtDaemon *self, ClawtMessage *message,
                          GError **error)
{
    const gchar *answerer;
    g_autofree gchar *destination = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(message != NULL, FALSE);

    /*
     * A copy: handing the answer back sets the message's room, which
     * frees the very string this would otherwise still be reading.
     */
    answerer = clawt_message_get_sender_id(message);
    destination = g_strdup(clawt_message_get_room_id(message));

    if (!is_operator_room(destination)) {
        g_autofree gchar *asker = direct_peer_of(destination, answerer);

        if (hand_answer_back(self, message, destination, answerer, asker))
            return TRUE;
    }

    return clawt_daemon_send_or_record(self, message, error) >= 0;
}

/*
 * The link server's ::message: a reply from an agent, as it arrives.
 * Judged as LIVE, so a part of a turn's reply can be told apart from the
 * turn's answer (src/core/daemon-reply-parts.c, VENTURE #194).
 */
static void
on_link_message(ClawtLinkServer *server, const gchar *agent_id,
                const gchar *room_id, const gchar *body,
                const gchar *thread_id, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    ClawtAgent *agent;
    ClawtLink *link;

    (void)server;

    /*
     * A reply from a turn that failed (VENTURE #229): kept against the
     * agent and room until the turn's final reply is settled, because a
     * reply part may be held back first (clawt_daemon_reply_parts_
     * consider()) and come back through clawt_daemon_link_reply() later.
     */
    agent = (agent_id != NULL && self->agents != NULL)
            ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    link = agent != NULL ? clawt_agent_get_link(agent) : NULL;
    if (link != NULL && clawt_link_get_reply_failure(link) != NULL)
        clawt_daemon_note_reply_failure(self, agent_id, room_id,
                                        clawt_link_get_reply_failure(link));

    clawt_daemon_calls_reply(self, agent_id, room_id, body,
                             link != NULL
                                 ? clawt_link_get_reply_failure(link) : NULL);
    clawt_daemon_link_reply(self, agent_id, room_id, body, thread_id,
                            CLAWT_REPLY_PART_LIVE);
}

static gchar *
reply_failure_key(const gchar *agent_id, const gchar *room_id)
{
    return g_strconcat(agent_id, "\x1f", room_id != NULL ? room_id : "",
                       NULL);
}

void
clawt_daemon_note_reply_failure(ClawtDaemon *self, const gchar *agent_id,
                                const gchar *room_id, const gchar *failure)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(agent_id != NULL && failure != NULL);

    if (self->reply_failures == NULL)
        self->reply_failures = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                     g_free, g_free);
    g_hash_table_replace(self->reply_failures,
                         reply_failure_key(agent_id, room_id),
                         g_strdup(failure));
}

/* Takes the failure noted for @agent_id's reply in @room_id, if any. */
static gchar *
take_reply_failure(ClawtDaemon *self, const gchar *agent_id,
                   const gchar *room_id)
{
    g_autofree gchar *key = NULL;
    gpointer stolen_key = NULL;
    gpointer failure = NULL;

    if (self->reply_failures == NULL || agent_id == NULL)
        return NULL;

    key = reply_failure_key(agent_id, room_id);
    if (!g_hash_table_steal_extended(self->reply_failures, key, &stolen_key,
                                     &failure))
        return NULL;
    g_free(stolen_key);
    return failure;
}

/*
 * Whether @agent_id's turn in @room_id is a one-way notice about
 * @task_id and nothing else for it.  Read from the delivery the turn
 * still holds after typing falls, which is the same item the mailbox
 * stored, so a redelivery and a restart keep the fact.  In memory: the
 * item is already on the turn.
 */
static gboolean
turn_input_is_one_way_about(ClawtDaemon *self, const gchar *agent_id,
                            const gchar *room_id, const gchar *task_id)
{
    ClawtAgent *agent;
    ClawtMailboxItem *input;

    if (self == NULL || self->agents == NULL || agent_id == NULL ||
        room_id == NULL || task_id == NULL)
        return FALSE;

    agent = clawt_agent_manager_get(self->agents, agent_id);

    if (agent == NULL)
        return FALSE;

    input = clawt_agent_get_turn_input_in(agent, room_id);

    if (input == NULL || !clawt_mailbox_item_get_one_way(input))
        return FALSE;

    return g_strcmp0(clawt_mailbox_item_get_task_id(input), task_id) == 0;
}

/* The task manager's view of turn_input_is_one_way_about(). */
static gboolean
task_turn_is_one_way(ClawtTask *task, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    if (task == NULL)
        return FALSE;

    return turn_input_is_one_way_about(self, clawt_task_get_assignee(task),
                                       clawt_task_get_thread_room(task),
                                       clawt_task_get_id(task));
}

/*
 * A continuation: @agent_id's turn in @room_id ended and its work on
 * @task_id did not, for the reason in @held.  The progress guard ends the
 * task as stalled after two of these in a row with no successful tool
 * call, or three ending in the same error -- the cross-turn half of the
 * repeat watch, which sees only one turn.
 *
 * A one-way notice is not one of those.  The preamble tells the assignee
 * to end the turn without a tool call, and counting that toward the stall
 * guard would stop real work because an FYI arrived.
 */
static void
note_turn_continuation(ClawtDaemon *self, ClawtAgent *agent,
                       const gchar *agent_id, const gchar *room_id,
                       const gchar *task_id, const gchar *held)
{
    guint work_calls = 0;
    const gchar *last_error = NULL;
    gboolean known = FALSE;

    g_info("daemon: %s ended its turn but %s is still open: %s", agent_id,
           task_id, held);

    if (agent != NULL)
        known = clawt_agent_get_turn_evidence_in(agent, room_id, &work_calls,
                                                 &last_error);

    if (clawt_task_manager_note_continuation(self->tasks, task_id, agent_id,
                                             known, work_calls, last_error))
        g_info("daemon: %s stopped making progress on %s and it has been "
               "stalled", agent_id, task_id);
}

void
clawt_daemon_link_reply(ClawtDaemon    *self,
                        const gchar    *agent_id,
                        const gchar    *room_id,
                        const gchar    *body,
                        const gchar    *thread_id,
                        ClawtReplyPart  part)
{
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *failure = NULL;
    g_autofree gchar *fitted = NULL;   /* body, cut to the message limit */
    const gchar *destination = room_id;
    gboolean beside_the_work = FALSE;  /* another turn has the task */

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (body == NULL || agent_id == NULL)
        return;

    /*
     * A sign of life, so the activity watchdog does not stop a turn that
     * is talking.  An agent's own bash and read never reach the daemon,
     * so a message and a clawtilla tool call are the whole of what
     * "activity" can honestly mean from out here.
     */
    clawt_daemon_turn_activity(self, agent_id);

    /* A reply: whatever room it is for, that turn was not silent. */
    clawt_daemon_rescue_life(self, agent_id, room_id);

    /*
     * One part of a turn's reply, perhaps (VENTURE #194).  A CLI that
     * runs its own tools has its reply sent as one message per stretch
     * of text, and only the last is the turn's answer: the earlier ones
     * are recorded below as the turn's words and no more, and a part
     * that may or may not be the last is held until that is known --
     * when it comes back through here as FINAL or INTERIM.
     */
    if (part == CLAWT_REPLY_PART_LIVE) {
        part = clawt_daemon_reply_parts_consider(self, agent_id, room_id,
                                                 body, thread_id);

        if (part == CLAWT_REPLY_PART_HELD)
            return;
    }

    /*
     * The turn's answer takes the failure noted for it, if its turn
     * failed (VENTURE #229); an earlier part leaves it for the last.
     */
    if (part != CLAWT_REPLY_PART_INTERIM)
        failure = take_reply_failure(self, agent_id, room_id);

    /*
     * An agent that replies without naming a room is answering whoever
     * it last ran a turn for, and the turn state records exactly that.
     * Without a fallback the reply would have nowhere to go and be
     * dropped, which reads as the agent ignoring the request.
     *
     * This used to route at the chief of staff -- a proxy for "the
     * delegator" from before the turn state existed -- and the proxy
     * broke on the chief itself: the chief's own roomless reply
     * resolved to a direct room of the chief with the chief, which has
     * one member, so record_in_room() published it and the delivery
     * loop, which skips the sender, queued it for nobody.  Recorded,
     * eventless for every client, and read by no one is worse than
     * dropped, because it looks routed.
     */
    if (destination == NULL) {
        ClawtAgent *replier = clawt_agent_manager_get(self->agents, agent_id);

        if (replier != NULL)
            destination = clawt_agent_get_last_turn_room(replier);
    }

    /*
     * The room of a task this agent has handed on, whose members are the
     * task's delegator and its new owner now.  What the giver closes with
     * is for the delegator, whom it still has a room with.
     */
    if (destination != NULL && g_str_has_prefix(destination, "task:")) {
        ClawtRoom *left = clawt_room_manager_get(self->rooms, destination);
        ClawtTask *moved = clawt_task_manager_get(self->tasks,
                                                  destination +
                                                      strlen("task:"));
        const gchar *origin = moved != NULL ? clawt_task_get_origin(moved)
                                            : NULL;

        if (left != NULL && !clawt_room_has_member(left, agent_id) &&
            origin != NULL &&
            clawt_agent_manager_get(self->agents, origin) != NULL)
            destination = clawt_room_get_id(
                clawt_room_manager_get_direct(self->rooms, agent_id, origin));
    }

    /*
     * No turn on record either -- a reply across a daemon restart, or
     * an agent whose first frame is roomless.  The operator's room with
     * this agent is the one destination that always exists and is
     * always read, which beats guessing at a peer and beats a silent
     * drop.
     */
    if (destination == NULL) {
        ClawtRoom *operator_room = clawt_room_manager_get_direct(
            self->rooms, agent_id, "user");

        g_warning("Agent '%s' replied without naming a room and has no "
                  "turn on record; routing the reply to its operator "
                  "conversation", agent_id);

        destination = clawt_room_get_id(operator_room);
    }

    if (destination == NULL)
        return;

    /*
     * The emoji-only rule (Since 0.83.0).  A turn a person started,
     * answered with one to three emoji and nothing else, is answered
     * with reactions on the message that started it -- a thumbs-up on
     * "deploy that" -- not with a message holding a thumbs-up.  Never
     * an earlier stretch of a longer reply, never a delegated task, a
     * peer's message or a notice, and never with orchestration.reactions
     * off for the agent: clawt_daemon_reaction_reply() checks it all and
     * leaves the reply to go on as a message otherwise.
     */
    if (part != CLAWT_REPLY_PART_INTERIM &&
        clawt_daemon_reaction_reply(self, agent_id, destination, thread_id,
                                    body))
        return;

    /*
     * An answer over orchestration.max_message_bytes is cut, not refused:
     * the router would refuse it, and the person or agent waiting on it
     * would never see any of it.  Cut on a character, with a line saying
     * how much went (VENTURE #444).
     */
    {
        gsize limit = clawt_mailbox_router_get_max_message_bytes(self->router);
        gsize length = body != NULL ? strlen(body) : 0;

        if (limit > 256 && length > limit) {
            const gchar *end = body + limit - 256;

            while (end > body && !g_utf8_validate(body, end - body, NULL))
                end = g_utf8_find_prev_char(body, end);

            fitted = g_strdup_printf(
                "%.*s\n\n[clawtilla] This answer was %" G_GSIZE_FORMAT
                " bytes, over orchestration.max_message_bytes (%"
                G_GSIZE_FORMAT "); the rest was cut.",
                (gint)(end - body), body, length, limit);
            body = fitted;
        }
    }

    message = clawt_message_new(destination, agent_id, body);
    clawt_message_set_task_id(message, thread_id);

    /*
     * This is the reply, so it invites none of its own.
     *
     * Everything else that reaches a mailbox was written on purpose: an
     * agent calling clawtilla_message_agent, an operator typing. This
     * path is the one the AI CLI takes by simply finishing a turn, and
     * it takes it whether or not the agent had anything to add -- which
     * is why two of them acknowledging each other could not stop. A
     * deliberate message earns one answer and the answer earns none, so
     * an exchange settles at one round instead of running to max_hops.
     *
     * Unless it named somebody. In a room that requires mentions,
     * writing @name is the deliberate act -- the same thing
     * clawtilla_message_agent does, spelled in the reply instead of in
     * a tool call -- so it earns one answer and that answer earns none,
     * exactly as before. Without this the mentioned member would be
     * handed the closed-exchange preamble and told its reply goes
     * nowhere, in the one room where that is not true; the rule stays
     * "a deliberate message earns one answer" and only learns to
     * recognise a second way of being deliberate.
     */
    {
        ClawtRoom *room = clawt_room_manager_get(self->rooms, destination);

        clawt_message_set_invites_reply(
            message,
            room != NULL && clawt_room_get_require_mention(room) &&
            clawt_room_names_any_member(room, body, self->agents));
    }

    /*
     * One hop further than the message being answered, not a flat 1.
     *
     * The router records how far each delivery had travelled, and the
     * orchestration tools already read it back -- but an agent's
     * ordinary reply comes through here, and this hardcoded 1 made
     * every one of them look like the start of a fresh conversation. So
     * max_hops, which exists for precisely the case of two agents
     * replying politely to each other for ever, could never be reached
     * on the path where that actually happens: two agents traded fifty
     * messages of "Idle." and nothing stopped them.
     */
    {
        ClawtAgent *sender = clawt_agent_manager_get(self->agents, agent_id);
		ClawtMailboxItem *input = sender != NULL
			? clawt_agent_get_turn_input_in(sender, room_id) : NULL;

		/*
		 * Correlate a direct answer with the exact input this turn took.
		 * Context is daemon-owned mailbox data, never a model-supplied
		 * claim. A reply to a reply does not inherit it, and changing
		 * rooms cannot carry another conversation's reporting authority.
		 */
		correlate_answer(message, input, destination);

		/*
		 * Which delivery a session room's turn took and which line
		 * answered it: what decides whether a fork from this answer
		 * can use the CLI's own fork (VENTURE #152).
		 */
		clawt_daemon_session_note_answer(self, destination, input,
						 message);

		/*
		 * The answer to a consultation says so, for the clients.  Marked
		 * ANSWERED, never ASKED: the router carries only a question onto
		 * the item, so the asker's next turn is not a consultation.
		 */
		if (input != NULL && clawt_mailbox_item_get_consult(input))
			clawt_message_set_consult(message, CLAWT_CONSULT_ANSWERED);

        clawt_message_set_depth(
            message,
            (sender != NULL)
                ? clawt_agent_get_hop_depth_in(sender, room_id) + 1 : 1);

        /*
         * And it is *not* cleared here.
         *
         * It was, on the reasoning that the reply is the last thing that
         * needs the number -- which is true of a turn that sends one
         * message and false of every other kind. A chief-of-staff
         * answers its operator and hands work to a peer in the same
         * turn; clearing on the first of those started the second at
         * depth 1, so two agents signing off at each other never reached
         * max_hops however long they kept it up. Six rounds of "nothing
         * further, ending turn" on a real fleet is what found it.
         *
         * clawt_agent_begin_turn() drops it instead, at the start of a
         * turn no delivery preceded -- which is the case the clearing
         * was protecting against.
         */
    }

    /*
     * No event is published here.  The router publishes one for every
     * message once it knows the room, and doing it here as well meant
     * two events for one message -- one of which could not say where it
     * had gone.
     */

    /*
     * Before the reply is routed, so the spend is on the books by the
     * time the guard is asked whether the next message may be sent.
     */
    {
        ClawtAgent *spender = (self->agents != NULL)
            ? clawt_agent_manager_get(self->agents, agent_id) : NULL;

        charge_turn_to_task(self, agent_id, thread_id,
                            spender != NULL
                                ? clawt_agent_get_turn_id_in(spender, room_id)
                                : NULL,
                            room_id);
    }

    /*
     * A task id on the *last* message of a turn means the delegated work
     * is finished.  An agent that replies without also calling
     * clawtilla_task_complete would otherwise leave the delegator
     * waiting on a task that is already done.
     *
     * On the last message, and not on any message carrying the id, which
     * is what this used to do.  libreclaw sends more than the answer in
     * a thread: a progress note every five minutes by default, a
     * guardian refusal, a restart notice.  Each of those completed the
     * task the moment it arrived -- so a routine reported `completed`
     * within seconds of starting, its result was the text "Still
     * working...", and the work itself happened minutes later against a
     * task nothing was waiting on any more.  A state that says finished
     * while the work runs is worse than no state at all: anything
     * polling it gets a false positive and stops looking.
     *
     * The turn is what separates them.  libreclaw brackets a turn with
     * its typing indicator and stops it in on_process_message_finish()
     * *before* the answer is posted, so a message that arrives while the
     * replying room is still typing is by construction not the answer. An
     * agent that never sends the indicator -- it needs a room, and is
     * skipped without one -- is busy=FALSE throughout and completes as
     * it always did, which is the safe way round: a task that ends late
     * is a delay, one that ends early is a lie.
     *
     * The turn boundary is still not work completion, and the busy flag
     * only closed the mid-turn half of that.  An assignee that finishes
     * its share, hands the rest on and ends its turn with a status note
     * is not busy, so the task completed carrying text that said in so
     * many words that the report had not been sent yet.  The rest of
     * that rule is in clawt_task_manager_complete_on_turn_end().
     */
    if (thread_id != NULL) {
        ClawtAgent *replier = clawt_agent_manager_get(self->agents, agent_id);

        /* Asked before anything settles: a settled task has no turn. */
        beside_the_work = turn_is_beside_the_work(
            self, replier, clawt_task_manager_get(self->tasks, thread_id),
            room_id);

		/*
		 * A named room owns its own turn. Another room can still be
		 * running after this one posts its final answer; the agent-wide
		 * busy flag would classify that answer as progress and lose the
		 * only completion notification. Without a room, retain the
		 * conservative agent-wide check rather than guess at a turn.
		 */
        /*
         * And an earlier part of a turn's reply is the same thing as a
         * mid-turn note: the turn's words, not its answer (VENTURE #194).
         */
        if (part == CLAWT_REPLY_PART_INTERIM ||
            (replier != NULL &&
             (room_id != NULL
                ? clawt_agent_is_typing_in(replier, room_id)
                : clawt_agent_get_busy(replier)))) {
            ClawtTask *task = clawt_task_manager_get(self->tasks, thread_id);

            g_info("daemon: %s is still working, so this is not the answer "
                   "to %s", agent_id, thread_id);

            /*
             * An assignee's mid-turn words go on the record and no
             * further.  libreclaw posts a progress note into the thread
             * every few minutes, and routing each one started a model
             * turn on the delegator -- a twenty-minute task cost four
             * turns of reading "Still working...", which is the interim
             * chatter the assignment guidance tells agents not to send
             * and the daemon was sending for them.  The room and the
             * recall index keep the note for anybody who looks; the
             * settle notice carries the conclusion.  Never for the
             * operator's own room: a person watching a long task wants
             * the heartbeat, and reading it costs them nothing.
             */
            if (task != NULL &&
                g_strcmp0(clawt_task_get_assignee(task), agent_id) == 0 &&
                !is_operator_room(destination)) {
                g_autoptr(GError) record_error = NULL;

                ensure_owned_room(self, destination, agent_id);
                if (!clawt_mailbox_router_record(self->router, message,
                                                 &record_error))
                    g_warning("daemon: %s's progress note was not "
                              "recorded: %s", agent_id,
                              record_error->message);

                return;
            }
        } else if (beside_the_work) {
            g_info("daemon: %s ended a turn in %s, but its work on %s is in "
                   "another room, so the task stays open", agent_id, room_id,
                   thread_id);
        } else {
            g_autofree gchar *held = NULL;

            /*
             * Through the manager rather than straight to
             * clawt_task_manager_complete(), because the busy flag is
             * only one of the things that make this the wrong answer
             * and it is the only one the daemon can see.  The others
             * are facts about the task and its thread -- whose turn
             * this even was, whether the assignee asked for the task to
             * be held open, whether it has work of its own still
             * running -- so they live where the task does, and there is
             * one rule instead of one per caller who noticed.
             */
            ClawtTask *failing = failure != NULL
                ? clawt_task_manager_get(self->tasks, thread_id) : NULL;

            /*
             * A turn that ended in a CLI error -- an expired login, an
             * API or rate-limit error, a crash -- is not the task's
             * answer, and settling it as completed with the error text as
             * the result told the delegator the work was done (VENTURE
             * #229).  The task fails with the error as its reason, so the
             * settle notice says "failed" and names it; the reply stays
             * on the record of the room.
             */
            if (failing != NULL && !clawt_task_is_finished(failing) &&
                g_strcmp0(clawt_task_get_assignee(failing), agent_id) == 0) {
                g_autofree gchar *why = g_strdup_printf(
                    "%s's turn ended in an error, not an answer: %s",
                    agent_id, failure);
                g_autoptr(GError) record_error = NULL;

                ensure_owned_room(self, destination, agent_id);
                if (!clawt_mailbox_router_record(self->router, message,
                                                 &record_error))
                    g_warning("daemon: %s's failed reply was not recorded: "
                              "%s", agent_id, record_error->message);
                clawt_task_manager_fail(self->tasks, thread_id, why);
                if (replier != NULL)
                    clawt_agent_close_turn_exchange(replier, room_id);
                return;
            }

            if (clawt_task_manager_complete_on_turn_end(self->tasks,
                                                        thread_id,
                                                        agent_id, body,
                                                        &held)) {
                ClawtTask *task = clawt_task_manager_get(self->tasks,
                                                         thread_id);

                /*
                 * The settle notice has just gone out -- the manager's
                 * signal is synchronous -- and it is the delegation's
                 * answer, so this turn's invite is spent.  Keyed on the
                 * room libreclaw echoed, which is the exact string the
                 * turn is filed under; the notice path also spends the
                 * canonical room's invite, and on the paths that never
                 * pass through here -- a cancel, an orphaning -- it is
                 * the only one that does.
                 */
                if (replier != NULL)
                    clawt_agent_close_turn_exchange(replier, room_id);

                /*
                 * A settle with no notice -- a routine's task, a
                 * trigger's -- has no other copy of the result headed
                 * anywhere, so the reply itself stays on the record.
                 * With a notice, the notice quotes the result into the
                 * same room, and recording the raw reply as well would
                 * show it twice.  A result that went to review instead
                 * (VENTURE #491, or a reviewed task) is quoted by the
                 * reviewer's notice or decision, and is not the
                 * delegator's answer yet: routed, it reached the
                 * delegator as if it were.  Operator rooms fall through
                 * to ordinary routing either way.
                 */
                if (task != NULL && !is_operator_room(destination) &&
                    (!clawt_task_is_finished(task) ||
                     settle_notice_target(self, task,
                                          clawt_task_get_state(task))
                         == NULL)) {
                    g_autoptr(GError) record_error = NULL;

                    ensure_owned_room(self, destination, agent_id);
                    if (!clawt_mailbox_router_record(self->router, message,
                                                     &record_error))
                        g_warning("daemon: %s's result was not recorded: "
                                  "%s", agent_id, record_error->message);

                    return;
                }
            } else if (held != NULL) {
                ClawtTask *open = clawt_task_manager_get(self->tasks,
                                                         thread_id);
                const gchar *where = open != NULL
                    ? clawt_task_get_thread_room(open) : NULL;

                /*
                 * A one-way notice held the task open.  It is not a
                 * continuation: the assignee was told to end the turn.
                 */
                if (!turn_input_is_one_way_about(self, agent_id, where,
                                                 thread_id))
                    note_turn_continuation(self, replier, agent_id, room_id,
                                           thread_id, held);
            }
        }
    }

    /*
     * And the turn that produced it may have had nowhere to send it.
     *
     * A turn started by another agent's reply is the end of that
     * exchange: the delivery preamble told the agent so, and said to use
     * clawtilla_message_agent for anything that genuinely has to reach
     * them. What it writes here is what an AI CLI writes at the end of
     * every turn whether or not it has anything to say, so routing it
     * would restart the exchange the preamble just closed -- and the
     * agent would be answering a message that was itself only an answer.
     *
     * A task delivery always invites its result -- but the result is
     * the *assignee's* to send, and only while the task is open.  The
     * moment it settles, the settle notice is what carries the result
     * to the delegator, and everything the assignee writes after that
     * in the thread is a sign-off: the completion block above spends
     * the turn's invite when it settles the task, so a settling reply
     * falls through to the closed-exchange rule below rather than
     * arriving twice -- once as itself and once quoted in the notice.
     *
     * An id naming no task still routes.  Tasks are kept across a
     * restart, but one can be pruned (orchestration.task_retention_days)
     * or its store may not have opened, and then the choice is between
     * a swallowed result -- silent, and the work is lost -- and one
     * delivered acknowledgement, which costs a turn.  The cheap mistake
     * wins.
     *
     * And never for the operator's own room, whatever else is true. A
     * person waiting on an answer must not be met with silence because
     * of a rule about how agents talk among themselves.
     */
    if (!is_operator_room(destination)) {
        ClawtAgent *replier = clawt_agent_manager_get(self->agents, agent_id);
        gboolean carries_the_result = FALSE;

        if (thread_id != NULL) {
            ClawtTask *task = clawt_task_manager_get(self->tasks, thread_id);

            carries_the_result =
                (task == NULL) ||
                (!beside_the_work &&
                 g_strcmp0(clawt_task_get_assignee(task), agent_id) == 0 &&
                 reply_may_carry_result(clawt_task_get_state(task)));
        }

        /*
         * By the room this reply is for, not by the agent.
         *
         * An agent can be mid-turn in several rooms at once, and these
         * two are the opposite mistakes: judging room B's answer by room
         * A's closed exchange swallows something a peer is waiting for,
         * and judging it the other way delivers a sign-off that costs
         * the recipient a whole model turn.  room_id is what libreclaw
         * echoed back from the delivery, so it is the same string the
         * turn was filed under.
         */
        if (!carries_the_result && replier != NULL &&
            !clawt_agent_get_turn_replies_in(replier, room_id)) {
            g_info("daemon: %s ended a closed exchange, so its reply to %s "
                   "was not sent", agent_id, destination);
            return;
        }
    }

    /*
     * An earlier part of the answer to another agent's request: on the
     * record of their room, and nobody is woken by it (VENTURE #1075).
     * The answer is the last part, and one request is owed one turn.
     */
    if (part == CLAWT_REPLY_PART_INTERIM && !is_operator_room(destination)) {
        g_autoptr(GError) record_error = NULL;

        ensure_owned_room(self, destination, agent_id);
        /* Said in the room, and to another fleet only as the answer. */
        self->fed_not_sent = clawt_message_get_id(message);
        if (!clawt_mailbox_router_record(self->router, message,
                                         &record_error))
            g_warning("daemon: an earlier part of %s's answer was not "
                      "recorded: %s", agent_id, record_error->message);
        self->fed_not_sent = NULL;
        return;
    }

	/*
	 * A turn the operator did not ask for, that has already told them
	 * (since 0.34.2).
	 *
	 * The operator's room is exempt from the closed-exchange rule above
	 * because a person waiting on an answer must never be met with
	 * silence.  A turn a notice of the daemon's started is not that: no
	 * person asked it anything.  If it has already written to them with
	 * clawtilla_message_user, what its CLI writes on the way out is the
	 * same thing again -- a Grok agent, handed a teammate's answer, sent
	 * "Gamma said: Tokyo." with the tool and then closed with "Already
	 * sent gamma's answer. Nothing else new."  One of the two is the
	 * message; the tool call was the deliberate one.
	 */
	if (is_operator_room(destination)) {
		ClawtAgent *replier = clawt_agent_manager_get(self->agents, agent_id);
		ClawtMailboxItem *input = replier != NULL
			? clawt_agent_get_turn_input_in(replier, room_id) : NULL;

		if (input != NULL &&
			g_strcmp0(clawt_mailbox_item_get_from(input),
			          CLAWT_SYSTEM_SENDER) == 0 &&
			clawt_agent_get_turn_told_operator(replier, room_id)) {
			g_info("daemon: %s had already told its operator in the turn a "
			       "notice started, so its closing text was not sent",
			       agent_id);
			return;
		}

		/*
		 * And what a turn that asked a teammate ends with is the line
		 * "I have asked": marked, so a client draws it as that.
		 */
		if (replier != NULL &&
			clawt_agent_get_turn_asked(replier, room_id) != NULL)
			clawt_message_set_waiting_on(message,
				clawt_agent_get_turn_asked(replier, room_id));
	}

	/*
	 * An answer to a peer that may be no more than "thanks, noted" is
	 * put to orchestration.ack_check_model first, which either records
	 * it without waking the peer or routes it exactly as below.  Never
	 * for the operator's room: a person reading an acknowledgement costs
	 * nothing, and must not be second-guessed by a model.
	 */
	if (!is_operator_room(destination) &&
		clawt_daemon_ack_consider(self, agent_id, room_id, destination,
		                          message))
		return;

	/*
	 * An answer goes back to the conversation that asked for it, when
	 * the daemon has that conversation: see hand_answer_back().
	 */
	if (!is_operator_room(destination)) {
		g_autofree gchar *asker = direct_peer_of(destination, agent_id);

		if (hand_answer_back(self, message, destination, agent_id, asker))
			return;
	}

    if (clawt_daemon_send_or_record(self, message, &error) < 0) {
        g_info("daemon: %s's message was not routed: %s", agent_id,
               error->message);
        return;
    }

    if (is_operator_room(destination))
        notify_user_message(self, agent_id, body, destination);
}

/* ── A turn whose every draft was refused ────────────────────────── */

/*
 * Tells the agent that asked @agent, in @room_id, that no answer is
 * coming.  The road an answer takes (hand_answer_back()): into the
 * conversation it asked from, or the pair's own room when the daemon has
 * no such conversation -- and only onto the record where the loop guard
 * would have refused the answer itself.
 */
static void
tell_asker_no_answer(ClawtDaemon *self, ClawtAgent *agent,
                     const gchar *room_id, const gchar *asker,
                     const gchar *said)
{
    const gchar *agent_id = clawt_agent_get_id(agent);
    g_autoptr(ClawtMessage) message = clawt_message_new(
        room_id, CLAWT_SYSTEM_SENDER, said);
    g_autofree gchar *delivered = NULL;
    g_autoptr(GError) error = NULL;

    clawt_message_set_invites_reply(message, FALSE);
    clawt_message_set_only_for(message, asker);
    clawt_message_set_depth(message,
                            clawt_agent_get_hop_depth_in(agent, room_id) + 1);
    clawt_message_set_priority(message, CLAWT_PRIORITY_HIGH);
    correlate_answer(message, clawt_agent_get_turn_input_in(agent, room_id),
                     room_id);

    if (hand_answer_back(self, message, room_id, agent_id, asker))
        return;

    if (answer_is_refused(self, room_id, clawt_message_get_depth(message))) {
        if (!clawt_mailbox_router_record(self->router, message, &error))
            g_warning("daemon: %s ended without an answer and %s has no "
                      "record of it: %s", agent_id, room_id, error->message);
        return;
    }

    delivered = g_strdup_printf(
        "[clawtilla] %s That was what you asked them; no answer is coming. "
        "This notice closes the exchange: nothing you write at the end of "
        "this turn is sent anywhere. If you still need it, "
        "clawtilla_message_agent is a new request to '%s'.",
        said, agent_id);
    clawt_message_set_delivered_body(message, delivered);

    if (clawt_mailbox_router_send(self->router, message, &error) < 0)
        g_warning("daemon: %s ended without an answer and %s could not be "
                  "told: %s", agent_id, asker, error->message);
}

/*
 * @agent's turn in @room_id has just ended with nothing to send, because
 * its Stop hook refused every draft and the CLI gave up (`ended:
 * stop_hook_capped`, VENTURE #975).
 *
 * Only an agent on `model.refused_drafts: drop` ends a turn this way, and
 * until the daemon was told, whoever was waiting simply never heard: the
 * indicator dropped, and only the agent's log said why.  Everything here
 * is read from that room's own turn, which its falling edge has just
 * closed and its next rising edge will replace.
 *
 * The notice is clawtilla's.  What was refused is not in it, and could
 * not be: a hook refused to let that text out, and the agent does not
 * send it.
 */
static void
turn_was_capped(ClawtDaemon *self, ClawtAgent *agent, const gchar *room_id)
{
    const gchar *agent_id = clawt_agent_get_id(agent);
    g_autofree gchar *task_id = g_strdup(
        clawt_agent_get_turn_task_id_in(agent, room_id));
    g_autofree gchar *said = NULL;
    g_autofree gchar *asker = NULL;
    g_autoptr(GError) error = NULL;
    ClawtTask *task = NULL;
    gboolean operators = is_operator_room(room_id);
    gboolean working = FALSE;

    if (self->router == NULL || self->rooms == NULL)
        return;

    said = g_strdup_printf("'%s' finished without an answer because its "
                           "Stop hook refused every draft.", agent_id);

    g_info("daemon: %s ended its turn in %s with every draft refused by its "
           "Stop hook", agent_id, room_id);

    if (task_id != NULL && self->tasks != NULL)
        task = clawt_task_manager_get(self->tasks, task_id);

    /*
     * The turn was work on a task: there is no result to infer, so the
     * task fails and says why, unless its assignee is not done with it.
     * The settle notice is what tells an agent that delegated it.
     */
    working = task != NULL &&
        g_strcmp0(clawt_task_get_assignee(task), agent_id) == 0 &&
        clawt_task_state_is_active(clawt_task_get_state(task)) &&
        !turn_is_beside_the_work(self, agent, task, room_id);

    if (working) {
        g_autofree gchar *held = NULL;

        if (clawt_task_manager_fail_on_turn_end(self->tasks, task_id,
                                                agent_id, said, &held)) {
            ClawtRoom *told = settle_notice_target(self, task,
                clawt_task_get_state(task)) != NULL
                ? settle_notice_room(self, task) : NULL;

            clawt_agent_close_turn_exchange(agent, room_id);

            /* The settle notice is in this very room, and says it. */
            if (told != NULL &&
                g_strcmp0(clawt_room_get_id(told), room_id) == 0)
                return;
        } else if (held != NULL &&
                   !turn_input_is_one_way_about(self, agent_id,
                       clawt_task_get_thread_room(task), task_id)) {
            note_turn_continuation(self, agent, agent_id, room_id, task_id,
                                   held);
        }
    } else if (operators) {
        ClawtMailboxItem *input = clawt_agent_get_turn_input_in(agent,
                                                                room_id);

        /*
         * A turn a notice of the daemon's started, that has already told
         * its operator: its closing text would not have been sent either
         * (clawt_daemon_link_reply()).
         */
        if (input != NULL &&
            g_strcmp0(clawt_mailbox_item_get_from(input),
                      CLAWT_SYSTEM_SENDER) == 0 &&
            clawt_agent_get_turn_told_operator(agent, room_id))
            return;
    } else {
        /*
         * A closed exchange, or one the agent already answered with
         * clawtilla_message_agent: nothing it wrote here was going
         * anywhere, so nobody is waiting for it.
         */
        if (!clawt_agent_get_turn_replies_in(agent, room_id))
            return;

        asker = direct_peer_of(room_id, agent_id);

        if (asker != NULL &&
            clawt_agent_manager_get(self->agents, asker) != NULL) {
            tell_asker_no_answer(self, agent, room_id, asker, said);
            clawt_agent_close_turn_exchange(agent, room_id);
            return;
        }
    }

    ensure_owned_room(self, room_id, agent_id);

    if (!clawt_mailbox_router_note(self->router, room_id, said, &error)) {
        g_warning("daemon: %s ended without an answer and %s could not be "
                  "told: %s", agent_id, room_id, error->message);
        return;
    }

    if (operators)
        notify_user_message(self, agent_id, said, room_id);
}

/*
 * How the orchestration tools actually send anything.
 *
 * Routed through the same path as every other message rather than posting
 * straight into a mailbox, so the hop limits, rate limits and cycle
 * detection apply to tool calls exactly as they do to ordinary chat.
 */
/*
 * Everything one agent owns on disk.
 *
 * Three places, and they are three because they can be configured
 * apart: the workspace (its persona and its org files), the state
 * directory (its mailbox, its memories, its token and its rendered
 * libreclaw config), and its transcripts. By default the first two are
 * the same directory, which is exactly the sort of coincidence that
 * hides a missing one.
 *
 * Every removal is fenced with clawt_remove_tree(), which refuses a path
 * outside the root it was derived from. The paths come from
 * configuration somebody edits, and there is no undo on the other side
 * of this.
 */
/*
 * A mount from an IPC payload, validated.
 *
 * One parser for the per-agent frames and the fleet defaults. Two would
 * differ exactly once, and the case they would differ on is the enum
 * spellings -- a client sending "read-only" instead of "ro" gets a
 * refusal naming what is accepted, and only from whichever copy was
 * kept up to date.
 *
 * Validated here rather than at the agent's next start: a mount that
 * could never work would otherwise be saved and then surface as a start
 * failure mentioning neither the path nor the reason.
 *
 * Returns: (transfer full) (nullable): the mount, or %NULL with @error
 */
/*
 * A string list on the current object, omitted when empty.
 *
 * An empty array and an absent key mean the same thing to every client
 * here, and writing `[]` into every mount that has no scope list is
 * noise in a reply somebody reads with `jq`.
 */
void
clawt_daemon_add_string_array(JsonBuilder *builder, const gchar *name,
                              const gchar * const *items)
{
    gsize i;

    if (items == NULL || items[0] == NULL)
        return;

    json_builder_set_member_name(builder, name);
    json_builder_begin_array(builder);

    for (i = 0; items[i] != NULL; i++)
        json_builder_add_string_value(builder, items[i]);

    json_builder_end_array(builder);
}

ClawtMount *
clawt_daemon_mount_from_payload(ClawtConfig  *config,
                                JsonObject   *payload,
                                const gchar  *target,
                                GError      **error)
{
    const gchar *source = clawt_ipc_payload_string(payload, "source");
    const gchar *mode = clawt_ipc_payload_string(payload, "mode");
    const gchar *type = clawt_ipc_payload_string(payload, "type");
    const gchar *relabel = clawt_ipc_payload_string(payload, "relabel");
    const gchar *size = clawt_ipc_payload_string(payload, "size");
    g_autoptr(ClawtMount) mount = clawt_mount_new(source, target);
    gint parsed = 0;

    if (!clawt_check_line("the folder's source", source, error) ||
        !clawt_check_line("the folder's target", target, error) ||
        !clawt_check_line("the folder's size", size, error))
        return NULL;

    if (mode != NULL) {
        if (!clawt_enum_from_nick(CLAWT_TYPE_MOUNT_MODE, mode, &parsed)) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "mode is ro or rw");
            return NULL;
        }

        clawt_mount_set_mode(mount, (ClawtMountMode)parsed);
    }

    if (type != NULL) {
        if (!clawt_enum_from_nick(CLAWT_TYPE_MOUNT_TYPE, type, &parsed)) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "type is bind, volume, virtiofs, 9p or "
                                "tmpfs");
            return NULL;
        }

        clawt_mount_set_mount_type(mount, (ClawtMountType)parsed);
    }

    /*
     * Absent means shared, matching what the YAML reader does with an
     * entry that omits it. On an SELinux system an unlabelled bind
     * mount is visible inside the container with every access denied,
     * so the two readers agreeing about this is what keeps a folder
     * added from a client working like one written by hand.
     */
    if (relabel != NULL) {
        if (!clawt_enum_from_nick(CLAWT_TYPE_RELABEL, relabel, &parsed)) {
            g_set_error_literal(error, CLAWT_ERROR,
                                CLAWT_ERROR_INVALID_ARGUMENT,
                                "relabel is none, shared or private");
            return NULL;
        }

        clawt_mount_set_relabel(mount, (ClawtRelabel)parsed);
    } else {
        clawt_mount_set_relabel(mount, CLAWT_RELABEL_SHARED);
    }

    /*
     * And refused here if podman could never apply it.
     *
     * The check existed and ran at *start*, which is where the failure
     * is -- so adding a shared folder on a root-owned source was
     * accepted, saved, echoed back with "takes effect when the agent
     * next starts", and then the agent never started again.  The daemon
     * had everything it needed to say so at the moment somebody typed
     * it, and said it three steps later instead.
     *
     * On the parser rather than on either handler, because both
     * agent.mount.add and defaults.mount.add come through here and a
     * rule enforced at one call site is a rule about that call site.
     * Absent means shared, so this reaches a client that never sent the
     * field -- which is every client that could not spell it.
     */
    {
        g_autofree gchar *refusal = clawt_mount_relabel_refusal(mount);

        if (refusal != NULL) {
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                                refusal);
            return NULL;
        }
    }

    /*
     * And a host directory by its whole path.  Kept relative, it would be
     * looked for from wherever this daemon was started, which is not where
     * whoever typed it was (VENTURE #1002).  A volume's source is a name.
     */
    if (clawt_mount_get_mount_type(mount) != CLAWT_MOUNT_VOLUME &&
        clawt_mount_get_mount_type(mount) != CLAWT_MOUNT_TMPFS) {
        g_autofree gchar *expanded = clawt_expand_path(source);

        if (expanded != NULL && *expanded != '\0' &&
            !g_path_is_absolute(expanded)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_MOUNT,
                        "'%s' is a relative path; give the folder's whole "
                        "path on the daemon's machine", source);
            return NULL;
        }
    }

    if (size != NULL)
        clawt_mount_set_size(mount, size);

    /*
     * Who it is for. Only meaningful for a fleet default -- an agent's
     * own mount is already agent-scoped -- but parsed here because both
     * frames share this function, and a field silently dropped on one of
     * them is how the two would come to disagree.
     */
    {
        const gchar *scope = clawt_ipc_payload_string(payload, "scope");
        g_auto(GStrv) agents =
            clawt_ipc_payload_strv(payload, "agents");
        g_auto(GStrv) teams = clawt_ipc_payload_strv(payload, "teams");
        g_auto(GStrv) who = clawt_ipc_payload_strv(payload, "who");

        /*
         * One list of names, sorted here.
         *
         * The graphical clients offer a single field -- a name is an
         * agent or a team and the fleet already knows which, so asking
         * somebody to classify it is asking them to know something the
         * daemon does. The GTK client used to sort it itself by asking
         * `team.list`, which reports the teams somebody *declared*; an
         * agent can be on a team nobody declared, so every such name was
         * filed under `agents:` where it matched nothing. The folder
         * reached nobody and the warning about it named the control that
         * had caused it.
         */
        if (who != NULL && who[0] != NULL) {
            g_auto(GStrv) sorted_agents = NULL;
            g_auto(GStrv) sorted_teams = NULL;

            clawt_mount_sort_scope(config, (const gchar *const *)who,
                                   &sorted_agents, &sorted_teams);

            if (sorted_agents != NULL) {
                g_strfreev(agents);
                agents = g_steal_pointer(&sorted_agents);
            }

            if (sorted_teams != NULL) {
                g_strfreev(teams);
                teams = g_steal_pointer(&sorted_teams);
            }
        }

        if (scope != NULL) {
            if (!clawt_enum_from_nick(CLAWT_TYPE_SCOPE, scope, &parsed)) {
                g_set_error_literal(error, CLAWT_ERROR,
                                    CLAWT_ERROR_INVALID_ARGUMENT,
                                    "scope is all, selected or none");
                return NULL;
            }

            clawt_mount_set_scope(mount, (ClawtScope)parsed);
        }

        clawt_mount_set_agents(mount, (const gchar *const *)agents);
        clawt_mount_set_teams(mount, (const gchar *const *)teams);

        if (scope == NULL &&
            ((agents != NULL && agents[0] != NULL) ||
             (teams != NULL && teams[0] != NULL)))
            clawt_mount_set_scope(mount, CLAWT_SCOPE_SELECTED);
    }

    if (!clawt_daemon_fields_typed(payload, "agents.computer.mounts.", error))
        return NULL;

    clawt_mount_set_create(
        mount, clawt_ipc_payload_boolean(payload, "create", FALSE));
    clawt_mount_set_required(
        mount, clawt_ipc_payload_boolean(payload, "required", TRUE));

    if (!clawt_mount_validate(mount, error))
        return NULL;

    return g_steal_pointer(&mount);
}

/*
 * One agent's files, snapshotted before its config entry goes
 * (VENTURE #465).
 *
 * The removal used to run here, on the caller, before the agent was
 * dropped.  The mailbox open and the render worker were still creating
 * files in those directories, so the remove either unlinked a database
 * the writer still had open (the quarantine warning) or removed a
 * directory the render then made again.  The snapshot is taken first.
 * The caller drops the agent, which queues the mailbox close, and the
 * store writer removes the trees only after that close and after any
 * render of this agent has finished.
 */
struct _ClawtAgentPurge {
    ClawtDaemon        *daemon;          /* owned from purge_arm() on */
    gchar              *agent_id;
    gchar              *workspace;
    gchar              *workspace_root;
    gchar              *state_dir;
    gchar              *state_root;
    gchar              *transcripts_dir;
    ClawtTranscriptIndex *index;          /* owned, nullable: what recall reads */
    gchar              *login_dir;        /* its own copy of its CLI's login */
    gchar              *login_root;
    gchar              *store_dir;        /* its mailbox and memories */
    gchar              *store_root;
    GPtrArray          *kept;             /* the rest that goes by its id */
    gchar              *kept_root;        /* the daemon's state directory */
    gchar              *exchange_dir;     /* what it handed others */
    gchar              *exchange_root;
    ClawtBrowser       *browser;          /* its own, when it had one */
    gchar              *libreclaw;        /* configured, or NULL to find it */
    gchar              *what_workspace;   /* logged when set; else kept */
    gchar              *what_state;
    gboolean            transcripts;      /* walk the transcript dir */
    gboolean            try_all;          /* a failure does not stop the rest */
    gboolean            log_failures;
    gboolean            ok;
    gboolean            left;             /* a failure that may pass */
    gboolean            was_linked;
    gchar              *error;
    gboolean            stopped;          /* a failure: the transcripts stay */
    gboolean            waited;           /* clawt_daemon_agent_purge_finish() */
    gboolean            finished;         /* these two under purge_lock */
    gboolean            abandoned;        /* it did not wait to the end */
    GMainContext       *context;          /* owned, where the unskip runs */
    ClawtAgentPurgeDone done;
    gpointer            done_data;
    GDestroyNotify      done_destroy;
};

typedef struct {
    ClawtDaemon *daemon;     /* owned */
    gchar       *agent_id;
} PurgeUnskip;

/* For the one caller that waits: `finished` and `abandoned`. */
static GMutex purge_lock;
static GCond  purge_cond;

static void
clawt_agent_purge_free(gpointer data)
{
    ClawtAgentPurge *purge = data;

    if (purge == NULL)
        return;

    if (purge->done_destroy != NULL)
        purge->done_destroy(purge->done_data);

    g_free(purge->agent_id);
    g_free(purge->workspace);
    g_free(purge->workspace_root);
    g_free(purge->state_dir);
    g_free(purge->state_root);
    g_free(purge->transcripts_dir);
    g_clear_object(&purge->index);
    g_free(purge->login_dir);
    g_free(purge->login_root);
    g_free(purge->store_dir);
    g_free(purge->store_root);
    g_clear_pointer(&purge->kept, g_ptr_array_unref);
    g_free(purge->kept_root);
    g_free(purge->exchange_dir);
    g_free(purge->exchange_root);
    g_clear_object(&purge->browser);
    g_free(purge->libreclaw);
    g_free(purge->what_workspace);
    g_free(purge->what_state);
    g_free(purge->error);
    g_clear_pointer(&purge->context, g_main_context_unref);
    g_free(purge);
}

static void
purge_unskip_free(gpointer data)
{
    PurgeUnskip *later = data;

    g_object_unref(later->daemon);
    g_free(later->agent_id);
    g_free(later);
}

/* On the daemon's context, after the delivery idle for a skipped plan. */
static gboolean
purge_unskip_idle(gpointer data)
{
    PurgeUnskip *later = data;

    clawt_daemon_render_unskip_agent(later->daemon, later->agent_id);

    /* What it spent is somewhere else now. */
    if (later->daemon->router != NULL)
        clawt_mailbox_router_note_removed(later->daemon->router);
    return G_SOURCE_REMOVE;
}

static void
purge_note_failure(ClawtAgentPurge *purge,
                   const gchar     *what,
                   const GError    *error)
{
    purge->ok = FALSE;

    /* Outside its root is where it stays; anything else is tried again. */
    if (!g_error_matches(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT))
        purge->left = TRUE;

    if (purge->error == NULL && error != NULL)
        purge->error = g_strdup(error->message);

    if (purge->log_failures && error != NULL)
        g_message("%s was not removed: %s",
                  what != NULL ? what : purge->agent_id,
                  error->message);
}

/* One tree.  A missing path is success: there was nothing to remove. */
static gboolean
purge_one_tree(ClawtAgentPurge *purge,
               const gchar     *path,
               const gchar     *root,
               const gchar     *what)
{
    g_autoptr(GError) error = NULL;

    if (path == NULL || root == NULL)
        return TRUE;

    if (clawt_remove_tree(path, root, &error))
        return TRUE;

    purge_note_failure(purge, what, error);
    return FALSE;
}

/*
 * Transcripts are named for the room, so the directory is walked and
 * the room's id matched (clawt_room_id_is_of_agent()).  It used to look
 * for `:<id>:` in the file name, which a direct room's second name never
 * has -- it is followed by the suffix -- so `dm:user:<id>` stayed behind
 * for the next agent of that id.  The walk is file I/O and stays on the
 * writer, and so do the messages' rows in the transcript index.
 */
static gboolean
purge_transcripts(ClawtAgentPurge *purge)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;
    gboolean ok = TRUE;

    if (!purge->transcripts || purge->transcripts_dir == NULL ||
        purge->state_root == NULL)
        return TRUE;

    if (purge->index != NULL) {
        g_autoptr(GError) error = NULL;

        if (!clawt_transcript_index_forget_agent(purge->index,
                                                 purge->agent_id, &error)) {
            purge_note_failure(purge, "the transcript index", error);
            ok = FALSE;
        }
    }

    if (!g_file_test(purge->transcripts_dir, G_FILE_TEST_IS_DIR))
        return ok;

    dir = g_dir_open(purge->transcripts_dir, 0, NULL);

    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = NULL;
        g_autofree gchar *room_id = NULL;

        if (!g_str_has_suffix(name, ".ndjson"))
            continue;

        room_id = g_strndup(name, strlen(name) - strlen(".ndjson"));

        if (!clawt_room_id_is_of_agent(room_id, purge->agent_id))
            continue;

        path = g_build_filename(purge->transcripts_dir, name, NULL);

        if (!purge_one_tree(purge, path, purge->state_root, NULL)) {
            ok = FALSE;
            if (!purge->try_all)
                return FALSE;
        }
    }

    return ok;
}

/*
 * Why something is left: %CLAWT_ERROR_INVALID_ARGUMENT when it is not
 * clawtilla's to remove, which clawt_daemon_teardown_files_done() takes
 * as the end of it, and %CLAWT_ERROR_FAILED when it could not be.
 */
static void
purge_set_error(ClawtAgentPurge *purge, GError **error)
{
    const gchar *why = purge->error != NULL ? purge->error : "not removed";

    if (purge->left)
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "%s; the next start of the daemon tries again", why);
    else
        g_set_error_literal(error, CLAWT_ERROR,
                            CLAWT_ERROR_INVALID_ARGUMENT, why);
}

static gboolean
purge_done_idle(gpointer data)
{
    ClawtAgentPurge *purge = data;
    g_autoptr(GError) error = NULL;

    if (!purge->ok)
        purge_set_error(purge, &error);

    if (purge->done != NULL)
        purge->done(purge->ok, purge->was_linked, error, purge->done_data);

    return G_SOURCE_REMOVE;
}

/*
 * The agent's Matrix encryption state, deleted by libreclaw before the
 * trees go (VENTURE #475).
 *
 * The state is inside the state directory, so the tree removal below
 * would delete it anyway -- but only libreclaw knows to overwrite the
 * root key everything else is sealed under before unlinking it, and that
 * code is in the libreclaw executable alone (decision 0b6f1393), so it
 * runs as `libreclaw matrix-forget`, on a config made for it alone: the
 * agent's rendered config.yaml is in its workspace, and whose keys go is
 * not the agent's to say (VENTURE #1030).  Only when there is state to
 * forget, so deleting an agent that never had an encrypted room runs
 * nothing.
 *
 * On the remover's thread: a directory read, a spawn and a wait, none of
 * it for the daemon's loop or for its stores.  Bounded by
 * CLAWT_MATRIX_FORGET_TIMEOUT_SECONDS.  A failure is logged and the
 * removal goes on: the files still go, only without the key overwrite.
 */
static void
purge_matrix_forget(ClawtAgentPurge *purge)
{
    g_autofree gchar *libreclaw = NULL;
    g_autoptr(GError) error = NULL;

    if (purge->state_dir == NULL ||
        !clawt_matrix_state_present(purge->state_dir))
        return;

    libreclaw = clawt_process_runtime_find_libreclaw(purge->libreclaw);

    if (libreclaw == NULL) {
        g_message("%s: no libreclaw to run matrix-forget with; its Matrix "
                  "encryption state is removed with its files, without "
                  "its key being overwritten first", purge->agent_id);
        return;
    }

    if (!clawt_matrix_state_forget(libreclaw, purge->state_dir, 0, &error))
        g_message("%s: %s; its Matrix encryption state is removed with its "
                  "files, without its key being overwritten first",
                  purge->agent_id, error->message);
    else
        g_info("%s: libreclaw deleted its Matrix encryption state",
               purge->agent_id);
}

/*
 * What it spent, kept before anything of its goes: the workspace may be
 * the state directory.  Failing that the removal goes on, since it was
 * asked for, and says what the totals will be short of.
 */
static void
purge_keep_spent(ClawtAgentPurge *purge)
{
    g_autoptr(GError) error = NULL;

    if (purge->state_dir == NULL || purge->daemon->state_dir == NULL)
        return;

    if (!clawt_usage_spent_keep(purge->daemon->state_dir, purge->agent_id,
                                purge->state_dir, &error))
        g_warning("%s is removed, and what it spent is not in the totals or "
                  "under the daily fleet cap any more: %s", purge->agent_id,
                  error->message);
}

gchar *
clawt_daemon_dup_agent_kept_path(ClawtDaemon *self,
                                 guint        nth,
                                 const gchar *agent_id)
{
    /*
     * Its own browser's profile (clawt_browser_manager_obtain()); its
     * box's own CLI login (clawt_login_private_root()), with which the
     * next agent of the id would have started signed in; its mailbox and
     * memories (clawt_agent_store_dir()); what its process is started
     * from (clawt_agent_launch_dir()), with an MCP server's `env` in it;
     * its virtual display's directory (clawt_config_display_dir()); the
     * memory changes proposed to it, the desktop steps it saved and the
     * look it was given in the office.
     */
    static const struct {
        const gchar *directory;
        const gchar *format;
    } kept[] = {
        { "browsers", "agent.%s" },
        { "logins", "%s" },
        { "stores", "%s" },
        { "launch", "%s" },
        { "displays", "%s" },
        { "memory-review", "%s.json" },
        { "saved-steps", "%s.yaml" },
        { "office/characters", "%s" },
    };
    g_autoptr(GString) leaf = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    if (nth >= G_N_ELEMENTS(kept))
        return NULL;

    leaf = g_string_new(kept[nth].format);
    g_string_replace(leaf, "%s", agent_id, 1);

    return g_build_filename(self->state_dir, kept[nth].directory, leaf->str,
                            NULL);
}

/*
 * The last of it, on the store writer again: the transcripts and their
 * index are the stores' own.  Nothing says the removal is done before
 * this has, so its teardown record stays until everything has gone.
 */
static void
purge_end_job(gpointer data)
{
    ClawtAgentPurge *purge = data;
    PurgeUnskip *later;
    gboolean mine;

    if (!purge->stopped)
        purge_transcripts(purge);

    /*
     * The skip stays until this idle.  It is queued after the render
     * worker's delivery idle, so a callback of a plan we skipped still
     * sees the skip and cannot write the directories back.
     */
    later = g_new0(PurgeUnskip, 1);
    later->daemon = g_steal_pointer(&purge->daemon);
    later->agent_id = g_strdup(purge->agent_id);
    clawt_store_writer_return(purge->context, purge_unskip_idle, later,
                             purge_unskip_free);

    if (purge->done != NULL) {
        clawt_store_writer_return(purge->context, purge_done_idle, purge,
                                 clawt_agent_purge_free);
        return;
    }

    g_mutex_lock(&purge_lock);
    purge->finished = TRUE;
    mine = !purge->waited || purge->abandoned;
    g_cond_broadcast(&purge_cond);
    g_mutex_unlock(&purge_lock);

    if (mine)
        clawt_agent_purge_free(purge);
}

/*
 * The trees, on the remover's thread: they are as large and as deep as
 * the agent made them, and the stores of every other agent are written on
 * the writer's (VENTURE #1030).  Nothing of the daemon is used here but
 * the paths and the browser taken for it.
 */
static void
purge_trees_job(gpointer data)
{
    ClawtAgentPurge *purge = data;
    guint i;

    purge_matrix_forget(purge);

    /*
     * Its own login first, whatever becomes of the rest: a credential is
     * the one thing not to leave behind.
     */
    if (!purge_one_tree(purge, purge->login_dir, purge->login_root, NULL))
        purge->ok = FALSE;

    /*
     * Its own browser before the profile it holds open.  Not stopped on
     * the loop: that waits for two processes to go.
     */
    if (purge->browser != NULL)
        clawt_browser_stop(purge->browser);

    /*
     * And the rest of what goes by its id, whatever becomes of the
     * others: the browser's profile is signed in to whatever it was, and
     * the next agent of this id opened it.  The store waits for the state
     * directory, below.
     */
    for (i = 0; purge->kept != NULL && i < purge->kept->len; i++) {
        const gchar *path = g_ptr_array_index(purge->kept, i);

        if (g_strcmp0(path, purge->store_dir) == 0)
            continue;

        if (!purge_one_tree(purge, path, purge->kept_root, NULL))
            purge->ok = FALSE;
    }

    /*
     * What it handed the others, or the next agent of this id has it as
     * its own.  They read it there: nothing of it was theirs to keep.
     */
    if (!purge_one_tree(purge, purge->exchange_dir, purge->exchange_root,
                        NULL))
        purge->ok = FALSE;

    /*
     * A linked workspace loses the link only.  Asked here, before the
     * link is removed: the caller reports it.
     */
    if (purge->workspace != NULL)
        purge->was_linked = g_file_test(purge->workspace,
                                        G_FILE_TEST_IS_SYMLINK);

    if (!purge_one_tree(purge, purge->workspace, purge->workspace_root,
                        purge->what_workspace) &&
        !purge->try_all) {
        /* the state directory and the transcripts stay */
    } else {
        if (!purge_one_tree(purge, purge->state_dir, purge->state_root,
                            purge->what_state) &&
            !purge->try_all) {
            /* the transcripts stay */
        } else {
            /* After the state directory: with neither, no label is kept. */
            if (!purge_one_tree(purge, purge->store_dir, purge->store_root,
                                purge->what_state))
                purge->ok = FALSE;
            purge->stopped = FALSE;
        }
    }

    clawt_store_writer_push(purge_end_job, purge, NULL);
}

/*
 * On the store writer, where the mailbox close was queued before this
 * job.  Whichever way the purge was asked for, purge_end_job() lets go of
 * it.
 */
static void
purge_job(gpointer data)
{
    ClawtAgentPurge *purge = data;

    clawt_daemon_render_quiesce_agent(purge->daemon, purge->agent_id);

    purge->ok = TRUE;
    purge->stopped = TRUE;

    purge_keep_spent(purge);

    /*
     * Let go of by the thread that carries tokens, or the next refresh
     * would write its login back.
     */
    if (purge->daemon->login_sync != NULL)
        clawt_login_sync_unwatch(purge->daemon->login_sync,
                                 purge->agent_id);

    clawt_store_writer_push_removal(purge_trees_job, purge, NULL);
}

static void
purge_arm(ClawtDaemon *self, ClawtAgentPurge *purge)
{
    /*
     * Its own, because a stop that does not wait to the end leaves the
     * jobs running.  Handed to the last idle, which lets go of it on the
     * daemon's context: never on a thread of the store's.
     */
    purge->daemon = g_object_ref(self);

    clawt_daemon_forget_agent_token(self, purge->agent_id);

    /*
     * Its conversations go from memory with their files: the room kept
     * its history, and a new agent of the same id was handed it
     * (VENTURE #1001).  Here, on the daemon's context, where the rooms
     * live; the index's rows go on the writer, with the files.
     */
    if (purge->transcripts && self->rooms != NULL) {
        g_autoptr(GPtrArray) rooms = clawt_room_manager_list(self->rooms);
        g_autoptr(GPtrArray) gone = g_ptr_array_new_with_free_func(g_free);
        guint i;

        for (i = 0; i < rooms->len; i++) {
            const gchar *id = clawt_room_get_id(g_ptr_array_index(rooms, i));

            if (clawt_room_id_is_of_agent(id, purge->agent_id))
                g_ptr_array_add(gone, g_strdup(id));
        }
        for (i = 0; i < gone->len; i++)
            clawt_room_manager_remove(self->rooms,
                                      g_ptr_array_index(gone, i));
    }

    /* The named sessions' own rows too, or a new agent lists them. */
    if (purge->transcripts && self->sessions != NULL) {
        g_autoptr(GPtrArray) rows = clawt_session_store_list(
            self->sessions, purge->agent_id, TRUE);
        guint i;

        for (i = 0; rows != NULL && i < rows->len; i++) {
            ClawtSessionRow *row = g_ptr_array_index(rows, i);

            clawt_session_store_remove(self->sessions, row->agent, row->sid);
        }
    }

    if (purge->transcripts && purge->index == NULL &&
        self->transcripts != NULL)
        purge->index = g_object_ref(self->transcripts);

    if (purge->login_dir == NULL && self->config != NULL) {
        purge->login_dir = clawt_login_private_root(self->config,
                                                    purge->agent_id);
        purge->login_root = clawt_login_private_root(self->config, NULL);
    }

    if (purge->store_dir == NULL && self->state_dir != NULL) {
        purge->store_root = clawt_agent_store_root(self->state_dir);
        purge->store_dir = clawt_agent_store_dir(self->state_dir,
                                                 purge->agent_id);
    }

    if (purge->kept == NULL && self->state_dir != NULL) {
        gchar *path;
        guint i;

        /* Not state_root: a copy's is the agents directory alone. */
        purge->kept_root = g_strdup(self->state_dir);
        purge->kept = g_ptr_array_new_with_free_func(g_free);
        for (i = 0; (path = clawt_daemon_dup_agent_kept_path(
                         self, i, purge->agent_id)) != NULL; i++)
            g_ptr_array_add(purge->kept, path);
    }

    if (purge->exchange_dir == NULL && self->exchange != NULL) {
        purge->exchange_root = g_strdup(
            clawt_exchange_get_root(self->exchange));
        purge->exchange_dir = g_build_filename(purge->exchange_root,
                                               purge->agent_id, NULL);
    }

    if (purge->browser == NULL && self->browsers != NULL) {
        g_autofree gchar *key = clawt_browser_manager_session_key(
            CLAWT_BROWSER_OWN, purge->agent_id, NULL);

        purge->browser = clawt_browser_manager_lookup(self->browsers, key);
    }

    /*
     * Which libreclaw runs matrix-forget: the one agents are started
     * with.  Read here as strings; finding it on disk is the writer's.
     */
    if (purge->libreclaw == NULL) {
        if (self->libreclaw_binary != NULL)
            purge->libreclaw = g_strdup(self->libreclaw_binary);
        else if (self->config != NULL)
            purge->libreclaw = clawt_config_get_path_value(
                self->config, "defaults.libreclaw_binary");
    }

    if (purge->context == NULL) {
        if (self->main_context != NULL)
            purge->context = g_main_context_ref(self->main_context);
        else
            purge->context = g_main_context_ref(g_main_context_default());
    }
}

ClawtAgentPurge *
clawt_daemon_agent_purge_begin(ClawtDaemon      *self,
                               ClawtAgentConfig *config,
                               GError          **error)
{
    g_autofree gchar *workspace = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    g_return_val_if_fail(config != NULL, NULL);

    workspace = clawt_agent_config_get_workspace(config);
    return clawt_daemon_agent_purge_begin_at(
        self, clawt_agent_config_get_id(config), workspace, error);
}

ClawtAgentPurge *
clawt_daemon_agent_purge_begin_at(ClawtDaemon  *self,
                                  const gchar  *agent_id,
                                  const gchar  *workspace,
                                  GError      **error)
{
    ClawtAgentPurge *purge;
    g_autofree gchar *state_root = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    state_root = clawt_config_get_path_value(self->config, "daemon.state_dir");

    if (agent_id == NULL || state_root == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                            "no state directory to remove anything from");
        return NULL;
    }

    purge = g_new0(ClawtAgentPurge, 1);
    purge->agent_id = g_strdup(agent_id);
    purge->workspace = g_strdup(workspace);
    purge->workspace_root = clawt_config_get_path_value(
        self->config, "defaults.workspace_root");
    purge->state_root = g_steal_pointer(&state_root);
    purge->state_dir = g_build_filename(purge->state_root, "agents",
                                        agent_id, NULL);
    purge->transcripts_dir = g_build_filename(purge->state_root,
                                              "transcripts", NULL);
    purge->transcripts = TRUE;
    purge->ok = TRUE;

    /* Before the caller stops the agent, so a render from that is dropped. */
    clawt_daemon_render_skip_agent(self, agent_id);

    return purge;
}

void
clawt_daemon_agent_purge_cancel(ClawtDaemon     *self,
                                ClawtAgentPurge *purge)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (purge == NULL)
        return;

    clawt_daemon_render_unskip_agent(self, purge->agent_id);
    purge->done_destroy = NULL;
    clawt_agent_purge_free(purge);
}

gboolean
clawt_daemon_agent_purge_finish(ClawtDaemon      *self,
                                ClawtAgentPurge  *purge,
                                gboolean         *was_linked,
                                GError          **error)
{
    const guint limit = clawt_store_writer_get_flush_limit();
    const gint64 deadline = g_get_monotonic_time() +
                            (gint64)limit * G_USEC_PER_SEC;
    gboolean ok;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(purge != NULL, FALSE);

    /*
     * Blocks until the jobs have removed the trees.  Forbidden on a
     * serving context: that caller defers and uses finish_then().  A
     * daemon on its way out waits no longer than for its other writes;
     * the purge then belongs to its jobs, and the teardown record to the
     * next start.
     */
    purge->done = NULL;
    purge->waited = TRUE;
    purge->log_failures = FALSE;
    purge_arm(self, purge);
    clawt_store_writer_push(purge_job, purge, NULL);

    g_mutex_lock(&purge_lock);
    while (!purge->finished) {
        if (limit == 0) {
            g_cond_wait(&purge_cond, &purge_lock);
        } else if (!g_cond_wait_until(&purge_cond, &purge_lock, deadline) &&
                   !purge->finished) {
            purge->abandoned = TRUE;
            g_mutex_unlock(&purge_lock);
            g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_TIMEOUT,
                                "still being removed; the next start of the "
                                "daemon goes on with it");
            return FALSE;
        }
    }
    g_mutex_unlock(&purge_lock);

    if (was_linked != NULL)
        *was_linked = purge->was_linked;

    ok = purge->ok;

    if (!ok)
        purge_set_error(purge, error);

    clawt_agent_purge_free(purge);
    return ok;
}

void
clawt_daemon_agent_purge_finish_then(ClawtDaemon         *self,
                                     ClawtAgentPurge     *purge,
                                     ClawtAgentPurgeDone  done,
                                     gpointer             data,
                                     GDestroyNotify       destroy)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(purge != NULL);
    g_return_if_fail(done != NULL);

    purge->done = done;
    purge->done_data = data;
    purge->done_destroy = destroy;
    purge->log_failures = FALSE;
    purge_arm(self, purge);

    /* The done idle frees the purge.  The push must not. */
    clawt_store_writer_push(purge_job, purge, NULL);
}

void
clawt_daemon_agent_purge_detach(ClawtDaemon     *self,
                                ClawtAgentPurge *purge)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(purge != NULL);

    purge->done = NULL;
    purge->done_data = NULL;
    purge->done_destroy = NULL;
    purge->log_failures = TRUE;
    purge_arm(self, purge);
    clawt_store_writer_push(purge_job, purge, NULL);
}

void
clawt_daemon_purge_two_dirs(ClawtDaemon *self,
                            const gchar *agent_id,
                            const gchar *workspace,
                            const gchar *workspace_root,
                            const gchar *what_workspace,
                            const gchar *state_dir,
                            const gchar *state_root,
                            const gchar *what_state)
{
    ClawtAgentPurge *purge;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(agent_id != NULL);

    purge = g_new0(ClawtAgentPurge, 1);
    purge->agent_id = g_strdup(agent_id);
    purge->workspace = g_strdup(workspace);
    purge->workspace_root = g_strdup(workspace_root);
    purge->state_dir = g_strdup(state_dir);
    purge->state_root = g_strdup(state_root);
    purge->what_workspace = g_strdup(what_workspace);
    purge->what_state = g_strdup(what_state);
    purge->try_all = TRUE;
    purge->log_failures = TRUE;
    purge->transcripts = FALSE;
    purge->ok = TRUE;
    purge_arm(self, purge);

    /* Freed by its last job.  No callback reads it. */
    clawt_store_writer_push(purge_job, purge, NULL);
}

/*
 * Lowest `order` first, and ties keep the order the configuration file
 * has them in.
 *
 * Stable on purpose: agents all sitting at the default 0 must come back
 * exactly as they were written, or a fleet nobody has reordered would
 * shuffle itself on every listing.
 */
/*
 * Where an agent's group sits: teamless first, then teams in their own
 * order.
 *
 * Teamless first because that is where the chief of staff lives, and
 * anything not yet assigned -- putting it at the bottom would bury the
 * one agent somebody talks to most under every team in the fleet.
 */
static gint
group_position(GPtrArray *teams, ClawtAgentConfig *config)
{
    const gchar *team = clawt_agent_config_get_string(config, "team");
    guint i;

    if (team == NULL || *team == '\0')
        return G_MININT;

    for (i = 0; i < teams->len; i++) {
        ClawtTeamSpec *spec = g_ptr_array_index(teams, i);

        if (g_strcmp0(spec->id, team) == 0)
            return (gint)i;
    }

    /*
     * A team nobody declared. Sorted after every declared one rather
     * than dropped, because the agent is real and hiding it is how a
     * typo in `agents.team` survives being looked at.
     */
    return G_MAXINT;
}

gint
clawt_daemon_compare_by_order(gconstpointer a, gconstpointer b,
                              gpointer user_data)
{
    GPtrArray *teams = user_data;
    ClawtAgentConfig *first = clawt_agent_get_config(*(ClawtAgent *const *)a);
    ClawtAgentConfig *second = clawt_agent_get_config(*(ClawtAgent *const *)b);
    gint left_group = group_position(teams, first);
    gint right_group = group_position(teams, second);
    gint64 left;
    gint64 right;

    /*
     * Grouped before ordered, so the sidebar can put a header out
     * whenever the team changes rather than gathering the fleet itself.
     * Two answers to what order the fleet is in is one too many.
     */
    if (left_group != right_group)
        return left_group < right_group ? -1 : 1;

    left = clawt_agent_config_get_int(first, "order");
    right = clawt_agent_config_get_int(second, "order");

    if (left == right)
        return 0;

    return left < right ? -1 : 1;
}


/*
 * An agent creating an agent, through the same door a person uses.
 *
 * It goes to clawt_daemon_create_agent() rather than reimplementing any of it,
 * which is the whole point: the validation, the rollback on a bad
 * computer, the reload and the start are one implementation. An agent
 * asking is not a reason to trust the request more, and the last time
 * two creation paths existed one of them skipped the check that refuses
 * a VM with no disk.
 */
/*
 * Whom a decision raised by @agent_id goes to first, or %NULL for the
 * operator alone: the delegator of the task the asking turn is working
 * on, when that is another agent and the task is still open.  A task
 * the operator or a routine created has nobody between the asker and
 * the operator, so its decisions go where they always did.
 */
static const gchar *
decision_delegator(ClawtDaemon *self, const gchar *agent_id,
                   ClawtDecision *decision)
{
    ClawtTask *task;
    const gchar *origin;

    if (self->tasks == NULL || clawt_decision_get_task(decision) == NULL)
        return NULL;

    task = clawt_task_manager_get(self->tasks,
                                  clawt_decision_get_task(decision));

    if (task == NULL || clawt_task_is_finished(task) ||
        g_strcmp0(clawt_task_get_assignee(task), agent_id) != 0)
        return NULL;

    origin = clawt_task_get_origin(task);

    if (origin == NULL || g_strcmp0(origin, agent_id) == 0 ||
        clawt_agent_manager_get(self->agents, origin) == NULL)
        return NULL;

    return origin;
}

/*
 * The notice that puts a routed decision in front of its delegator.
 *
 * Into the room the delegation was made in -- the conversation that
 * knows what the work was for -- and to the delegator alone, from the
 * system, closed: acting on it means a tool, and the one it names is
 * clawtilla_decision_answer.  No task id on it, because the delegator's
 * turn is not working on the asker's task, and a turn that thought it
 * was would parent its own delegations under somebody else's work.
 */
static void
route_decision_to_delegator(ClawtDaemon *self, ClawtDecision *decision)
{
    const gchar *delegator = clawt_decision_get_routed_to(decision);
    const gchar *asker = clawt_decision_get_agent(decision);
    ClawtTask *task = clawt_task_manager_get(self->tasks,
                                             clawt_decision_get_task(decision));
    ClawtRoom *room = NULL;
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GString) body = NULL;
    g_autofree gchar *question = NULL;
    g_autofree gchar *fallback = NULL;
    g_autofree gchar *options = NULL;

    if (self->router == NULL || self->rooms == NULL || delegator == NULL)
        return;

    if (task != NULL && clawt_task_get_room(task) != NULL)
        room = clawt_room_manager_get(self->rooms, clawt_task_get_room(task));

    /* Only a room the delegator is in (VENTURE #87). */
    if (room != NULL && !clawt_room_has_member(room, delegator))
        room = NULL;

    if (room == NULL)
        room = clawt_room_manager_get_direct(self->rooms, delegator, asker);

    if (room == NULL)
        return;

    /* The asker's words, inside a notice the daemon signs. */
    question = clawt_preamble_escape(clawt_decision_get_question(decision));
    fallback = clawt_preamble_escape(clawt_decision_get_default(decision));

    if (clawt_decision_get_options(decision) != NULL) {
        g_autofree gchar *joined = g_strjoinv(
            "\n  - ", (GStrv)clawt_decision_get_options(decision));

        options = clawt_preamble_escape(joined);
    }

    body = g_string_new(NULL);
    g_string_append_printf(body,
        "[clawtilla] '%s' has a decision about task %s, which you "
        "delegated to them, and it is put to you first.\n\n"
        "They ask: %s\n",
        asker, clawt_decision_get_task(decision),
        question != NULL ? question : "");

    if (options != NULL)
        g_string_append_printf(body, "Their options:\n  - %s\n", options);

    g_string_append_printf(body,
        "If nobody answers they will: %s\n\n"
        "Answer it with clawtilla_decision_answer (decision_id: \"%s\") if "
        "you can -- your answer replaces their default and reaches them at "
        "once. If it is your operator's call, leave it: it is in their "
        "decision inbox too, and they may answer first. They carry on with "
        "their default meanwhile, so do not tell them to wait.\n\n"
        "[clawtilla] This conversation is room '%s'. This notice closes "
        "the exchange -- nothing you write at the end of this turn is sent "
        "anywhere.",
        fallback != NULL ? fallback : "what they said",
        clawt_decision_get_id(decision), clawt_room_get_id(room));

    message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
                                body->str);
    clawt_message_set_depth(message, 0);
    clawt_message_set_invites_reply(message, FALSE);
    clawt_message_set_only_for(message, delegator);
    /* A question somebody is blocked on: never held for a digest. */
    clawt_message_set_priority(message, CLAWT_PRIORITY_HIGH);

    if (clawt_mailbox_router_send(self->router, message, &error) < 0)
        g_warning("decisions: %s's question could not be put to %s: %s",
                  asker, delegator,
                  error != NULL ? error->message : "unknown");
}

/*
 * An agent files a decision for its operator.
 *
 * The reply tells it what it is expected to do next, in as many words:
 * carry on with your default.  An agent that filed a question and then
 * waited would have turned a non-blocking inbox back into the blocking
 * one it replaces, and the tool description alone is not enough --
 * whatever a tool *returns* is what shapes the next turn.
 */
static gchar *
file_decision_for_tools(const gchar    *agent_id,
                        ClawtDecision  *decision,
                        gpointer        user_data,
                        GError        **error)
{
    ClawtDaemon *self = user_data;
    g_autofree gchar *id = NULL;
    const gchar *delegator;

    if (self->decisions == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "this daemon keeps no decision inbox");
        return NULL;
    }

    /*
     * Raised in a delegated turn, it goes to the delegator first: the
     * agent that handed the work over knows what it was for, and an
     * operator asked about every choice inside work they delegated to
     * a chief has been handed the chief's job.  Recorded before it is
     * posted, so the inbox shows who it was put to.
     */
    delegator = decision_delegator(self, agent_id, decision);
    clawt_decision_set_routed_to(decision, delegator);

    /*
     * Placed before it is stored, so the inline view and the inbox read
     * the same room from the same row.
     */
    clawt_daemon_decision_place(self, decision);

    id = clawt_decision_store_post(self->decisions, decision, error);

    if (id == NULL)
        return NULL;

    if (delegator != NULL)
        route_decision_to_delegator(self, decision);

    /*
     * Published, so a client that is open right now grows a badge
     * without polling -- the same stream every other surface folds over
     * -- and a chat showing the room it was asked from draws it there.
     */
    clawt_daemon_publish_decision_asked(self, decision);

    /*
     * And both turn budgets hold while the question is open.  Waiting on
     * a person is not a stall, and stopping a turn under an unanswered
     * question manufactures a stranded decision the daemon then has to
     * repair.
     */
    clawt_daemon_turn_hold(self, agent_id);

    return g_strdup_printf(
        "Filed as %s.%s%s%s Do not wait for it: carry on with what you said "
        "you would do (%s). If it is answered you will get a message, "
        "and you can change course then.",
        id,
        delegator != NULL ? " It was put to " : "",
        delegator != NULL ? delegator : "",
        delegator != NULL ? ", who delegated this work, first; your "
                            "operator sees it too." : "",
        clawt_decision_get_default(decision) != NULL
            ? clawt_decision_get_default(decision)
            : "your default");
}

/*
 * A delegator answers a decision put to it.  Being the delegator it was
 * routed to is the whole of the permission; the store refuses a second
 * answer, so the operator answering first is a refusal here with the
 * reason, not a silent overwrite.
 */
static gchar *
answer_decision_for_tools(const gchar  *agent_id,
                          const gchar  *decision_id,
                          const gchar  *answer,
                          gpointer      user_data,
                          GError      **error)
{
    ClawtDaemon *self = user_data;
    g_autoptr(ClawtDecision) decision = NULL;
    g_autoptr(ClawtDecision) settled = NULL;

    if (self->decisions == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_SUPPORTED,
                    "this daemon keeps no decision inbox");
        return NULL;
    }

    decision = clawt_decision_store_get(self->decisions, decision_id);

    if (decision == NULL ||
        g_strcmp0(clawt_decision_get_routed_to(decision), agent_id) != 0) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_PERMISSION_DENIED,
                    "'%s' is not a decision put to you. You answer only "
                    "the ones raised in work you delegated; the rest are "
                    "your operator's.", decision_id);
        return NULL;
    }

    settled = clawt_decision_store_answer_as(self->decisions, decision_id,
                                             answer, agent_id, error);

    if (settled == NULL)
        return NULL;

    clawt_daemon_deliver_decision_answer(self, settled);
    clawt_daemon_publish_decision_settled(self, settled, "answered");

    return g_strdup_printf(
        "Answered. %s has been told, and your operator's inbox shows it "
        "answered by you.", clawt_decision_get_agent(settled));
}

/*
 * Making a room on behalf of an agent that asked, through exactly the
 * path a person's room.create takes.
 *
 * The tool used to reach the room manager directly, which made the
 * object and nothing else -- so an agent's room was gone at the next
 * restart with its transcript orphaned, and every later edit to it
 * reported success while writing to a `rooms:` entry that did not
 * exist.
 */
static gboolean
create_room_for_tools(const gchar  *room_id,
                      const gchar  *name,
                      const gchar  *members,
                      gpointer      user_data,
                      GError      **error)
{
    ClawtDaemon *self = user_data;

    return clawt_daemon_create_room(self, room_id, name, members,
                                    error) != NULL;
}

/* The tool's answer, made once the agent exists (VENTURE #251). */
typedef struct {
    gboolean            start;
    ClawtDaemonMission *mission;  /* nullable: no purpose given */
    gchar              *text;     /* made at once, outside a request */
    GError             *error;    /* likewise */
} ToolCreateAnswer;

static void
tool_create_answer_clear(gpointer data)
{
    ToolCreateAnswer *answer = data;

    clawt_daemon_mission_release(answer->mission);
    g_free(answer->text);
    g_clear_error(&answer->error);
}

static void
tool_create_answer_release(gpointer data)
{
    g_rc_box_release_full(data, tool_create_answer_clear);
}

static gboolean replace_tool_text(JsonNode *node, const gchar *text);

/*
 * What the create tool says: created, whether the purpose landed, and
 * how the start it asked for went (@start_said, nullable).
 */
static gchar *
tool_create_text(const gchar *agent_id, ClawtDaemonMission *mission,
                 const gchar *start_said)
{
    GString *out = g_string_new(NULL);

    g_string_append_printf(out, "Created %s.", agent_id);

    /*
     * Said rather than swallowed.  The workspace directory outlives the
     * agent that was removed from it, so creating one under an id that
     * has been used before finds a SOUL.org already there -- and it is
     * left alone, because it is somebody's work.  Whoever wrote the
     * purpose has to be told it is not in the file, or they go on
     * believing the agent read it.
     */
    if (mission != NULL && mission->done && mission->error != NULL)
        g_string_append_printf(out,
            " Its purpose could not be written to SOUL.org (%s), so the "
            "agent has the template there instead -- write SOUL.org before "
            "it is given work.", mission->error);
    else if (mission != NULL && mission->done && !mission->written)
        g_string_append(out,
            " Its workspace already had a SOUL.org, so that file was left "
            "alone and the purpose is not in it -- edit SOUL.org if it "
            "should be.");

    if (start_said != NULL)
        g_string_append(out, start_said);

    return g_string_free(out, FALSE);
}

/* What the create tool says about the start it asked for. */
static gchar *
tool_create_start_text(const GError *error)
{
    if (error == NULL)
        return g_strdup(" It is running.");

    /*
     * Said rather than swallowed, and not an error: the agent exists and
     * its configuration is on disk. Whoever asked for it needs to know it
     * is not working *and* that it is there, because the second half is
     * what stops them making it twice.
     */
    return g_strdup_printf(
        " It exists but did not start: %s. It can be started again once "
        "that is fixed -- do not create it a second time.",
        error->message);
}

/*
 * The tool's answer, held with its request's saves and finished once the
 * purpose's scaffold and the start have landed (VENTURE #358): neither
 * is waited for on the loop.
 */
typedef struct {
    ClawtDaemon        *daemon;   /* not owned: the start's task holds it */
    JsonNode           *reply;    /* owned ref: the held answer */
    gchar              *agent_id;
    ClawtDaemonMission *mission;  /* owned ref, nullable */
    gpointer            hold;     /* nullable */
} ToolCreateFinish;

static void
tool_create_finish_free(gpointer data)
{
    ToolCreateFinish *finish = data;

    if (finish->hold != NULL)
        clawt_daemon_render_release(finish->daemon, finish->hold);
    g_clear_pointer(&finish->reply, json_node_unref);
    clawt_daemon_mission_release(finish->mission);
    g_free(finish->agent_id);
    g_free(finish);
}

static void
on_tool_create_started(ClawtDaemon  *self,
                       const gchar  *agent_id,
                       const GError *error,
                       gpointer      data)
{
    ToolCreateFinish *finish = data;
    g_autofree gchar *said = tool_create_start_text(error);
    g_autofree gchar *text = NULL;

    (void)self;
    (void)agent_id;

    /*
     * The purpose's scaffold was queued before the start's render, and
     * the worker applies them in order: it has landed by now.
     */
    text = tool_create_text(finish->agent_id, finish->mission, said);
    replace_tool_text(finish->reply, text);
}

/* No answer left to put it in: a purpose that did not land is logged. */
static void
on_tool_create_mission_logged(ClawtDaemon *self, gpointer data)
{
    ToolCreateFinish *finish = data;

    (void)self;

    if (finish->mission->error != NULL)
        g_warning("agent %s: its purpose could not be written to SOUL.org: "
                  "%s", finish->agent_id, finish->mission->error);
}

static void
on_tool_create_mission_landed(ClawtDaemon *self, gpointer data)
{
    ToolCreateFinish *finish = data;
    g_autofree gchar *text = tool_create_text(finish->agent_id,
                                              finish->mission, NULL);

    (void)self;

    replace_tool_text(finish->reply, text);
}

/*
 * The agent exists: started if asked, and the tool's text made -- put
 * into the answer held for the call, or kept for the call to return.
 * On an error the held answer already becomes the refusal.
 */
static void
on_tool_create_settled(ClawtDaemon  *self,
                       const gchar  *agent_id,
                       const GError *error,
                       gpointer      data)
{
    ToolCreateAnswer *answer = data;
    g_autofree gchar *text = NULL;

    if (error != NULL) {
        if (self->settle_reply == NULL)
            answer->error = g_error_copy(error);
        return;
    }

    /*
     * Held with its request's saves: what is still to come -- the start,
     * the purpose's scaffold -- finishes the held answer when it lands.
     * The start holds the reply with a render hold; the scaffold is a
     * render, which a held reply waits for anyway.
     */
    if (self->settle_reply != NULL && *self->settle_reply != NULL) {
        ToolCreateFinish *finish = g_new0(ToolCreateFinish, 1);

        finish->daemon = self;
        finish->reply = json_node_ref(*self->settle_reply);
        finish->agent_id = g_strdup(agent_id);
        finish->mission = (answer->mission != NULL)
            ? g_rc_box_acquire(answer->mission) : NULL;

        text = tool_create_text(agent_id, answer->mission, NULL);
        clawt_daemon_settle_tool_text(self, text);

        if (answer->start) {
            finish->hold = clawt_daemon_render_hold(self);
            clawt_daemon_start_agent_then(self, agent_id,
                                          on_tool_create_started, finish,
                                          tool_create_finish_free);
        } else if (answer->mission != NULL && !answer->mission->done) {
            clawt_daemon_render_after(self, answer->mission->seq,
                                      on_tool_create_mission_landed, finish,
                                      tool_create_finish_free);
        } else {
            tool_create_finish_free(finish);
        }
        return;
    }

    /*
     * No reply held for it: the create ran outside a request collecting
     * saves, so this answer is the text create_agent_for_tools() returns
     * now.  Nothing is waited for here -- this can run on the live loop --
     * so the start goes on in the background, and what is not known yet
     * is said to be on its way (a start that fails, or a purpose that
     * did not land, is logged when it is known).
     */
    text = tool_create_text(agent_id, answer->mission,
                            answer->start
                                ? " It is being started; a start that fails "
                                  "is reported in the daemon's log."
                                : NULL);

    if (answer->start)
        clawt_daemon_start_agent_then(self, agent_id, NULL, NULL, NULL);

    if (answer->mission != NULL && !answer->mission->done) {
        ToolCreateFinish *finish = g_new0(ToolCreateFinish, 1);

        finish->daemon = self;
        finish->agent_id = g_strdup(agent_id);
        finish->mission = g_rc_box_acquire(answer->mission);
        clawt_daemon_render_after(self, answer->mission->seq,
                                  on_tool_create_mission_logged, finish,
                                  tool_create_finish_free);
    }

    if (!clawt_daemon_settle_tool_text(self, text))
        answer->text = g_steal_pointer(&text);
}

static gchar *
create_agent_for_tools(const gchar  *agent_id,
                       const gchar  *purpose,
                       GHashTable   *settings,
                       gboolean      start,
                       gpointer      user_data,
                       GError      **error)
{
    ClawtDaemon *self = user_data;
    ToolCreateAnswer *answer;
    gchar *text;

    answer = g_rc_box_new0(ToolCreateAnswer);
    answer->start = start;

    /*
     * The agent exists, and is started, once its save has landed and the
     * reload after it has run (VENTURE #251); the text below holds the
     * call's answer until then and is replaced by the real one.  Outside
     * a request it has all happened before create returns.
     */
    if (!clawt_daemon_create_agent(self, agent_id, settings, purpose,
                                   &answer->mission,
                                   on_tool_create_settled,
                                   g_rc_box_acquire(answer),
                                   tool_create_answer_release, error)) {
        tool_create_answer_release(answer);
        return NULL;
    }

    if (answer->error != NULL) {
        g_propagate_error(error, g_steal_pointer(&answer->error));
        tool_create_answer_release(answer);
        return NULL;
    }

    text = (answer->text != NULL)
        ? g_steal_pointer(&answer->text)
        : g_strdup_printf("Created %s; it is being set up.", agent_id);
    tool_create_answer_release(answer);
    return text;
}

/*
 * The room @sender is answering @asker's request in, when what it sends
 * them now would be that answer; NULL otherwise.  See deliver_for_tools().
 */
static const gchar *
request_being_answered(ClawtDaemon *self, ClawtAgent *sender,
                       const gchar *asker, const gchar *turn_room)
{
	ClawtMailboxItem *input;
	const gchar *pair_id;
	ClawtRoom *pair;

	if (sender == NULL || self->rooms == NULL || asker == NULL ||
		clawt_agent_manager_get(self->agents, asker) == NULL)
		return NULL;

	pair = clawt_room_manager_get_direct(self->rooms,
		clawt_agent_get_id(sender), asker);
	if (pair == NULL)
		return NULL;

	pair_id = clawt_room_get_id(pair);
	input = clawt_agent_get_turn_input_in(sender, pair_id);

	if (input == NULL ||
		!(turn_room != NULL
			? g_strcmp0(turn_room, pair_id) == 0
			: clawt_agent_is_typing_in(sender, pair_id)) ||
		g_strcmp0(clawt_mailbox_item_get_from(input), asker) != 0 ||
		g_strcmp0(clawt_mailbox_item_get_room(input), pair_id) != 0 ||
		!clawt_mailbox_item_get_invites_reply(input) ||
		clawt_mailbox_item_get_task_id(input) != NULL ||
		!clawt_agent_get_turn_replies_in(sender, pair_id))
		return NULL;

	return pair_id;
}

static gboolean
deliver_for_tools(const gchar *from_agent, const gchar *target,
                  const gchar *body, const gchar *task_id, gint depth,
                  ClawtPriority priority, const gchar *turn_room,
				  guint flags, gpointer user_data, GError **error)
{
    ClawtDaemon *self = user_data;
	g_autoptr(ClawtMessage) message = NULL;
	ClawtAgent *sender = clawt_agent_manager_get(self->agents, from_agent);
	g_autofree gchar *composed = NULL;
	gboolean one_way = (flags & CLAWT_MCP_DELIVER_ONE_WAY) != 0;
	gboolean consult = (flags & CLAWT_MCP_DELIVER_CONSULT) != 0;
	ClawtTask *assignment = NULL;
	const gchar *answered_room = NULL;
	const gchar *asked_from = NULL;
	g_autofree gchar *stale = NULL;
	ClawtTask *about = (task_id != NULL && self->tasks != NULL)
		? clawt_task_manager_get(self->tasks, task_id) : NULL;
	const gchar *answer_to = (about != NULL &&
		g_strcmp0(clawt_task_get_thread_room(about), target) == 0)
		? clawt_task_get_assignee(about) : target;
	const gchar *guessed_id = NULL;
	const gchar *answers_wait = NULL;

	/*
	 * An agent answering what the assignee of its only open task asked is
	 * answering, whatever task the tool took the message to be about: with
	 * the id kept, the answer went out as one more request and the line
	 * the turn ended with was delivered as the answer (VENTURE #1023).  A
	 * task the caller named is where it wants its words.
	 */
	if ((flags & CLAWT_MCP_DELIVER_GUESSED) != 0 && !one_way && !consult &&
		request_being_answered(self, sender, answer_to, turn_room) != NULL) {
		guessed_id = task_id;
		target = answer_to;
		task_id = NULL;
	}

	stale = clawt_daemon_refuse_stale_answer(self, from_agent, answer_to,
		turn_room);
	if (stale != NULL) {
		g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_FAILED, stale);
		return FALSE;
	}

	/*
	 * The task's own assignment: its first delivery, from its delegator,
	 * to its assignee -- or into the task's own room, when it was given
	 * one with `thread: new`, which is the assignee by another name.
	 * The contract, the model and the consultation all hang off this,
	 * and none of them may attach to a later note on the same task.
	 */
	if (task_id != NULL && self->tasks != NULL) {
		ClawtTask *task = clawt_task_manager_get(self->tasks, task_id);

		if (task != NULL &&
			clawt_task_get_state(task) == CLAWT_TASK_PENDING &&
			g_strcmp0(clawt_task_get_origin(task), from_agent) == 0 &&
			(g_strcmp0(clawt_task_get_assignee(task), target) == 0 ||
			 (clawt_task_get_thread_room(task) != NULL &&
			  g_strcmp0(clawt_task_get_thread_room(task), target) == 0)))
			assignment = task;
	}

	/*
	 * The assignment itself: the delegator's words and then the daemon's
	 * closing contract, whose [clawtilla] line is genuine.  The router
	 * escapes an agent's body whole, which would defuse the contract
	 * too, so this one is composed here instead -- the delegator's part
	 * escaped, the contract kept, and the message marked as the daemon's
	 * composition.
	 *
	 * Recognised by the exact text clawt_task_assignment_guidance()
	 * writes for this task, sent by its delegator to its assignee before
	 * it has started.  Anything else -- a later note on the same task, a
	 * copy of the contract sent anywhere else -- is left to the router
	 * and escaped whole.  And since the only bytes left unescaped are
	 * the ones the daemon would have written itself, matching on text
	 * cannot let a forgery through.
	 */
	if (assignment != NULL) {
		g_autofree gchar *guidance =
			clawt_task_assignment_guidance_for(assignment);

		/*
		 * The whole closing text, checkout and all; or the bare contract
		 * from a caller that composed without the task in hand.
		 */
		if (!g_str_has_suffix(body, guidance)) {
			g_free(guidance);
			guidance = clawt_task_assignment_guidance(task_id);
		}

		if (g_str_has_suffix(body, guidance)) {
			g_autofree gchar *work = g_strndup(body,
				strlen(body) - strlen(guidance));
			g_autofree gchar *quoted = clawt_preamble_escape(work);

			composed = g_strconcat(quoted, guidance, NULL);
		}
	}

	message = clawt_message_new(target, from_agent,
		composed != NULL ? composed : body);
	clawt_message_set_composed(message, composed != NULL);
	clawt_message_set_task_id(message, task_id);
	if (composed != NULL && assignment != NULL)
		clawt_message_set_brief(message,
			clawt_task_get_owner_round(assignment));
	clawt_message_set_depth(message, depth);
	clawt_message_set_priority(message, priority);

	/*
	 * `reply: none`, onto the message, so the router stores it on every
	 * item and the receiver's turn is closed from the start.
	 */
	clawt_message_set_one_way(message, one_way);
	clawt_message_set_hand_over(message,
		(flags & CLAWT_MCP_DELIVER_HELD) != 0);

	/*
	 * A delegation that named a model: only the assignment itself, sent
	 * to the assignee, runs on it -- not the delegator's later notes on
	 * the same task, nor anything sent the other way.
	 */
	if (assignment != NULL && clawt_task_get_model(assignment) != NULL)
		clawt_message_set_model(message, clawt_task_get_model(assignment));

	/*
	 * A consultation: asked for by name on clawtilla_ask_agent, or read
	 * off the task for clawtilla_delegate's `mode: consult` -- and then
	 * only on the assignment, so the delegator's later note on the same
	 * task does not make the assignee's next turn one.  The router
	 * carries it onto the item and the turn it starts is offered no
	 * tool that acts.
	 */
	if (consult ||
		(assignment != NULL && clawt_task_get_consult(assignment)))
		clawt_message_set_consult(message, CLAWT_CONSULT_ASKED);

	/*
	 * Questions carry a snapshot of the calling turn through the peer's
	 * durable mailbox. Neither task assignments nor room posts need it:
	 * tasks already have settlement notices, and room posts are not
	 * requests to one peer. Do not guess between concurrent callers
	 * when an older harness provides no room. A one-way notice needs none
	 * either: nothing will answer it.
	 */
	/*
	 * A message to the agent whose request this turn is answering *is*
	 * the answer (since 0.34.0).
	 *
	 * A request earns one answer.  The answer used to be only the text
	 * the turn ended with, so an agent that answered properly -- by
	 * calling clawtilla_message_agent with its findings -- had answered
	 * twice: once with the call, which was a fresh request the asker
	 * was then invited to answer, and once more with whatever its CLI
	 * wrote on the way out ("Sent.").  Two turns for the asker where
	 * one was owed, and each of them able to do the same in return: one
	 * question between two agents that both worked this way cost
	 * fifty-three turns before max_hops ended every branch of it.
	 *
	 * So the first such message takes the request's place in the
	 * exchange exactly as the closing text would have -- it invites no
	 * answer, carries the request's context, and goes back to the
	 * conversation that asked -- and the turn's invite is spent, so the
	 * closing text goes nowhere.  Anything the agent sends the asker
	 * after that is a request of its own.
	 */
	/*
	 * Sent about the task that waits on it, the answer goes to the task's
	 * room and is still the answer: left unspent, the turn's closing line
	 * reached the assignee as a second one (VENTURE #1029).
	 */
	if (about != NULL && task_id != NULL && !one_way && !consult &&
		clawt_task_get_state(about) == CLAWT_TASK_BLOCKED &&
		g_strcmp0(clawt_task_get_waiting_on(about), from_agent) == 0 &&
		g_strcmp0(clawt_task_get_asked_by(about), answer_to) == 0) {
		answers_wait = request_being_answered(self, sender, answer_to,
			turn_room);

		if (answers_wait != NULL)
			clawt_message_set_invites_reply(message, FALSE);
	}

	if (task_id == NULL && !one_way && !consult) {
		answered_room = request_being_answered(self, sender, target,
			turn_room);

		if (answered_room != NULL) {
			clawt_message_set_invites_reply(message, FALSE);
			correlate_answer(message,
				clawt_agent_get_turn_input_in(sender, answered_room),
				answered_room);

			/* Asked from the work itself, the answer is part of it. */
			if (guessed_id != NULL &&
				g_strcmp0(clawt_message_get_request_task(message),
				          guessed_id) == 0)
				clawt_message_set_task_id(message, guessed_id);
		}
	}

	if (answered_room != NULL) {
		gboolean handed = hand_answer_back(self, message, answered_room,
		                                   from_agent, target);

		if (!handed &&
			clawt_mailbox_router_send(self->router, message, error) < 0)
			return FALSE;

		clawt_agent_close_turn_exchange(sender, answered_room);

		return TRUE;
	}

	if (sender != NULL && task_id == NULL && !one_way &&
		clawt_agent_manager_get(self->agents, target) != NULL) {
		const gchar *request_room = turn_room;

		if (request_room == NULL && clawt_agent_get_typing_rooms(sender) <= 1) {
			request_room = clawt_agent_get_last_turn_room(sender);
			/* A newer, ended room must not stand in for the one still live. */
			if (clawt_agent_get_typing_rooms(sender) != 0 &&
				!clawt_agent_is_typing_in(sender, request_room))
				request_room = NULL;
		}
		if (request_room != NULL) {
			clawt_message_set_request_context(message, request_room,
				clawt_agent_get_turn_origin_in(sender, request_room),
				clawt_agent_get_turn_task_id_in(sender, request_room));
			asked_from = request_room;
		}
	}

	if (clawt_mailbox_router_send(self->router, message, error) < 0)
		return FALSE;

	if (answers_wait != NULL)
		clawt_agent_close_turn_exchange(sender, answers_wait);

	clawt_daemon_note_answer_sent(self, from_agent, answer_to, turn_room);

	/*
	 * What this call means for the text the turn ends with (0.34.2):
	 * a request sent from a conversation makes that text an interim
	 * line, and a message to the operator makes it a repeat.
	 */
	if (asked_from != NULL)
		clawt_agent_note_turn_asked(sender, asked_from, target);

	if (sender != NULL && is_operator_room(target) &&
		(turn_room == NULL || g_strcmp0(turn_room, target) == 0))
		clawt_agent_note_turn_told_operator(sender, target);

    /*
     * This is where clawtilla_message_user arrives, which is the whole
     * point of the notifier: an agent that asked a question and waited
     * had, until now, silently stopped.
     */
    if (is_operator_room(target))
        notify_user_message(self, from_agent, body, target);

    return TRUE;
}

/* ── Agents ──────────────────────────────────────────────────────── */

/*
 * The I/O an agent start does before its files are rendered, gathered so
 * it can run on a worker rather than on the daemon's main context:
 *
 *  - its own IPC socket bound (a mkdir, and a connect probe of a stale
 *    path that can wait on somebody else's listener);
 *  - the exchange's directories made and its cap enforced (a walk of
 *    the whole exchange);
 *  - its computer's sandbox resolved (a realpath() per root, grant and
 *    mount source, which waits as long as a hung network mount does);
 *  - its desktop's backend probed (a connect() to gowl's socket).
 *
 * start_agent_prepare() says what is needed, start_probes_run() does it
 * on any thread and start_probes_apply() acts on the answers back on the
 * main context.  Every input is a copy or a reference to something safe
 * on a worker; nothing of the daemon's is read while it runs.
 */
typedef struct {
    gchar               *agent_id;

    gchar               *socket_path;     /* NULL: nothing to bind */
    gboolean             socket_claimed;  /* in agent_socket_binds */
    GSocket             *socket;
    GError              *socket_error;

    /* The read-only one in its container; NULL when it has none. */
    gchar               *read_path;
    GSocket             *read_socket;
    GError              *read_error;

    ClawtExchange       *exchange;        /* NULL: nothing to prepare */
    GError              *exchange_error;

    ClawtSandbox        *sandbox;         /* NULL: nothing to resolve */

    gboolean             describe;        /* the computer is new: say so */
    ClawtDesktop        *desktop;         /* NULL: none to probe */
    ClawtDesktopBackend  backend;
    GStrv                mount_sources;   /* as written, to describe */
    GHashTable          *resolved;        /* source -> resolved */
} StartProbes;

/* A socket bound and never adopted is nobody's: its file goes. */
static void
start_probes_drop_sockets(StartProbes *probes)
{
    if (probes->socket != NULL) {
        g_socket_close(probes->socket, NULL);
        g_unlink(probes->socket_path);
        g_clear_object(&probes->socket);
    }
    if (probes->read_socket != NULL) {
        g_socket_close(probes->read_socket, NULL);
        g_unlink(probes->read_path);
        g_clear_object(&probes->read_socket);
    }
}

static void
start_probes_free(StartProbes *probes)
{
    if (probes == NULL)
        return;

    start_probes_drop_sockets(probes);
    g_free(probes->agent_id);
    g_free(probes->socket_path);
    g_clear_error(&probes->socket_error);
    g_free(probes->read_path);
    g_clear_error(&probes->read_error);
    g_clear_object(&probes->exchange);
    g_clear_error(&probes->exchange_error);
    g_clear_object(&probes->sandbox);
    g_clear_object(&probes->desktop);
    g_strfreev(probes->mount_sources);
    g_clear_pointer(&probes->resolved, g_hash_table_unref);
    g_free(probes);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(StartProbes, start_probes_free)

static gint next_bind_delay_ms;   /* atomic */

void
clawt_daemon_start_set_next_bind_delay(guint milliseconds)
{
    g_atomic_int_set(&next_bind_delay_ms, (gint)milliseconds);
}

/* Waits, on whichever thread it is called from. */
static void
start_probes_run(StartProbes *probes)
{
    /* The test hook's slow bind: this one, and not the next. */
    if (probes->socket_path != NULL) {
        gint delay = g_atomic_int_exchange(&next_bind_delay_ms, 0);

        if (delay > 0)
            g_usleep((gulong)delay * 1000);
    }

    if (probes->socket_path != NULL)
        probes->socket = clawt_ipc_agent_socket_bind(probes->socket_path,
                                                     &probes->socket_error);

    if (probes->read_path != NULL)
        probes->read_socket = clawt_ipc_read_socket_bind(probes->read_path,
                                                         &probes->read_error);

    if (probes->exchange != NULL)
        clawt_exchange_prepare(probes->exchange, probes->agent_id,
                               &probes->exchange_error);

    if (probes->sandbox != NULL)
        clawt_sandbox_resolve(probes->sandbox);

    if (probes->desktop != NULL)
        probes->backend = clawt_desktop_probe_backend(probes->desktop);

    if (probes->mount_sources != NULL) {
        guint i;

        probes->resolved = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, g_free);
        for (i = 0; probes->mount_sources[i] != NULL; i++)
            g_hash_table_replace(
                probes->resolved, g_strdup(probes->mount_sources[i]),
                clawt_mount_resolve_path(probes->mount_sources[i]));
    }
}

/* The sandbox a computer checks paths with, if it is one that has one. */
static ClawtSandbox *
computer_sandbox(ClawtComputer *computer)
{
    if (CLAWT_IS_DISPLAY_COMPUTER(computer))
        return clawt_host_computer_get_sandbox(
            clawt_display_computer_get_host(
                CLAWT_DISPLAY_COMPUTER(computer)));

    if (CLAWT_IS_HOST_COMPUTER(computer))
        return clawt_host_computer_get_sandbox(
            CLAWT_HOST_COMPUTER(computer));

    return NULL;
}

static void
apply_mounts(ClawtDaemon *self, ClawtAgent *agent, ClawtComputer *computer,
             StartProbes *probes)
{
    /*
     * The agent's own mounts are NOT applied here.
     *
     * clawt_computer_factory_create() already did it -- building a
     * computer from a config is its whole job, and it also fills in the
     * mount type per backend. Doing it again here added every mount
     * twice, and podman refuses a create with a duplicate destination:
     * "\"/work\": duplicate mount destination". It went unseen because
     * no client could add a mount until now, so nobody had one.
     */

    /*
     * Every computer that can hold one gets the exchange unless the
     * agent turned it off, because the alternative is each pair of
     * agents needing a hand-wired mount before they can pass a file.
     *
     * The mounts are added here and the directories made by the start
     * probes, before the computer is started (start_probes_run()):
     * making them -- and the cap's walk of the whole exchange -- was
     * main-context I/O on every first start.  A directory that could not
     * be made is warned about there, as it was here; the mounts carry
     * `create`, so the backend's own start makes or refuses them too.
     */
    if (clawt_daemon_computer_share_exchange(self,
                                             clawt_agent_get_config(agent),
                                             computer))
        g_set_object(&probes->exchange, self->exchange);
}

/*
 * An agent whose files clawtilla refused to render, and why.
 *
 * A refusal is not always the daemon's fault: the renderer turns down a
 * `libreclaw:` passthrough that redeclares a section clawtilla renders
 * itself, and that section is something the operator just typed.  Left as
 * a g_warning, the refusal reached the journal and nowhere else -- so the
 * agent kept running on its previous config.yaml and the edit looked
 * ignored rather than rejected.  Collected here so the caller can say so.
 */
static void
render_refusal_free(gpointer data)
{
    RenderRefusal *refusal = data;

    g_free(refusal->agent_id);
    g_free(refusal->message);
    g_free(refusal);
}

/*
 * Renders every agent's files, whether or not it is running.
 *
 * Done up front rather than at start time only, because the link token is
 * written here and an agent started by hand -- or by systemd, or inside a
 * container someone else brought up -- has to be able to authenticate
 * without clawtilla having launched it.
 *
 * One agent's refusal never stops the others: a fleet that would not
 * reload because one agent's block is wrong is a fleet one typo can hold
 * hostage.  @refusals, when it is not %NULL, collects the ones that were
 * turned down so whoever asked can be told.
 */
/*
 * Rebuild the skill library from whatever the config now says.
 *
 * Called from start and from reload rather than from a lazy getter,
 * because the library holds a #GFileMonitor: a getter would attach one
 * on whichever context happened to call it first, and for an embedded
 * daemon that is the difference between a watch that works and one that
 * never fires.  Here it is always the daemon's own.
 */
void
clawt_daemon_reload_skills(ClawtDaemon *self)
{
    g_autofree gchar *directory = NULL;

    g_clear_object(&self->skills);

    /*
     * Cleared first, on every path.  Three of the four ways out of this
     * function leave no library at all, and the tools holding a pointer
     * to the one that was just unreffed is a use-after-free reached by
     * an ordinary tool call.
     */
    if (self->mcp_tools != NULL)
        clawt_mcp_tools_set_skill_library(self->mcp_tools, NULL);

    if (self->config == NULL)
        return;

    /*
     * Off means off, not empty.  A fleet that has turned skills off
     * should pay nothing -- no scan, no watch, no links written into a
     * workspace -- and every reader treats a NULL library as "no
     * skills" rather than as a failure.
     */
    if (!clawt_config_get_boolean(self->config, "skills.enabled"))
        return;

    directory = clawt_config_get_path_value(self->config, "skills.dir");

    if (directory == NULL || *directory == '\0')
        return;

    /*
     * Bundled skills first, so the scan below sees them -- into the
     * daemon's own state directory, never into skills.dir. That is the
     * person's library and defaults to their home, so installing there
     * wrote into the real ~/.clawtilla/skills from every daemon left on
     * the default, `make test` included. A failure is a warning: the
     * fleet's own skills still load, and an agent's web tools still work
     * without the skill that explains them.
     */
    /* Once, before the first scan: an import may be under way on a reload. */
    if (!self->packs_recovered) {
        self->packs_recovered = TRUE;
        clawt_fleet_pack_recover(directory, clawt_config_get_path(self->config));
    }
    self->skills = clawt_skill_library_new(directory);

    /* skills.extra_dirs: read, never written; their settings live with ours */
    {
        g_auto(GStrv) extra = clawt_config_get_string_list(self->config, "skills.extra_dirs");
        g_autofree gchar *settings = g_build_filename(self->state_dir, "skill-settings", NULL);
        guint i;

        for (i = 0; extra != NULL && extra[i] != NULL; i++) {
            g_autofree gchar *path = clawt_expand_path(g_strstrip(extra[i]));

            clawt_skill_library_add_extra_directory(self->skills, path);
        }
        clawt_skill_library_set_settings_directory(self->skills, settings);
    }
    {
        g_autoptr(GError) bundled_error = NULL;
        g_autofree gchar *bundled = g_build_filename(self->state_dir,
                                                     "bundled-skills", NULL);

        if (!clawt_skill_install_bundled(bundled, &bundled_error))
            g_warning("skills: %s", bundled_error->message);
        clawt_skill_library_set_bundled_directory(self->skills, bundled);
    }
    clawt_skill_library_scan(self->skills);

    /*
     * Watching is what makes editing a SKILL.md take effect without a
     * reload.  The monitor and its debounce are attached to whatever is
     * thread-default here, which is the daemon's context: start() and
     * reload() both run on it.
     */
    clawt_skill_library_set_watching(self->skills, TRUE);

    {
        GPtrArray *problems = clawt_skill_library_get_problems(self->skills);
        guint i;

        for (i = 0; i < problems->len; i++)
            g_warning("skills: %s", (const gchar *)
                      g_ptr_array_index(problems, i));
    }

    /*
     * The agent-facing tools read the same library, so they are handed
     * the new one here.  The old pointer is dangling the moment
     * g_clear_object() above runs, and an agent calling
     * clawtilla_skill_list between a reload and a restart is entirely
     * ordinary.
     */
    if (self->mcp_tools != NULL)
        clawt_mcp_tools_set_skill_library(self->mcp_tools, self->skills);

    /* the new library's writes are kept as versions too */
    clawt_daemon_revisions_watch_skills(self);
}

    /*
 * The `# BEGIN clawtilla projects` region of one agent's PROJECTS.org:
 * what each of its projects is for, where it lives, who reviews it and
 * what it may spend -- and, when the project names them, its VENTURE
 * milestone and goal as the mirror last read them (0.46.0).  Not this
 * month's spend: that changes every turn, and an identity file that
 * changes every turn is a prompt that never settles.
 */
static void
plan_projects_region(ClawtDaemon      *self,
                     const gchar      *agent_id,
                     ClawtAgentConfig *config,
                     ClawtFilePlan    *plan)
{
    g_autoptr(GPtrArray) projects = clawt_config_get_projects(self->config);
    g_autoptr(GString) described = g_string_new(NULL);
    guint p;

    for (p = 0; p < projects->len; p++) {
        ClawtProjectSpec *spec = g_ptr_array_index(projects, p);

        if (!clawt_project_spec_has_agent(spec, agent_id))
            continue;

        g_string_append_printf(described, "* %s (~%s~)\n\n",
            spec->name != NULL ? spec->name : spec->id, spec->id);
        if (spec->goal != NULL)
            g_string_append_printf(described, "- Goal :: %s\n",
                                   spec->goal);
        if (spec->directory != NULL)
            g_string_append_printf(described,
                "- Directory :: =%s= (pass it as ~repo~ to "
                "~clawtilla_delegate~ for a checkout of its own)\n",
                spec->directory);
        if (spec->review_by != NULL)
            g_string_append_printf(described, "- Reviewed by :: %s\n",
                                   spec->review_by);
        if (self->task_store != NULL &&
            (spec->venture_milestone_id > 0 ||
             spec->venture_goal_id > 0)) {
            g_autofree gchar *line = clawt_venture_mirror_context_line(
                self->task_store, spec->venture_milestone_id,
                spec->venture_goal_id);

            if (line != NULL)
                g_string_append_printf(described, "- In VENTURE :: %s\n",
                                       line);
        }
        if (spec->monthly_budget_usd > 0)
            g_string_append_printf(described,
                "- Budget :: $%.2f a month%s\n",
                spec->monthly_budget_usd,
                spec->budget_hard_stop
                    ? "; new work is refused once it is spent" : "");
        g_string_append_c(described, '\n');
    }

    {
        g_autofree gchar *prefix = g_strdup_printf("agent %s: ", agent_id);

        clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_WARN,
                                    prefix);
        clawt_workspace_plan_projects(config, described->str, plan);
    }
}

void
clawt_daemon_refresh_projects_regions(ClawtDaemon *self)
{
    GPtrArray *agents;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    agents = clawt_agent_manager_list(self->agents);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgent *agent = g_ptr_array_index(agents, i);
        ClawtAgentConfig *config = clawt_agent_get_config(agent);
        ClawtFilePlan *plan;

        if (clawt_agent_config_is_shadow(config))
            continue;

        /* Written by the render worker (VENTURE #358). */
        plan = clawt_file_plan_new(clawt_agent_get_id(agent));
        plan_projects_region(self, clawt_agent_get_id(agent), config, plan);
        clawt_daemon_render_enqueue(self, plan, NULL, NULL, NULL);
    }
}

/*
 * Every region clawtilla owns in one agent's persona, brought up to date.
 *
 * One function, because the alternative was a list of them at each call
 * site and that list had already drifted: starting an agent refreshed
 * the integrations region and the computer region and left the tools,
 * the skills and the operator profile as they were.  The tool region's
 * own marker says "rewritten on every start" -- true of a *daemon*
 * start, false of an agent one, so `clawtilla agent restart` looked like
 * the way to hand an agent a corrected file and was not.
 *
 * Each of these validates before it writes: replace_region() builds what
 * the region should say and compares it with what is on disk, so a start
 * that changes nothing writes nothing.  Calling it from both paths is
 * therefore a read on the common one, and the markers stop being a
 * promise about which entry point somebody happened to use.
 *
 * A warning per region rather than a failure.  A stale paragraph in a
 * prompt is worse than a fresh one and better than an agent that will
 * not start.
 */
/* On the render worker: what the fleet knows about its operator. */
static gchar *
render_operator_profile(gpointer data)
{
    return clawt_operator_profile_render(CLAWT_OPERATOR_PROFILE(data), 0);
}

static void
plan_agent_regions(ClawtDaemon      *self,
                   const gchar      *agent_id,
                   ClawtAgentConfig *config,
                   ClawtFilePlan    *plan)
{
    g_autofree gchar *prefix = NULL;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL || config == NULL)
        return;

    /*
     * Each region its own group, as each was its own call: one that
     * cannot be written is warned about and the others still are.
     */
    prefix = g_strdup_printf("agent %s: ", agent_id);

    /*
     * ...and the tools it actually has, from the live gate.
     *
     * Written here rather than in the renderer because this is the
     * only place that knows both the agent's capabilities and its
     * permissions. Without it TOOLS.org carries whatever table was
     * scaffolded, and a tool granted afterwards never appears --
     * which a chief-of-staff read as not having it, on the day it
     * was given the tool to create agents.
     */
    if (self->mcp_tools != NULL) {
        g_autofree gchar *listing =
            clawt_mcp_tools_describe_for_agent(self->mcp_tools,
                                               agent_id);

        if (listing != NULL) {
            clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_WARN,
                                        prefix);
            clawt_workspace_plan_tool_list(config, listing, plan);
        }
    }

    /*
     * ...and the skills, linked where this agent's own CLI looks.
     *
     * Here rather than in the renderer for the same reason the tool
     * list is: the renderer writes a config file, and this writes
     * into a workspace against a library only the daemon holds.
     * Both halves go together -- a link with no paragraph in
     * TOOLS.org is a procedure the agent has and does not know it
     * has, and this project has already paid for that once with a
     * tool table written at scaffold time and never again.
     */
    if (self->skills != NULL) {
        g_autoptr(GPtrArray) bindings = NULL;

        /*
         * The links, commands and manifest are written on the store
         * writer (VENTURE #416): resolved here, where the config and the
         * library live, and made there, in order with every other
         * provision of this agent.
         */
        provision_skills_queued(self, agent_id,
            clawt_skill_provision_prepare(self->config, config,
                                          self->skills));

        bindings = clawt_skill_resolve_for_agent(self->config, config,
                                                 self->skills);

        {
            g_autofree gchar *described =
                clawt_skill_provision_describe(bindings);

            clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_WARN,
                                        prefix);
            clawt_workspace_plan_skills(config, described, plan);
        }
    }

    /*
     * The persona files as they then stand go to their history once the
     * plan has landed (record_rendered_persona()): recorded from here,
     * before the worker has written them, a workspace scaffolded by this
     * very render had nothing to record (VENTURE #358).
     */

    /* ...the projects it works in. */
    plan_projects_region(self, agent_id, config, plan);

    /*
     * ...and what the fleet knows about the person it works for.
     *
     * Here rather than at agent creation, so an agent made on day
     * one and an agent made on day ninety are told the same thing.
     * `memories.operator_profile` off writes NULL, which removes the
     * region: a setting somebody turned off must leave nothing
     * behind in a prompt that is already written.
     */
    if (self->operator_profile != NULL) {
        clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_WARN,
                                    prefix);

        /*
         * Read by the render worker, not here.  The profile is
         * OPERATOR.org plus the fleet's memory store, a sqlite read, and
         * this runs on the main context for every agent start and every
         * agent of a fleet render -- so a slow disk under the store held
         * the loop once per agent.  ClawtOperatorProfile is safe to read
         * from the worker: its path is fixed at construction and the
         * memory scopes take their own lock.
         */
        if (clawt_config_get_boolean(self->config,
                                     "memories.operator_profile"))
            clawt_workspace_plan_operator_profile_deferred(
                config, render_operator_profile,
                g_object_ref(self->operator_profile), g_object_unref,
                plan);
        else
            clawt_workspace_plan_operator_profile(config, NULL, plan);
    }
}

/*
 * An agent's render has landed: the persona files as they now stand, for
 * their history -- a file the agent or a person edited since the last
 * time is a version.  Read on the history's own thread (VENTURE #247).
 */
static void
record_rendered_persona(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtAgentConfig *config = (self->config != NULL && agent_id != NULL)
        ? clawt_config_get_agent(self->config, agent_id) : NULL;

    if (config != NULL)
        clawt_daemon_revisions_record_persona(self, config, NULL, "edit");
}

static void
on_agent_rendered(ClawtDaemon                *self,
                  const gchar                *agent_id,
                  const ClawtFilePlanOutcome *outcome,
                  gpointer                    data)
{
    (void)outcome;
    (void)data;

    record_rendered_persona(self, agent_id);
}

/*
 * The writes of one agent's render that clawt_config_write_agent_files()
 * used to make -- scaffold, .mcp.json, integrations region, token,
 * credentials, config.yaml -- planned into @plan.  A render the config
 * refuses is refused here, synchronously, and adds nothing: it is
 * planned into a plan of its own and kept only when it is whole.
 */
static gboolean
plan_agent_files(ClawtDaemon      *self,
                 ClawtAgentConfig *config,
                 ClawtFilePlan    *plan,
                 gchar           **config_path,
                 GError          **error)
{
    ClawtFilePlan *files;

    files = clawt_file_plan_new(clawt_agent_config_get_id(config));

    if (!clawt_config_plan_agent_files(self->config, config,
                                       self->link_socket, files,
                                       config_path, error)) {
        clawt_file_plan_free(files);
        return FALSE;
    }

    clawt_file_plan_absorb(plan, files);
    return TRUE;
}

void
clawt_daemon_refresh_tool_list(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtAgent *agent;
    ClawtAgentConfig *config;
    g_autofree gchar *listing = NULL;
    g_autofree gchar *prefix = NULL;
    ClawtFilePlan *plan;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (agent_id == NULL || self->mcp_tools == NULL || self->agents == NULL)
        return;

    agent = clawt_agent_manager_get(self->agents, agent_id);
    config = (agent != NULL) ? clawt_agent_get_config(agent) : NULL;

    if (config == NULL || clawt_agent_config_is_shadow(config))
        return;

    listing = clawt_mcp_tools_describe_for_agent(self->mcp_tools, agent_id);
    if (listing == NULL)
        return;

    /* Only the tool list region, through the queue, as a team change. */
    prefix = g_strdup_printf("agent %s: ", agent_id);
    plan = clawt_file_plan_new(agent_id);
    clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_WARN, prefix);
    clawt_workspace_plan_tool_list(config, listing, plan);
    clawt_daemon_render_enqueue(self, plan, NULL, NULL, NULL);
}

void
clawt_daemon_render_team_roster(ClawtDaemon *self, const gchar *team_id)
{
    GPtrArray *agents;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (team_id == NULL || self->mcp_tools == NULL || self->agents == NULL)
        return;

    agents = clawt_agent_manager_list(self->agents);

    /*
     * Whoever's "Who is here" table lists the team's remote members
     * (clawt-mcp-tools.c): the chief of staff for every team, a lead for
     * its own.  Only the tool list region -- the rest of the persona did
     * not change -- and through the queue, so it cannot race the other
     * regions of the same file (VENTURE #370).
     */
    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgent *agent = g_ptr_array_index(agents, i);
        ClawtAgentConfig *config = clawt_agent_get_config(agent);
        const gchar *agent_id = clawt_agent_get_id(agent);
        g_autofree gchar *listing = NULL;
        g_autofree gchar *prefix = NULL;
        gboolean chief;
        gboolean leads;
        ClawtFilePlan *plan;

        if (config == NULL || clawt_agent_config_is_shadow(config))
            continue;

        chief = clawt_agent_config_get_boolean(config, "chief_of_staff");
        leads = clawt_team_role_of(config) == CLAWT_TEAM_LEAD &&
                g_strcmp0(clawt_agent_config_get_string(config, "team"),
                          team_id) == 0;
        if (!chief && !leads)
            continue;

        listing = clawt_mcp_tools_describe_for_agent(self->mcp_tools,
                                                     agent_id);
        if (listing == NULL)
            continue;

        prefix = g_strdup_printf("agent %s: ", agent_id);
        plan = clawt_file_plan_new(agent_id);
        clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_WARN,
                                    prefix);
        clawt_workspace_plan_tool_list(config, listing, plan);
        clawt_daemon_render_enqueue(self, plan, NULL, NULL, NULL);
    }
}

/*
 * Would this agent render, as it stands right now?
 *
 * Nothing is written: the YAML is built and thrown away.  That is the
 * whole value of it -- it lets a caller ask the renderer's question
 * before committing to the answer, which is the difference between
 * refusing a change and reporting one it has already made.
 */
gboolean
clawt_daemon_agent_renders(ClawtDaemon      *self,
                           ClawtAgentConfig *agent,
                           GError          **error)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return clawt_daemon_agent_renders_in(self, self->config, agent, error);
}

/*
 * The same question against a config that is not the daemon's yet: a
 * fleet pack merged in, a revision about to be restored (VENTURE #731).
 */
gboolean
clawt_daemon_agent_renders_in(ClawtDaemon      *self,
                              ClawtConfig      *config,
                              ClawtAgentConfig *agent,
                              GError          **error)
{
    g_autofree gchar *state_dir = NULL;

    g_return_val_if_fail(self != NULL, FALSE);
    g_return_val_if_fail(config != NULL, FALSE);
    g_return_val_if_fail(agent != NULL, FALSE);

    /*
     * Quietly: the agent is rendered for real afterwards, and that is the
     * render that reports a value it replaces -- once, not once a probe.
     */
    state_dir = clawt_config_agent_state_dir(config,
                                             clawt_agent_config_get_id(agent));

    return clawt_config_render_agent_check(config, agent, self->link_socket,
                                           state_dir, error);
}

/*
 * Whether @proposed, a whole config about to replace the daemon's, would
 * leave an agent that cannot render -- asked before anything is saved
 * (VENTURE #731).
 *
 * fleet.import and a config revision restore wrote the new text first
 * and re-rendered after, so an agent the new text broke (an embedded one
 * under a matrix-glib integration, a passthrough redeclaring `ai:`) was
 * saved, reported in `refused`, and left on its old config.yaml.  Only
 * what the new text breaks is counted, as agent.set counts only what its
 * change breaks: an agent that does not render in the config as it
 * stands is not this request's doing.  A shadow is never rendered, so it
 * is not asked.
 */
gboolean
clawt_daemon_config_renders(ClawtDaemon  *self,
                            ClawtConfig  *proposed,
                            GError      **error)
{
    g_autoptr(GString) broken = g_string_new(NULL);
    GPtrArray *agents;
    guint count = 0;
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(proposed != NULL, FALSE);

    agents = clawt_config_get_agents(proposed);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(agents, i);
        const gchar *agent_id = clawt_agent_config_get_id(agent);
        ClawtAgentConfig *now;
        g_autoptr(GError) refusal = NULL;

        if (clawt_agent_config_is_shadow(agent) ||
            clawt_daemon_agent_renders_in(self, proposed, agent, &refusal))
            continue;

        now = clawt_config_get_agent(self->config, agent_id);
        if (now != NULL &&
            (clawt_agent_config_is_shadow(now) ||
             !clawt_daemon_agent_renders(self, now, NULL)))
            continue;

        g_string_append_printf(broken, "%s%s (%s)", count > 0 ? "; " : "",
                               agent_id,
                               refusal != NULL ? refusal->message
                                               : "it would not render");
        count++;
    }

    if (count == 0)
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                "nothing was saved: %s would not render with this config: %s",
                count == 1 ? "this agent" : "these agents", broken->str);
    return FALSE;
}

void
clawt_daemon_render_agent_landed(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    record_rendered_persona(self, agent_id);
}

gboolean
clawt_daemon_render_plan_agent(ClawtDaemon           *self,
                               const gchar           *agent_id,
                               ClawtDaemonRenderDone  done,
                               gpointer               data,
                               GDestroyNotify         destroy,
                               gchar                **refused)
{
    ClawtAgent *agent;
    ClawtAgentConfig *config;
    g_autoptr(GError) error = NULL;
    ClawtFilePlan *plan;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(agent_id != NULL, FALSE);

    /*
     * Looked up rather than handed in: the fleet pass plans agents over
     * several turns of the loop, and one removed in between is skipped
     * rather than planned from a config that is no longer the fleet's.
     */
    agent = (self->agents != NULL)
        ? clawt_agent_manager_get(self->agents, agent_id) : NULL;
    config = (agent != NULL) ? clawt_agent_get_config(agent) : NULL;

    if (config == NULL || clawt_agent_config_is_shadow(config))
        return FALSE;

    /*
     * Nor one agent.rename is moving: planning alone queues its skill
     * links into the old workspace (plan_agent_regions()), and the
     * rename's own reload plans it again under the new id.  FALSE with
     * @data not taken, as for an agent that is gone: this path used to
     * release it too, and the fleet pass -- reading FALSE as not taken
     * -- released its reference a second time (VENTURE #759).
     */
    if (self->renaming != NULL &&
        g_hash_table_contains(self->renaming, agent_id))
        return FALSE;

    /*
     * Planned here, from the config; written by the render worker
     * (VENTURE #358).  A refusal by the config is said now, as it always
     * was, and handed back for whoever reports it; a write that fails on
     * the worker is logged there and reaches a waiting reply's `refused`
     * list through the reply gate (daemon-render.c).
     */
    plan = clawt_file_plan_new(agent_id);

    if (!plan_agent_files(self, config, plan, NULL, &error)) {
        g_warning("agent %s: %s", agent_id, error->message);

        if (refused != NULL)
            *refused = g_strdup(error->message);
    }

    plan_agent_regions(self, agent_id, config, plan);

    if (done != NULL)
        clawt_daemon_render_enqueue(self, plan, done, data, destroy);
    else
        clawt_daemon_render_enqueue(self, plan, on_agent_rendered, NULL,
                                    NULL);

    /* orchestration.reactions may have changed for it (0.83.0) */
    clawt_daemon_reactions_refresh_link(self, agent_id);

    return TRUE;
}

/*
 * The fleet planned in one dispatch.  Only for a caller with no loop to
 * hold up -- the daemon's own start, before its loop runs, which reports
 * the refusals itself -- and for tests.  Everything reached from the
 * loop queues a fleet pass instead (clawt_daemon_render_fleet_queue()):
 * planning is string work, but at about a millisecond an agent it held a
 * 500-agent fleet's loop for most of a second per change (VENTURE #370).
 */
void
clawt_daemon_render_all_agents_into(ClawtDaemon *self, GPtrArray *refusals)
{
    GPtrArray *agents = clawt_agent_manager_list(self->agents);
    guint i;

    for (i = 0; i < agents->len; i++) {
        ClawtAgent *agent = g_ptr_array_index(agents, i);
        g_autofree gchar *refused = NULL;

        (void)clawt_daemon_render_plan_agent(self, clawt_agent_get_id(agent),
                                             NULL, NULL, NULL, &refused);

        if (refused != NULL && refusals != NULL) {
            RenderRefusal *refusal = g_new0(RenderRefusal, 1);

            refusal->agent_id = g_strdup(clawt_agent_get_id(agent));
            refusal->message = g_steal_pointer(&refused);
            g_ptr_array_add(refusals, refusal);
        }
    }
}

/*
 * There is deliberately no render_all_agents() convenience taking no
 * refusal array.  Every caller in the tree passes one now, and a wrapper
 * that discards them is exactly how six handlers came to report success
 * about an agent left running on its previous config.
 */
GPtrArray *
clawt_daemon_render_refusals_new(void)
{
    return g_ptr_array_new_with_free_func(render_refusal_free);
}

/*
 * Writes the `refused` array into whatever object the builder is inside.
 *
 * Every handler that re-renders the fleet gets one, always present even
 * when it is empty, so a client can tell "nothing was refused" from "this
 * daemon does not report refusals".  control.reload was the first to do
 * this and for a while the only one -- six other handlers rewrite the
 * same files and told the caller they had succeeded while the agent they
 * were about to affect kept the config.yaml it already had.  agent.set is
 * the one that mattered day to day: rendering is the whole point of the
 * call there, and a refusal left it doing nothing at all.
 */
void
clawt_daemon_add_render_refusals(JsonBuilder *builder, GPtrArray *refusals)
{
    guint i;

    json_builder_set_member_name(builder, "refused");
    json_builder_begin_array(builder);

    for (i = 0; refusals != NULL && i < refusals->len; i++) {
        RenderRefusal *refusal = g_ptr_array_index(refusals, i);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "agent");
        json_builder_add_string_value(builder, refusal->agent_id);
        json_builder_set_member_name(builder, "message");
        json_builder_add_string_value(builder, refusal->message);
        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);
}


/*
 * How large the persona has become, said out loud before anything tries
 * to spawn with it.
 *
 * An agent whose identity files exceed a single execve argument cannot
 * start a *fresh* session on a backend that passes the system prompt as
 * one, and the kernel's own refusal -- "Argument list too long" -- names
 * neither the files, the size, nor the limit.  It is silent right up to
 * the cliff, and the scaffolding encourages the growth: the generated
 * AGENTS.org tells the agent to keep PROJECTS.org current, and
 * PROJECTS.org is an identity file.
 *
 * Said and not refused.  ai-glib spills the prompt to a temporary file
 * for claude-code, so this is not fatal there and refusing would stop an
 * agent that works; the diagnosis for the backends that still build an
 * argument belongs where that argument is built.  What clawtilla can say
 * -- and nothing below it can -- is *which* file accounts for it.
 *
 * Measured by the render worker after the start's files are written
 * (the plan's last op), so the managed region in TOOLS.org is the one
 * this start will actually use; reported here, on the main context.
 */
static void
report_identity(ClawtDaemon *self, const gchar *agent_id,
                ClawtIdentitySize *size)
{
    g_autofree gchar *verdict = NULL;

    if (size == NULL)
        return;

    verdict = clawt_workspace_identity_verdict(size);

    if (verdict != NULL) {
        ClawtEvent *event = clawt_event_new("agent.identity", agent_id);

        g_warning("%s: %s", agent_id, verdict);

        clawt_event_set_detail(event, "verdict", verdict);
        clawt_event_set_detail_int(event, "bytes", (gint64)size->total);
        clawt_event_set_detail_int(event, "limit", (gint64)size->limit);
        clawt_event_set_detail(event, "over",
                               (size->total >= size->limit) ? "true"
                                                            : "false");
        clawt_event_bus_publish(self->bus, event);
        clawt_event_free(event);
    }
}

/*
 * The sockets @probes' start is to bind, as they are wanted now.  Asked
 * once nobody else is binding them, not when the start was asked for.
 */
static void
start_probes_want_sockets(ClawtDaemon      *self,
                          ClawtAgentConfig *config,
                          StartProbes      *probes)
{
    const gchar *agent_id = probes->agent_id;

    /*
     * Its own IPC socket, before the process exists: a confined agent's
     * box binds it -- bwrap refuses a bind whose source is not there --
     * and its tools dial it.  Every agent gets one, confined or not: the
     * rendered config is the same either way, and an unconfined agent's
     * tools then go through the same gate (docs/security.org).  The
     * rendered files only name the path, which is fixed by the config,
     * so the bind waits for the start probes rather than for nothing.
     *
     * Not when it is already listening there, and not when another
     * start's bind for this agent is still on its worker: that one
     * would find this one's listener and call it another daemon.  Only
     * the start that blocks goes on then, and the other serves it; one
     * on the loop waits (start_agent_probe()).
     */
    if (self->ipc_server != NULL &&
        (self->agent_socket_binds == NULL ||
         !g_hash_table_contains(self->agent_socket_binds, agent_id))) {
        g_autofree gchar *socket_path =
            clawt_config_agent_socket_path(self->config, agent_id);

        if (!clawt_ipc_server_has_agent_socket(self->ipc_server, agent_id,
                                               socket_path))
            probes->socket_path = clawt_expand_path(socket_path);

        /*
         * And the read-only one its container is given, or that one gone
         * now that the setting is.  By the same claim as the first.
         */
        if (clawt_agent_config_get_enum(config, "computer.agent_socket") ==
            CLAWT_COMPUTER_SOCKET_READ) {
            g_autofree gchar *dir =
                clawt_config_computer_socket_dir(self->config, agent_id);
            g_autofree gchar *read_path = g_build_filename(dir, "daemon.sock",
                                                           NULL);

            if (!clawt_ipc_server_has_read_socket(self->ipc_server, agent_id,
                                                  read_path))
                probes->read_path = clawt_expand_path(read_path);
        } else {
            clawt_ipc_server_remove_read_socket(self->ipc_server, agent_id);
        }
    }
}

/*
 * Everything an agent needs doing before its computer is started.
 *
 * Split out because starting a computer is the one step in here that
 * waits on something else's socket -- a podman API request per container
 * agent, a libvirt round trip per VM -- and the daemon's main loop must
 * not be inside it.  Held together as one function, an autostarting
 * fleet meant the loop dispatched nothing until every agent was up: no
 * IPC frame answered, and no signal source run, so the daemon could
 * neither be talked to nor asked to stop.
 *
 * The computer that still has to be started comes back in @pending, or
 * %NULL when the agent already had one and there is nothing to wait on.
 */
static gboolean
start_agent_prepare(ClawtDaemon    *self,
                    const gchar    *agent_id,
                    gchar         **config_path_out,
                    ClawtComputer **pending,
                    ClawtFilePlan **plan_out,
                    StartProbes   **probes_out,
                    GError        **error)
{
    ClawtAgent *agent;
    ClawtAgentConfig *config;
    g_autofree gchar *config_path = NULL;
    g_autoptr(GError) local = NULL;
    g_autoptr(ClawtFilePlan) plan = NULL;
    g_autoptr(StartProbes) probes = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(agent_id != NULL, FALSE);

    agent = clawt_agent_manager_get(self->agents, agent_id);

    if (agent == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no agent called '%s'", agent_id);
        return FALSE;
    }

    if (clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_SHADOW) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "%s cannot start: %s", agent_id,
                    clawt_agent_get_status_detail(agent));
        return FALSE;
    }

    /*
     * Not while a stop of it is still waiting for its process: the stop
     * holds the computer it is about to stop, and a start here would make
     * another one beside it (VENTURE #442).  The agent is STOPPED by
     * then, which is why the state alone does not say so.
     */
    if (self->stopping != NULL &&
        g_hash_table_contains(self->stopping, agent_id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "%s is still stopping; start it again once it has "
                    "stopped", agent_id);
        return FALSE;
    }

    /* Nor while a reset is still clearing what it would resume from. */
    if (clawt_daemon_relaunch_refusal(self, agent_id, error))
        return FALSE;

    /* Nor one on its way out, or whose files a rename is moving. */
    if (clawt_daemon_id_refusal(self, agent_id, error))
        return FALSE;

    /* Nor a helper that could do what its parent may not. */
    if (clawt_daemon_ephemeral_refusal(self, agent_id, error))
        return FALSE;

    /* Nor on a machine being rebuilt or taken down. */
    if (!clawt_daemon_machine_check_startable(self, agent_id, error))
        return FALSE;

    config = clawt_agent_get_config(agent);

    /*
     * Integrations are checked before anything is started.  An agent whose
     * Matrix block is missing its homeserver starts perfectly cleanly and
     * then never receives anything, which is a much worse failure than
     * refusing here with the key named.
     */
    if (!clawt_integration_validate(config, error))
        return FALSE;

    probes = g_new0(StartProbes, 1);
    probes->agent_id = g_strdup(agent_id);

    /*
     * Planned, not written: the files go to the render worker, and the
     * spawn waits for them (VENTURE #358) -- see start_agent_rendered().
     * A render the config refuses is still refused here and now.
     */
    plan = clawt_file_plan_new(agent_id);

    if (!plan_agent_files(self, config, plan, &config_path, error))
        return FALSE;

    /* Its failure is the start's error, said by the start (not twice). */
    clawt_file_plan_retarget(plan, CLAWT_FILE_PLAN_REPORT_REFUSE,
                             CLAWT_FILE_PLAN_REPORT_RETURN);

    /*
     * And every region clawtilla owns in the persona, before the process
     * that will read it exists.
     *
     * The agent files above cover the scaffold, the
     * .mcp.json and the integrations paragraph; the tools, the skills
     * and the operator profile were left to the fleet render
     * (clawt_daemon_render_plan_agent()), which runs on a daemon start,
     * a reload and the verbs that change a fleet -- and not on this
     * path.  So `clawtilla agent restart` did not hand an agent a
     * corrected TOOLS.org, which is the one thing everybody reaches for
     * when an agent is working from something stale.  The region's own
     * marker said "rewritten on every start" throughout.
     *
     * Cheap to repeat: each region is compared with what is on disk and
     * written only if it differs, so the common start writes nothing.
     */
    plan_agent_regions(self, agent_id, config, plan);

    /*
     * The computer first: an agent that starts before its computer is
     * ready spends its first turns discovering it cannot reach it.
     *
     * Rebuilt when the configuration it was derived from has moved on,
     * not only when there is none.  A computer is built here once and
     * kept on the ClawtAgent, which outlives every reload -- so an
     * operator who removed an unusable mount, saved, reloaded and
     * watched `agent mount list` report the corrected list still got
     * the old list's refusal at every start, because the refusal came
     * from an object built before the edit.  The remedy was restarting
     * the daemon, which costs every other agent its turn, and nothing
     * said so.
     *
     * Not while the machine is up, though.  Starting a computer
     * provisions it, and provisioning a container removes the one
     * holding its name and creates it again -- so rebuilding under a
     * running machine would turn `agent restart` after any `agent set`
     * into "destroy whatever the agent installed in there".  A machine
     * that is running is one whose mounts were accepted when it was
     * created; the case this exists for is the one that never came up.
     * Changing the devices of a machine that is already running is what
     * computer.rebuild is for, and both mount handlers already say so.
     */
    if (clawt_agent_get_computer(agent) == NULL ||
        (clawt_agent_computer_is_stale(agent) &&
         clawt_computer_get_state(clawt_agent_get_computer(agent)) !=
             CLAWT_COMPUTER_STATE_RUNNING)) {
        g_autoptr(ClawtComputer) computer = NULL;
        g_autoptr(GPtrArray) defaults =
            clawt_config_get_default_mounts(self->config);
        gboolean shared = clawt_daemon_shared_computer_id(self, agent_id) != NULL;

        /* A shared machine comes from the pool, mounts and exchange included. */
        computer = shared
            ? clawt_daemon_shared_computer_get(self, agent, &local)
            : clawt_computer_factory_create(config, defaults, self->pod_bridge, &local);

        /*
         * A computer that cannot be built from the config is a shadow
         * agent: an unknown type or an unusable mount is not going to
         * fix itself, and the fleet should carry on around it.
         */
        if (computer == NULL) {
            clawt_agent_mark_shadow(agent, local->message);
            g_propagate_error(error, g_steal_pointer(&local));
            return FALSE;
        }

        if (!shared)
            apply_mounts(self, agent, computer, probes);

        /*
         * The desktop is an add-on to whatever computer that turned out
         * to be, so it is built alongside rather than inside it.  It is
         * attached even when it turns out to be unreachable: the agent
         * asking about a desktop it was granted should be told why it
         * cannot have it, not told it never had one.
         */
        {
            g_autoptr(ClawtDesktop) desktop =
                clawt_computer_factory_create_desktop(config);

            clawt_agent_set_desktop(agent, desktop);
        }

        /*
         * Attached before it is started, and kept even when starting
         * fails.  Dropping it left `computer status` answering "that
         * agent has no computer" for an agent that plainly has one
         * configured, which reads as a different fault entirely.
         */
        clawt_agent_set_computer(agent, computer);

        /*
         * And what that computer turned out to be goes into the agent's
         * own TOOLS.org, before the child is spawned to read it --
         * described once the start probes have resolved its paths and
         * probed its desktop (start_probes_apply()), so describing does
         * no I/O of its own.
         *
         * Here rather than in the fleet render
         * (clawt_daemon_render_plan_agent()), which also runs for a
         * *stopped* agent -- there the computer is
         * NULL, so that version filled the region on the first start and
         * emptied it on the next restart. Worse than not writing it at
         * all: an agent that had been told about a shared folder stopped
         * being told.
         *
         * From the built computer rather than from the config, because
         * the config does not know what the fleet shared: a default
         * mount reaches every agent without any agent block mentioning
         * it. Without this an agent had a directory it was never told
         * about, findable only by calling a tool it had no reason to
         * call -- which is the "an agent believes its own file" failure
         * this tree has recorded twice.
         */
        if (clawt_computer_get_computer_type(computer) !=
            CLAWT_COMPUTER_NONE) {
            GPtrArray *mounts = clawt_computer_get_mounts(computer);
            g_autoptr(GPtrArray) sources =
                g_ptr_array_new_with_free_func(g_free);
            guint m;

            probes->describe = TRUE;
            if (clawt_agent_get_desktop(agent) != NULL)
                probes->desktop =
                    g_object_ref(clawt_agent_get_desktop(agent));

            /* each realpath()ed by the probes, for the description */
            for (m = 0; mounts != NULL && m < mounts->len; m++) {
                const gchar *source = clawt_mount_get_source(
                    g_ptr_array_index(mounts, m));

                if (source != NULL)
                    g_ptr_array_add(sources, g_strdup(source));
            }
            g_ptr_array_add(sources, NULL);
            probes->mount_sources =
                (GStrv)g_ptr_array_free(g_steal_pointer(&sources), FALSE);
        }

        /*
         * Nothing at all for an agent with no computer.
         *
         * A null computer is still a computer *object*, so this wrote a
         * region saying "You have no computer" wrapped in prose about
         * which side of an `=` is the host -- a distinction with no
         * paths to apply it to, appended to the end of the file because
         * that scaffold path carries no markers. The scaffolded section
         * already says it, in words chosen for it, and says it better.
         */

        *pending = g_object_ref(computer);
    }

    /*
     * An agent that already has a computer hands that one back.
     *
     * This assignment used to live only inside the branch above, which
     * builds a computer for an agent that has none -- so from an agent's
     * first start until the daemon exited, clawt_computer_start() was
     * unreachable for it.  Destroy its container behind the daemon's back
     * and neither `agent start` nor `agent restart` could bring it back:
     * both reported success having asked nothing, because relaunching the
     * child genuinely does succeed.  The libreclaw process runs on the
     * host and does not need the container to exist, so the one thing
     * that was broken was the one thing nobody checked.
     *
     * Starting a computer that is already up is a no-op at every backend
     * -- podman's start on a running container, the host's sandbox check
     * -- and that is the behaviour worth having: `agent start` is what an
     * operator reaches for to recover, and refusing it because the daemon
     * believes the computer is fine would refuse it in exactly the case
     * where the daemon's belief is the thing that is wrong.
     */
    if (*pending == NULL) {
        ClawtComputer *existing = clawt_agent_get_computer(agent);
        g_autoptr(GError) refresh_error = NULL;

        /*
         * And what it can take without a rebuild is retaken from the
         * config: a kept computer would otherwise start with the limits,
         * the start mode and the wake command it was built with, and a
         * changed memory limit would wait for a rebuild that applying it
         * with `podman update` exists to avoid.
         */
        if (existing != NULL &&
            !clawt_computer_factory_refresh(config, existing,
                                            &refresh_error)) {
            clawt_agent_set_error(agent, refresh_error->message);
            g_propagate_error(error, g_steal_pointer(&refresh_error));
            return FALSE;
        }

        if (existing != NULL)
            *pending = g_object_ref(existing);
    }

    /*
     * Its paths resolved by the probes, whichever start built it: a
     * sandbox already resolved costs nothing to ask again.
     */
    if (*pending != NULL && computer_sandbox(*pending) != NULL)
        probes->sandbox = g_object_ref(computer_sandbox(*pending));

    *config_path_out = g_steal_pointer(&config_path);
    *plan_out = g_steal_pointer(&plan);
    *probes_out = g_steal_pointer(&probes);

    return TRUE;
}

/* Serves the socket a start bound for its agent's container, if any. */
static gboolean
serve_read_socket(ClawtDaemon *self, StartProbes *probes, GError **error)
{
    gboolean ok;

    if (probes->read_path == NULL)
        return TRUE;

    if (probes->read_socket == NULL) {
        g_set_error(error, CLAWT_ERROR,
                    probes->read_error != NULL ? probes->read_error->code
                                               : CLAWT_ERROR_FAILED,
                    "agent %s: the socket for its container "
                    "(computer.agent_socket): %s", probes->agent_id,
                    probes->read_error != NULL ? probes->read_error->message
                                               : "it could not be bound");
        return FALSE;
    }

    if (self->ipc_server == NULL)
        return TRUE;

    ok = clawt_ipc_server_adopt_read_socket(self->ipc_server,
                                            probes->agent_id,
                                            probes->read_path,
                                            probes->read_socket, error);
    if (!ok)
        g_prefix_error(error, "agent %s: the socket for its container: ",
                       probes->agent_id);

    /* Served and unlinked by the server from here, or already unlinked. */
    g_clear_object(&probes->read_socket);

    return ok;
}

/*
 * Back on the main context with what the start probes found: the
 * socket served, the computer described into the plan, and the persona
 * measured.  A socket that could not be bound fails the start, as it
 * always did; an exchange that could not be made is warned about, as it
 * always was.
 */
static gboolean
start_probes_apply(ClawtDaemon    *self,
                   StartProbes    *probes,
                   ClawtFilePlan  *plan,
                   GError        **error)
{
    ClawtAgent *agent;
    ClawtAgentConfig *config;
    const gchar *agent_id = probes->agent_id;

    agent = clawt_agent_manager_get(self->agents, agent_id);

    if (agent == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no agent called '%s'", agent_id);
        return FALSE;
    }

    config = clawt_agent_get_config(agent);

    if (probes->socket_path != NULL) {
        if (probes->socket == NULL) {
            g_set_error(error, CLAWT_ERROR,
                        probes->socket_error != NULL
                            ? probes->socket_error->code
                            : CLAWT_ERROR_FAILED,
                        "agent %s: its own daemon socket: %s", agent_id,
                        probes->socket_error != NULL
                            ? probes->socket_error->message
                            : "it could not be bound");
            return FALSE;
        }

        if (self->ipc_server != NULL) {
            if (!clawt_ipc_server_adopt_agent_socket(self->ipc_server,
                                                     agent_id,
                                                     probes->socket_path,
                                                     probes->socket,
                                                     error)) {
                g_prefix_error(error, "agent %s: its own daemon socket: ",
                               agent_id);
                /* the server's failure path unlinked it already */
                g_clear_object(&probes->socket);
                return FALSE;
            }

            /* The server serves it and unlinks it now. */
            g_clear_object(&probes->socket);
        }
    }

    if (!serve_read_socket(self, probes, error))
        return FALSE;

    if (probes->exchange_error != NULL)
        g_warning("agent %s: the exchange is unavailable: %s", agent_id,
                  probes->exchange_error->message);

    if (probes->describe) {
        ClawtComputer *computer = clawt_agent_get_computer(agent);
        g_autofree gchar *described = NULL;

        /* Described from what the probes resolved, with no I/O here. */
        if (computer != NULL)
            clawt_computer_set_described_sources(computer, probes->resolved);
        described = clawt_agent_describe_computer_probed(agent,
                                                         probes->backend);
        if (computer != NULL)
            clawt_computer_set_described_sources(computer, NULL);

        if (described != NULL) {
            g_autofree gchar *prefix =
                g_strdup_printf("agent %s: ", agent_id);

            clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_WARN,
                                        prefix);
            clawt_workspace_plan_computer(config, described, plan);
        }
    }

    /*
     * A confined agent's own copy of its CLI's login, brought up to date
     * before the box that binds it is built (VENTURE #973).  On the render
     * worker with the rest: it copies files and may wait on a disk.  One
     * that cannot be made fails the start; the box is never given the
     * live login instead.
     */
    if (clawt_agent_confine_wanted(config)) {
        g_autoptr(ClawtLoginPlan) login = clawt_login_plan_new(config);

        if (login != NULL) {
            clawt_file_plan_begin_group(plan, CLAWT_FILE_PLAN_REPORT_RETURN,
                                        NULL);
            clawt_file_plan_login(plan, login);
        }
    }

    /*
     * Last, so it measures what this start will load: the persona as the
     * writes above leave it (report_identity()).
     */
    {
        g_autofree gchar *workspace = clawt_agent_config_get_workspace(config);
        g_auto(GStrv) names = clawt_workspace_effective_identity_files(config);

        clawt_file_plan_measure(plan, workspace,
                                (const gchar * const *)names);
    }

    return TRUE;
}

/*
 * A computer that would not start is an ERROR agent, not a failed daemon.
 *
 * Its own function because both the synchronous and the asynchronous
 * start have to do exactly this with the result, and two copies of "what
 * a refusal means" is how one of them ends up reporting a fleet-level
 * failure for a container whose image was not pulled.
 */
/*
 * Credentials resolved before the launch, off the daemon's context
 * (VENTURE #416).  NULL from the synchronous start, which resolves them
 * where it stands.
 */
typedef struct {
    GHashTable *credentials;   /* resolved, or NULL with @error */
    GError     *error;
} LaunchSecrets;

static gboolean start_agent_launch(ClawtDaemon *self, const gchar *agent_id,
                                   const LaunchSecrets *secrets,
                                   const gchar *config_path, GError **error);

static gboolean
start_agent_computer_failed(ClawtDaemon *self, const gchar *agent_id,
                            GError *started_error, GError **error)
{
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);

    /*
     * ERROR, not SHADOW.  A podman that is not running, an image that is
     * not pulled, a name still held by yesterday's container -- these are
     * all transient, and SHADOW refuses every later start with the
     * message frozen from the first one, so a fixed problem still looked
     * broken until the daemon was restarted.
     */
    if (agent != NULL)
        clawt_agent_set_error(agent, started_error->message);

    /*
     * Every start path ends here or in start_agent_launch(), so this is
     * where a routine run waiting on this agent learns its computer did
     * not start -- whoever began the start.
     */
    clawt_daemon_routine_starts_settle(self, agent_id, started_error->message);

    /*
     * And the work waiting for it, as incidents for whoever leads its
     * team: the computer refusing is the moment a run became
     * unstartable, and the only one that knows why.
     */
    if (self->incidents != NULL)
        clawt_incident_desk_note_unstartable(self->incidents, agent_id,
                                             started_error->message);

    g_propagate_error(error, started_error);

    return FALSE;
}

/*
 * A launch that failed after the computer came up is unstartable too.
 * Both start paths come through here, so neither can forget.
 */
static gboolean
start_agent_launch_reporting(ClawtDaemon *self, const gchar *agent_id,
                             const LaunchSecrets *secrets,
                             const gchar *config_path, GError **error)
{
    g_autoptr(GError) local = NULL;

    if (start_agent_launch(self, agent_id, secrets, config_path, &local))
        return TRUE;

    if (self->incidents != NULL)
        clawt_incident_desk_note_unstartable(self->incidents, agent_id,
                                             local->message);

    g_propagate_error(error, g_steal_pointer(&local));

    return FALSE;
}

static gboolean
process_runtime_configure(ClawtDaemon *self, ClawtAgent *agent,
                          ClawtProcessRuntime *runtime,
                          const LaunchSecrets *secrets, GError **error)
{
    ClawtAgentConfig *config = clawt_agent_get_config(agent);
    g_autofree gchar *configured = NULL;
    g_autoptr(GHashTable) env = NULL;

    clawt_agent_runtime_bind_config(CLAWT_AGENT_RUNTIME(runtime), config);

    if (self->libreclaw_binary == NULL)
        configured = clawt_config_get_path_value(self->config,
                                                 "defaults.libreclaw_binary");
    clawt_process_runtime_set_binary(runtime, self->libreclaw_binary != NULL
                                                  ? self->libreclaw_binary
                                                  : configured);
    clawt_process_runtime_set_wants_matrix_glib(
        runtime, clawt_config_agent_wants_matrix_glib(self->config, config));

    env = clawt_agent_config_get_env(config);

    if (env == NULL)
        env = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    g_hash_table_insert(env, g_strdup("CLAWTILLA_AGENT_ID"),
                        g_strdup(clawt_agent_config_get_id(config)));

    {
        const gchar *variable = clawt_cli_path_variable(
            clawt_agent_config_get_string(config, "model.provider"));
        const gchar *cli = clawt_agent_config_get_string(config,
                                                         "runtime.cli_path");

        if (variable != NULL && cli != NULL && *cli != '\0' &&
            !g_hash_table_contains(env, variable))
            g_hash_table_insert(env, g_strdup(variable), g_strdup(cli));
    }

    {
        g_autofree gchar *secrets_dir =
            clawt_config_get_path_value(self->config, "secrets.dir");
        g_autoptr(GHashTable) credentials = NULL;
        g_autoptr(GError) secret_error = NULL;
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        if (secrets != NULL) {
            credentials = secrets->credentials != NULL
                ? g_hash_table_ref(secrets->credentials) : NULL;
            if (secrets->error != NULL)
                secret_error = g_error_copy(secrets->error);
        } else {
            credentials = clawt_agent_config_resolve_credentials(
                config, secrets_dir,
                (guint)clawt_config_get_int(self->config,
                                            "secrets.command_timeout_seconds"),
                &secret_error);
        }

        if (credentials == NULL) {
            clawt_agent_mark_shadow(agent, secret_error->message);
            g_propagate_error(error, g_steal_pointer(&secret_error));
            return FALSE;
        }

        g_hash_table_iter_init(&iter, credentials);

        while (g_hash_table_iter_next(&iter, &key, &value))
            g_hash_table_insert(env, g_strdup(key), g_strdup(value));
    }

    clawt_process_runtime_set_environment(runtime, env);

    return TRUE;
}

/*
 * And everything after the computer is up.
 *
 * Takes the id rather than the agent: between preparing an agent and
 * launching it the main loop has run, which is the whole point, and a
 * client is free to have removed it in the meantime.
 */
/*
 * Everything a launch does before the process itself, on the main
 * context: the runtime built or reconfigured from the configuration as
 * it stands.  Returns the agent, or NULL with @error set; *@busy is set
 * instead when a start of this agent is already on its way, which
 * leaves its runtime alone -- the in-flight start works from a copy,
 * and reconfiguring under it would describe a child it is not making.
 */
static ClawtAgent *
start_agent_launch_prepare(ClawtDaemon *self, const gchar *agent_id,
                           const LaunchSecrets *secrets,
                           const gchar *config_path, gboolean *busy,
                           GError **error)
{
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);
    ClawtAgentConfig *config;

    *busy = FALSE;

    if (agent == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no agent called '%s'", agent_id);
        return NULL;
    }

    if (clawt_agent_get_runtime(agent) != NULL &&
        clawt_agent_runtime_is_starting(clawt_agent_get_runtime(agent))) {
        *busy = TRUE;
        return agent;
    }

    config = clawt_agent_get_config(agent);

    /*
     * The computer is up -- this is only reached after it started, or
     * for an agent with none to start -- so a routine run waiting on it
     * counts as one whose computer started, whatever the launch below
     * then makes of it.  The other half is start_agent_computer_failed().
     */
    clawt_daemon_routine_starts_settle(self, agent_id, NULL);

    {
        ClawtAgentRuntime *runtime = clawt_agent_get_runtime(agent);
        g_autoptr(ClawtAgentRuntime) built = NULL;

        if (runtime == NULL) {
            if ((ClawtRuntimeType)clawt_agent_config_get_enum(
                    config, "runtime.type") == CLAWT_RUNTIME_EMBEDDED)
                built = CLAWT_AGENT_RUNTIME(clawt_embedded_runtime_new(
                    config, config_path, self->main_context));
            else
                built = CLAWT_AGENT_RUNTIME(
                    clawt_process_runtime_new(config, config_path));
            runtime = built;
        } else if (CLAWT_IS_EMBEDDED_RUNTIME(runtime)) {
            clawt_agent_runtime_bind_config(runtime, config);
            clawt_embedded_runtime_set_config_path(
                CLAWT_EMBEDDED_RUNTIME(runtime), config_path);
        } else {
            clawt_process_runtime_set_config_path(
                CLAWT_PROCESS_RUNTIME(runtime), config_path);
        }

        if (CLAWT_IS_PROCESS_RUNTIME(runtime) &&
            !process_runtime_configure(self, agent,
                                       CLAWT_PROCESS_RUNTIME(runtime),
                                       secrets, error))
            return NULL;

        if (built != NULL)
            clawt_agent_set_runtime(agent, built);
    }

    /*
     * A display computer's screen variables, retaken at every launch
     * (0.51.0): the X display number is chosen when the server starts,
     * so the value from a previous start would name a screen that is
     * gone -- or somebody else's.
     */
    {
        ClawtAgentRuntime *runtime = clawt_agent_get_runtime(agent);
        ClawtComputer *computer = clawt_agent_get_computer(agent);

        if (CLAWT_IS_PROCESS_RUNTIME(runtime)) {
            g_autoptr(GHashTable) screen = NULL;
            g_auto(GStrv) sockets = NULL;

            if (computer != NULL && CLAWT_IS_DISPLAY_COMPUTER(computer)) {
                ClawtDisplayServer *server =
                    clawt_display_computer_get_server(
                        CLAWT_DISPLAY_COMPUTER(computer));

                screen = clawt_display_server_dup_environment(server);
                sockets = clawt_display_server_dup_bind_paths(server);
            }
            clawt_process_runtime_set_display_environment(
                CLAWT_PROCESS_RUNTIME(runtime), screen);
            /* the screen's sockets alone, never their directories */
            clawt_process_runtime_set_display_binds(
                CLAWT_PROCESS_RUNTIME(runtime),
                (const gchar * const *)sockets);
        }
    }

    /*
     * The restart policy is retaken on every start, outside the block
     * that builds the runtime.
     *
     * Nothing ever sets a runtime back to NULL, so inside that block
     * this ran exactly once in an agent's life -- at its first start --
     * and a reload reconciles agents rather than rebuilding them, so
     * the object holding the stale answer is precisely the one that
     * survives.  `restart: always` was accepted, written, reloaded and
     * reported applied while the runtime went on refusing to restart a
     * clean exit, because it still held the on-failure default.  Every
     * surface agreed the change had landed.
     *
     * Reading it here is also the documented contract: a configuration
     * change applies at the agent's next start.  The backoff and the
     * ceiling come with it -- one of the three reaching the runtime and
     * the other two not would be worse than none of them doing.
     */
    {
        ClawtAgentRuntime *runtime = clawt_agent_get_runtime(agent);

        clawt_agent_runtime_set_restart_policy(
            runtime,
            (ClawtRestartPolicy)clawt_agent_config_get_enum(
                config, "runtime.restart"),
            (guint)clawt_agent_config_get_int(config,
                                              "runtime.backoff_seconds"),
            (guint)clawt_agent_config_get_int(config,
                                              "runtime.max_restarts"));

        /*
         * And the hold, if one is on.
         *
         * A runtime is built at an agent's first start and a fleet hold
         * outlives that, so an agent started while the fleet is held
         * would otherwise come up with its gate open -- making `agent
         * start` a way to take work out of a hold, silently.  Set here
         * rather than only in hold_reapply(), because at daemon start
         * there is no runtime yet to set it on.
         */
        if (self->hold != NULL)
            clawt_agent_runtime_set_held(
                runtime, self->stop_draining ||
                         clawt_hold_covers(self->hold, agent_id));
    }

    /*
     * And the agent's own confinement, retaken on every start for the
     * same reason as the restart policy: the runtime outlives the
     * configuration it was built from, and a sandbox decided at the
     * first start would go on holding (or not holding) the agent after
     * runtime.confine had been changed.
     */
    /*
     * Checked again here as well as at load: bubblewrap can be removed
     * under a running daemon, and an agent that would now start
     * unconfined is a shadow with the reason, exactly as it would have
     * been had the daemon started this way.  Before the runtime's class
     * is looked at, so an embedded runtime is refused rather than
     * skipped.
     */
    if (clawt_agent_confine_wanted(config)) {
        g_autoptr(GError) why = NULL;

        if (!clawt_agent_confine_check(config, &why) ||
            !CLAWT_IS_PROCESS_RUNTIME(clawt_agent_get_runtime(agent))) {
            if (why == NULL)
                g_set_error_literal(&why, CLAWT_ERROR,
                                    CLAWT_ERROR_CONFINEMENT,
                                    "runtime.confine: bwrap applies only "
                                    "to a process runtime");

            clawt_agent_mark_shadow(agent, why->message);
            g_propagate_error(error, g_steal_pointer(&why));
            return NULL;
        }
    }

    if (CLAWT_IS_PROCESS_RUNTIME(clawt_agent_get_runtime(agent))) {
        ClawtProcessRuntime *process =
            CLAWT_PROCESS_RUNTIME(clawt_agent_get_runtime(agent));
        g_autoptr(ClawtSandbox) sandbox = NULL;

        if (clawt_agent_confine_wanted(config)) {
            g_autoptr(GError) why = NULL;
            g_autofree gchar *state_dir =
                clawt_config_agent_state_dir(self->config, agent_id);
            g_autofree gchar *agent_socket =
                clawt_config_agent_socket_path(self->config, agent_id);
            ClawtComputer *computer = clawt_agent_get_computer(agent);
            const gchar *sockets[3];

            /*
             * Its link, and its own IPC socket -- never the operator's
             * daemon.socket.  A unix client on that one is the operator,
             * and anything in the box that can exec could send any verb
             * there: answer its own policy ask, rewrite its own rules
             * and confinement, unblock anybody's task (VENTURE #72).  The
             * agent socket serves only the agent verbs, as this agent.
             */
            sockets[0] = self->link_socket;
            sockets[1] = agent_socket;
            sockets[2] = NULL;

            /*
             * Its connectors' directories first, so the box binds them
             * even before anything is stored there.
             */
            if (!clawt_agent_confine_prepare_connector_secrets(config,
                                                               &why)) {
                clawt_agent_set_error(agent, why->message);
                g_propagate_error(error, g_steal_pointer(&why));
                return NULL;
            }

            sandbox = clawt_agent_confine_build(
                config, state_dir,
                computer != NULL ? clawt_computer_get_mounts(computer)
                                 : NULL,
                sockets, NULL, &why);

            if (sandbox == NULL) {
                clawt_agent_set_error(agent, why->message);
                g_propagate_error(error, g_steal_pointer(&why));
                return NULL;
            }
        }

        clawt_process_runtime_set_sandbox(process, sandbox);

        /* From here on a token its CLI refreshes reaches the live login. */
        if (sandbox != NULL) {
            g_autoptr(ClawtLoginPlan) login = clawt_login_plan_new(config);

            if (login != NULL) {
                if (self->login_sync == NULL)
                    self->login_sync = clawt_login_sync_new();
                clawt_login_sync_watch(self->login_sync, login);
            }
        }

        /*
         * And its network, retaken with the sandbox for the same reason.
         * A gated agent whose gate cannot be bound is refused, never
         * started with the open network instead.
         */
        {
            g_autoptr(GError) why = NULL;

            if (!clawt_daemon_egress_prepare_agent(self, config, process,
                                                   &why)) {
                clawt_agent_set_error(agent, why->message);
                g_propagate_error(error, g_steal_pointer(&why));
                return NULL;
            }
        }
    }

	prime_agent_usage(self, agent_id);

    return agent;
}

static gboolean
start_agent_launch(ClawtDaemon *self, const gchar *agent_id,
                   const LaunchSecrets *secrets,
                   const gchar *config_path, GError **error)
{
    ClawtAgent *agent;
    gboolean busy = FALSE;
    gboolean started;

    agent = start_agent_launch_prepare(self, agent_id, secrets, config_path,
                                       &busy, error);
    if (agent == NULL)
        return FALSE;

    /*
     * A start already on its way answers for this one, as
     * clawt_agent_start() answers for an agent that is STARTING.
     */
    if (busy)
        return TRUE;

    /*
     * The daemon's context, pushed, as the asynchronous launch does: the
     * child's exit arrives on the one that is thread-default here, and a
     * stop that answers later waits for it on the loop the daemon runs.
     */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    started = clawt_agent_start(agent, error);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    if (!started)
        return FALSE;

    clawt_event_bus_emit(self->bus, "agent.started", agent_id);

    return TRUE;
}

/* A launch that answers later (VENTURE #599). */
typedef void (*LaunchDone)(ClawtDaemon  *self,
                           const gchar  *agent_id,
                           GError       *error,
                           gpointer      data);

typedef struct {
    ClawtDaemon *daemon;
    gchar       *agent_id;
    LaunchDone   done;
    gpointer     data;
} LaunchJob;

static void
on_agent_launched(GObject *source, GAsyncResult *result, gpointer user_data)
{
    LaunchJob *job = user_data;
    GError *error = NULL;

    if (clawt_agent_start_finish(CLAWT_AGENT(source), result, &error))
        clawt_event_bus_emit(job->daemon->bus, "agent.started",
                             job->agent_id);
    else if (job->daemon->incidents != NULL)
        clawt_incident_desk_note_unstartable(job->daemon->incidents,
                                             job->agent_id, error->message);

    job->done(job->daemon, job->agent_id, error, job->data);

    g_object_unref(job->daemon);
    g_free(job->agent_id);
    g_free(job);
}

/*
 * start_agent_launch_reporting(), without holding the loop while the
 * process is resolved and forked: the agent's runtime does that on other
 * threads and answers here.  @done gets the error, if any (transfer
 * full), on the main context -- before this returns when the refusal is
 * made here.
 */
static void
start_agent_launch_reporting_async(ClawtDaemon *self, const gchar *agent_id,
                                   const LaunchSecrets *secrets,
                                   const gchar *config_path,
                                   LaunchDone done, gpointer data)
{
    LaunchJob *job;
    ClawtAgent *agent;
    GError *error = NULL;
    gboolean busy = FALSE;

    agent = start_agent_launch_prepare(self, agent_id, secrets, config_path,
                                       &busy, &error);

    if (agent == NULL) {
        if (self->incidents != NULL)
            clawt_incident_desk_note_unstartable(self->incidents, agent_id,
                                                 error->message);
        done(self, agent_id, error, data);
        return;
    }

    /*
     * Already on its way: that start reports itself.  This one has
     * nothing to add, which is what a second start of a starting agent
     * has always answered.
     */
    if (busy) {
        done(self, agent_id, NULL, data);
        return;
    }

    job = g_new0(LaunchJob, 1);
    job->daemon = g_object_ref(self);
    job->agent_id = g_strdup(agent_id);
    job->done = done;
    job->data = data;

    /*
     * The daemon's context, pushed: a task made here is completed on the
     * thread-default context, and dispatching a source pushes nothing.
     */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    clawt_agent_start_async(agent, NULL, on_agent_launched, job);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);
}

/*
 * What a start's render did, for the start to act on: the persona's size
 * reported, and the first refusal kept as the start's own error -- the
 * agent files are what the process is started from, so a start whose
 * config.yaml or credentials could not be written does not happen.
 */
typedef struct {
    GError *error;
} StartRendered;

static void
start_agent_rendered_note(ClawtDaemon                *self,
                          const gchar                *agent_id,
                          const ClawtFilePlanOutcome *outcome,
                          gpointer                    data)
{
    StartRendered *rendered = data;
    guint i;

    /*
     * Skipped is not rendered (VENTURE #906): a render skipped because
     * the agent is being renamed or removed runs its @done with nothing
     * written and no failure, and a start chained on it launched the
     * process against files that were never written -- the old
     * workspace, or none.  Both start paths read the outcome here.
     */
    if (outcome->skipped) {
        if (rendered->error == NULL)
            rendered->error = g_error_new(
                CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                "%s's files were not written: it is being renamed or "
                "removed", agent_id);
        return;
    }

    report_identity(self, agent_id, outcome->identity);
    record_rendered_persona(self, agent_id);

    for (i = 0; outcome->failures != NULL && i < outcome->failures->len;
         i++) {
        ClawtFilePlanFailure *failure =
            g_ptr_array_index(outcome->failures, i);

        if (failure->report == CLAWT_FILE_PLAN_REPORT_RETURN &&
            rendered->error == NULL)
            rendered->error = g_error_copy(failure->error);
    }
}

gboolean
clawt_daemon_start_agent(ClawtDaemon *self, const gchar *agent_id,
                         GError **error)
{
    g_autofree gchar *config_path = NULL;
    g_autoptr(ClawtComputer) pending = NULL;
    g_autoptr(ClawtFilePlan) plan = NULL;
    g_autoptr(StartProbes) probes = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    /*
     * An error rather than g_return_val_if_fail(), which is what this
     * was.
     *
     * The id here does not come from code: it comes from an IPC payload,
     * from an agent's config, or from a pod file somebody wrote. A
     * critical is the right answer to a programmer's mistake and the
     * wrong one to a missing argument -- it printed a stack trace into
     * the daemon's log and returned FALSE with @error untouched, so
     * every caller had a failure with nothing in it to report. The pod
     * action path was where that showed: `clawtilla->start_agent()` with
     * no agent warned "it did not work" above a GLib critical about an
     * assertion nobody had written.
     */
    if (agent_id == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "starting an agent needs its id");
        return FALSE;
    }

    if (!start_agent_prepare(self, agent_id, &config_path, &pending, &plan,
                             &probes, error))
        return FALSE;

    /*
     * The probes on the calling thread too, for the same reason as the
     * files below: this start waits for the agent, and every one of its
     * callers is waiting on that answer.  The fleet's starts, and every
     * IPC verb's, go through the asynchronous form, which runs them on a
     * worker (daemon_start_agent_async()).
     */
    start_probes_want_sockets(
        self, clawt_agent_get_config(clawt_agent_manager_get(self->agents,
                                                             agent_id)),
        probes);
    start_probes_run(probes);

    if (!start_probes_apply(self, probes, plan, error))
        return FALSE;

    /*
     * The files, on the calling thread: this start blocks anyway (below),
     * and its caller expects the agent running when it returns, so its
     * render is applied here -- serialised with the worker and with any
     * of this agent's renders still queued (VENTURE #358).  Main-loop
     * I/O, as the computer start below is; the fleet's starts go through
     * the asynchronous form, which waits for the worker instead.
     */
    {
        StartRendered rendered = { 0 };

        clawt_daemon_render_run_now(self, g_steal_pointer(&plan),
                                    start_agent_rendered_note, &rendered,
                                    NULL);

        if (rendered.error != NULL) {
            g_propagate_error(error, rendered.error);
            return FALSE;
        }
    }

    /*
     * Still blocking, deliberately.  Every caller of this one has
     * somebody waiting on the answer -- an `agent start` frame, a test,
     * a restart -- and for a single agent the wait is bounded by
     * podomation's socket timeout.  It is the *fleet* coming up that
     * must not hold the loop, and that goes through the async form
     * below.
     */
    /*
     * A computer that starts on first use is left down: the first command
     * that needs it brings it up, through clawt_computer_exec().
     */
    if (pending != NULL && !clawt_computer_get_start_on_first_use(pending)) {
        g_autoptr(GError) local = NULL;

        if (!clawt_computer_start(pending, &local))
            return start_agent_computer_failed(self, agent_id,
                                               g_steal_pointer(&local),
                                               error);
    }

    return start_agent_launch_reporting(self, agent_id, NULL, config_path,
                                        error);
}

/* What a stop wants of a machine a start is still bringing up. */
typedef enum {
    START_MACHINE_KEEP,       /* the stop left the machine alone */
    START_MACHINE_STOP,
    START_MACHINE_TEARDOWN    /* the agent is going, and its machine */
} StartMachine;

typedef struct {
    gchar         *agent_id;
    gchar         *config_path;
    ClawtComputer *computer;   /* NULL when there is nothing to wait on */
    gboolean       prepared;
    gboolean       rendered;   /* its render landed and was acted on */
    gboolean       refused;    /* lost to a removal; not a start failure */

    /*
     * The computers: entry @computer is, or NULL for the agent's own.
     * Taken as the start begins, not asked when it ends: an agent removed
     * meanwhile has no entry to say it by, and the machine others were
     * running on was then stopped as if it had been its own (#1020).
     */
    gchar         *shared;

    /*
     * Whoever asked to be told (clawt_daemon_start_agent_then()), with
     * why it did not start.  Without one, a failure is warned about.
     */
    ClawtDaemonAgentStarted  then;
    gpointer                 then_data;
    GDestroyNotify           then_destroy;
    GError                  *error;

    /*
     * The agent's credentials: references taken on the main thread,
     * resolved on the worker beside the computer's start (a `command`
     * backend runs a program), used by the launch (VENTURE #416).
     */
    GHashTable              *credential_refs;
    gchar                   *secrets_dir;
    guint                    secret_timeout;
    GHashTable              *credentials;
    GError                  *credential_error;

    /*
     * Held between the start probes and the render: the plan finished
     * with what the probes found, and the probes themselves, owned here
     * so a start abandoned in between frees them.
     */
    ClawtFilePlan           *plan;
    StartProbes             *probes;

    /*
     * A stop that came while this start was still on its way (VENTURE
     * #1001), and what it wants done with a machine the start brings up
     * all the same.  Main context only.
     */
    gboolean                 stopped;
    StartMachine             machine;
} StartAgentJob;

static void end_of_start_machine(ClawtDaemon *self, StartAgentJob *job);

/*
 * Every start of @agent_id still on its way is told to come to nothing.
 *
 * The agent's state says STOPPED until its process is launched, through
 * the probes, the render, the computer and a slow credential command, so
 * a stop looked at the state, found nothing to do and answered -- and
 * the agent came up seconds later.  Answers how many there were.
 */
static guint
starts_stop(ClawtDaemon *self, const gchar *agent_id, StartMachine machine)
{
    guint stopped = 0;
    guint i;

    for (i = 0; self->start_jobs != NULL && i < self->start_jobs->len; i++) {
        StartAgentJob *job = g_ptr_array_index(self->start_jobs, i);

        if (g_strcmp0(job->agent_id, agent_id) != 0)
            continue;

        if (!job->stopped)
            stopped++;
        job->stopped = TRUE;
        if (machine > job->machine)
            job->machine = machine;
    }

    return stopped;
}

gboolean
clawt_daemon_start_pending(ClawtDaemon *self, const gchar *agent_id)
{
    guint i;

    for (i = 0; self->start_jobs != NULL && i < self->start_jobs->len; i++) {
        StartAgentJob *job = g_ptr_array_index(self->start_jobs, i);

        if (!job->stopped && g_strcmp0(job->agent_id, agent_id) == 0)
            return TRUE;
    }

    return FALSE;
}

static void
start_agent_job_free(gpointer data)
{
    StartAgentJob *job = data;

    if (job->then_destroy != NULL)
        job->then_destroy(job->then_data);
    g_clear_error(&job->error);
    g_free(job->agent_id);
    g_free(job->config_path);
    g_free(job->shared);
    g_clear_object(&job->computer);
    g_clear_pointer(&job->credential_refs, g_hash_table_unref);
    g_free(job->secrets_dir);
    g_clear_pointer(&job->credentials, g_hash_table_unref);
    g_clear_error(&job->credential_error);
    g_clear_pointer(&job->plan, clawt_file_plan_free);
    g_clear_pointer(&job->probes, start_probes_free);
    g_free(job);
}

/*
 * The one step that waits on somebody else's socket, on somebody else's
 * thread.
 *
 * Only the computer is touched here.  Everything that reads or writes
 * daemon state -- the agent manager, the config, the workspace files --
 * stays on the main thread, in prepare before this and in launch after
 * it, so this adds a thread without adding shared state to reason about.
 */
static void
start_agent_worker(GTask *task, gpointer source, gpointer data,
                   GCancellable *cancellable)
{
    StartAgentJob *job = data;
    GError *local = NULL;

    (void)source;
    (void)cancellable;

    if (job->computer != NULL && !clawt_computer_start(job->computer, &local)) {
        g_task_return_error(task, local);
        return;
    }

    if (job->credential_refs != NULL)
        job->credentials = clawt_secret_refs_resolve_credentials(
            job->credential_refs, job->secrets_dir, job->secret_timeout,
            &job->credential_error);

    g_task_return_boolean(task, TRUE);
}

/*
 * A start that did not happen: kept for whoever asked to be told, or
 * warned about when nobody did -- the fleet's autostart, the routine
 * guard -- as it always was.  Takes @error.
 */
static void
start_agent_job_failed(StartAgentJob *job, GError *error)
{
    /*
     * A caller that asked to be told gets the error.  A start that
     * lost to a removal is a refusal, already logged at info where it
     * was decided (VENTURE #465).  Anything else, with nobody waiting,
     * is still a warning.
     */
    if (job->then == NULL && !job->refused)
        g_warning("agent %s did not start: %s", job->agent_id,
                  error->message);

    if (job->error == NULL)
        job->error = error;
    else
        g_error_free(error);
}

/*
 * Whether somebody stopped the agent since this start began, asked each
 * time the start comes back to the main context.  The start is then a
 * refusal to whoever asked for it, logged at info: a decision, not a
 * fault.
 */
static gboolean
start_agent_job_stopped(ClawtDaemon *self, StartAgentJob *job)
{
    if (!job->stopped)
        return FALSE;

    if (!job->refused) {
        job->refused = TRUE;
        g_info("agent %s: start refused: it was stopped before it was up",
               job->agent_id);
        start_agent_job_failed(job, g_error_new(
            CLAWT_ERROR, CLAWT_ERROR_CANCELLED,
            "%s was stopped before it had started", job->agent_id));
        clawt_daemon_routine_wake_done(self, job->agent_id);
    }

    return TRUE;
}

/*
 * The start is over, whichever way: whoever asked is told, and the fleet
 * moves on to its next agent.
 */
static void
start_agent_job_finish(ClawtDaemon *self, StartAgentJob *job,
                       GSourceFunc done)
{
    if (self->start_jobs != NULL)
        g_ptr_array_remove(self->start_jobs, job);

    if (job->then != NULL)
        job->then(self, job->agent_id, job->error, job->then_data);

    if (done != NULL)
        done(self);
}

/* What the asynchronous launch needs to finish the job it belongs to. */
typedef struct {
    GTask       *task;   /* the start's, holding the job */
    GSourceFunc  done;
} LaunchTail;

/* The process is launched, or is not: the end of an asynchronous start. */
static void
on_start_agent_launched(ClawtDaemon *self, const gchar *agent_id,
                        GError *error, gpointer data)
{
    LaunchTail *tail = data;
    StartAgentJob *job = g_task_get_task_data(tail->task);

    (void)agent_id;

    if (error != NULL)
        start_agent_job_failed(job, error);

    start_agent_job_finish(self, job, tail->done);

    g_object_unref(tail->task);
    g_free(tail);
}

/*
 * Back on the main thread, whichever way the computer went.
 */
static void
on_agent_computer_started(GObject *source, GAsyncResult *result,
                          gpointer user_data)
{
    ClawtDaemon *self = CLAWT_DAEMON(source);
    StartAgentJob *job = g_task_get_task_data(G_TASK(result));
    GSourceFunc done = (GSourceFunc)user_data;
    g_autoptr(GError) local = NULL;
    gboolean up = g_task_propagate_boolean(G_TASK(result), &local);

    if (start_agent_job_stopped(self, job)) {
        /*
         * A shared machine is looked at however far this start came: the
         * agent that was stopped meanwhile left it up for this one.
         */
        if (job->computer == NULL && job->shared != NULL) {
            ClawtAgent *agent = clawt_agent_manager_get(self->agents,
                                                        job->agent_id);
            ClawtComputer *machine = agent != NULL
                ? clawt_agent_get_computer(agent) : NULL;

            /* Removed meanwhile: the pool has the machine still. */
            if (agent == NULL && self->shared_computers != NULL)
                machine = g_hash_table_lookup(self->shared_computers,
                                              job->shared);
            if (machine != NULL)
                job->computer = g_object_ref(machine);
        }
        if (job->computer != NULL &&
            ((up && job->prepared) || job->shared != NULL))
            end_of_start_machine(self, job);
        start_agent_job_finish(self, job, done);
        return;
    }

    if (!up) {
        /*
         * Reported here and not raised: the caller is the fleet coming
         * up, and one agent whose image is not pulled must not stop the
         * rest.  Preparation failures have already said their piece.
         */
        if (job->prepared) {
            GError *reported = NULL;

            start_agent_computer_failed(self, job->agent_id,
                                        g_steal_pointer(&local), &reported);
            start_agent_job_failed(job, reported);
        }
    } else if (job->prepared) {
        LaunchSecrets secrets = { job->credentials, job->credential_error };
        LaunchTail *tail = g_new0(LaunchTail, 1);

        /*
         * The launch answers later (VENTURE #599): the process is
         * resolved and forked off this loop, and the job -- held by
         * the task -- is finished when it has been.
         */
        tail->task = g_object_ref(G_TASK(result));
        tail->done = done;
        start_agent_launch_reporting_async(self, job->agent_id,
                                           job->credential_refs != NULL
                                               ? &secrets : NULL,
                                           job->config_path,
                                           on_start_agent_launched, tail);
        return;
    }

    start_agent_job_finish(self, job, done);
}

/*
 * The render queue let go of the start.  Normally after
 * start_agent_on_rendered(); at shutdown without it, and then the task is
 * finished here as not started, so it does not end unreturned.
 */
static void
start_agent_render_release(gpointer data)
{
    GTask *task = data;
    StartAgentJob *job = g_task_get_task_data(task);

    if (!job->rendered) {
        if (job->error == NULL) {
            ClawtDaemon *daemon = CLAWT_DAEMON(
                g_task_get_source_object(task));

            /*
             * Dropped because a purge owns the files, not because the
             * daemon is stopping.  The caller gets the refusal
             * (VENTURE #465).
             */
            if (daemon != NULL &&
                clawt_daemon_render_is_purging(daemon, job->agent_id))
                job->error = g_error_new_literal(
                    CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "the agent is being removed");
            else
                job->error = g_error_new_literal(
                    CLAWT_ERROR, CLAWT_ERROR_FAILED,
                    "the daemon stopped before the agent's files were "
                    "written");
        }
        g_info("agent %s: start refused: %s", job->agent_id,
               job->error->message);
        g_task_return_boolean(task, TRUE);
    }
    g_object_unref(task);
}

/*
 * The start's files have landed (or failed to): on to its computer, or
 * straight to the launch, as before the render moved to the worker.
 */
static void
start_agent_on_rendered(ClawtDaemon                *self,
                        const gchar                *agent_id,
                        const ClawtFilePlanOutcome *outcome,
                        gpointer                    data)
{
    GTask *task = data;
    StartAgentJob *job = g_task_get_task_data(task);
    StartRendered rendered = { 0 };

    job->rendered = TRUE;

    /*
     * A purge owns this agent's files (VENTURE #465).  The plan was
     * not applied.  Launching would start a process into directories
     * that are being removed.
     */
    if (clawt_daemon_render_is_purging(self, agent_id)) {
        g_info("agent %s: start refused: the agent is being removed",
               agent_id);
        job->refused = TRUE;
        start_agent_job_failed(job, g_error_new_literal(
            CLAWT_ERROR, CLAWT_ERROR_FAILED,
            "the agent is being removed"));
        clawt_daemon_routine_wake_done(self, job->agent_id);
        g_task_return_boolean(task, TRUE);
        return;
    }

    /* Its files are written; nothing is started from them. */
    if (start_agent_job_stopped(self, job)) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    start_agent_rendered_note(self, agent_id, outcome, &rendered);

    if (rendered.error != NULL) {
        start_agent_job_failed(job, g_steal_pointer(&rendered.error));
        clawt_daemon_routine_wake_done(self, job->agent_id);
        g_task_return_boolean(task, TRUE);
        return;
    }

    job->prepared = TRUE;

    /*
     * The credentials a process runtime is given, resolved on the worker
     * with the computer's start rather than at the launch on this loop.
     */
    {
        ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);
        ClawtAgentConfig *config = agent != NULL
            ? clawt_agent_get_config(agent) : NULL;

        if (config != NULL &&
            (ClawtRuntimeType)clawt_agent_config_get_enum(
                config, "runtime.type") != CLAWT_RUNTIME_EMBEDDED) {
            g_autoptr(GHashTable) refs =
                clawt_agent_config_get_credentials(config);

            if (g_hash_table_size(refs) > 0) {
                job->credential_refs = g_steal_pointer(&refs);
                job->secrets_dir = clawt_config_get_path_value(
                    self->config, "secrets.dir");
                job->secret_timeout = (guint)clawt_config_get_int(
                    self->config, "secrets.command_timeout_seconds");
            }
        }
    }

    /*
     * Nothing to wait on, so nothing to put on a thread.  The completion
     * is still deferred -- g_task_return_boolean() finishes in an idle --
     * because the caller drives one agent per turn and a synchronous
     * answer would run the whole fleet inside one callback, which is the
     * outage this exists to end.
     */
    if (job->computer == NULL && job->credential_refs == NULL) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    g_task_run_in_thread(task, start_agent_worker);
}

/* The start probes, on a worker: everything they touch is their own. */
static void
start_agent_probe_thread(GTask *task, gpointer source, gpointer data,
                         GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    start_probes_run(data);
    g_task_return_boolean(task, TRUE);
}

static void start_agent_on_probed(GObject *source, GAsyncResult *result,
                                  gpointer user_data);

/*
 * The start @task is, as far as its probes: on a worker, and the rest
 * from start_agent_on_probed() once they are done.
 *
 * Another start's bind of this agent's sockets is waited for.  This one
 * went on without, taking it that the other would serve them, and when it
 * was up before the other had heard that it was stopped, nobody did: the
 * agent ran with no daemon socket until its next start (VENTURE #1138).
 */
static void
start_agent_probe(ClawtDaemon *self, GTask *task)
{
    StartAgentJob *job = g_task_get_task_data(task);
    StartProbes *probes = job->probes;
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, job->agent_id);
    g_autoptr(GTask) probe = NULL;
    GPtrArray *waiting = self->agent_socket_binds != NULL
        ? g_hash_table_lookup(self->agent_socket_binds, job->agent_id) : NULL;

    if (waiting != NULL) {
        g_ptr_array_add(waiting, g_object_ref(task));
        return;
    }

    /* Stopped while it waited: it binds nothing. */
    if (start_agent_job_stopped(self, job)) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    if (agent != NULL)
        start_probes_want_sockets(self, clawt_agent_get_config(agent),
                                  probes);

    if (probes->socket_path != NULL || probes->read_path != NULL) {
        if (self->agent_socket_binds == NULL)
            self->agent_socket_binds = g_hash_table_new_full(
                g_str_hash, g_str_equal, g_free,
                (GDestroyNotify)g_ptr_array_unref);
        g_hash_table_insert(self->agent_socket_binds,
                            g_strdup(job->agent_id),
                            g_ptr_array_new_with_free_func(g_object_unref));
        probes->socket_claimed = TRUE;
    }

    /* Named on the daemon's context, as the start's own task is. */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);

    probe = g_task_new(self, NULL, start_agent_on_probed,
                       g_object_ref(task));

    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    g_task_set_task_data(probe, probes, NULL);
    g_task_run_in_thread(probe, start_agent_probe_thread);
}

/* A stopped start's sockets, to the agent's present one if it has one. */
static void
start_probes_hand_over(ClawtDaemon *self, StartProbes *probes)
{
    ClawtAgent *agent = clawt_agent_manager_get(self->agents,
                                                probes->agent_id);
    ClawtAgentState state = agent != NULL ? clawt_agent_get_state(agent)
                                          : CLAWT_AGENT_STATE_STOPPED;
    g_autoptr(GError) error = NULL;

    if (probes->socket == NULL || self->ipc_server == NULL ||
        (!clawt_daemon_start_pending(self, probes->agent_id) &&
         state != CLAWT_AGENT_STATE_STARTING &&
         state != CLAWT_AGENT_STATE_RUNNING &&
         state != CLAWT_AGENT_STATE_DEGRADED))
        return;

    if (!clawt_ipc_server_adopt_agent_socket(self->ipc_server,
                                             probes->agent_id,
                                             probes->socket_path,
                                             probes->socket, &error))
        g_warning("agent %s: its own daemon socket: %s", probes->agent_id,
                  error->message);
    /* served and unlinked by the server now, or unlinked already */
    g_clear_object(&probes->socket);
    g_clear_error(&error);

    if (!serve_read_socket(self, probes, &error))
        g_warning("%s", error->message);
}

/*
 * @probes' start is done with the agent's sockets.  What it bound and
 * nobody took goes now, by the path: once the next start has bound its
 * own there, that would be the one removed.  Then whoever waited goes on.
 */
static void
start_probes_settle(ClawtDaemon *self, StartProbes *probes)
{
    g_autofree gchar *agent_id = NULL;
    g_autoptr(GPtrArray) waiting = NULL;
    guint i;

    start_probes_drop_sockets(probes);

    if (!probes->socket_claimed)
        return;
    probes->socket_claimed = FALSE;

    if (self->agent_socket_binds == NULL ||
        !g_hash_table_steal_extended(self->agent_socket_binds,
                                     probes->agent_id, (gpointer *)&agent_id,
                                     (gpointer *)&waiting))
        return;

    for (i = 0; i < waiting->len; i++)
        start_agent_probe(self, g_ptr_array_index(waiting, i));
}

/*
 * Back on the main context from the probes: the socket served and the
 * plan finished, then the files to the render worker -- and the rest of
 * the start waits for them: the process reads TOOLS.org as it starts,
 * so it is spawned only once this agent's render has landed (VENTURE
 * #358).  start_agent_on_rendered() carries on from there.
 */
static void
start_agent_on_probed(GObject *source, GAsyncResult *result,
                      gpointer user_data)
{
    ClawtDaemon *self = CLAWT_DAEMON(source);
    g_autoptr(GTask) task = user_data;
    StartAgentJob *job = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    gboolean stopped;
    gboolean applied = FALSE;

    (void)result;

    /*
     * Stopped while the probes ran: the socket they bound is not adopted
     * and goes here -- unless the agent has been started again since.
     * That start waits for this one's bind, or came up without it when it
     * was one that blocks, so the socket is served for that one: without
     * it a confined agent's box has nothing to bind, and its tools
     * nothing to dial.
     */
    stopped = start_agent_job_stopped(self, job);

    if (stopped)
        start_probes_hand_over(self, job->probes);
    else
        applied = start_probes_apply(self, job->probes, job->plan, &error);

    /* Before anything ends this start, and its probes with it. */
    start_probes_settle(self, job->probes);

    if (stopped) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    if (!applied) {
        if (clawt_daemon_render_is_purging(self, job->agent_id) ||
            clawt_agent_manager_get(self->agents, job->agent_id) == NULL) {
            g_info("agent %s: start refused: %s", job->agent_id,
                   (error != NULL && error->message != NULL)
                       ? error->message : "not started");
            job->refused = TRUE;
        }
        start_agent_job_failed(job, g_steal_pointer(&error));
        clawt_daemon_routine_wake_done(self, job->agent_id);
        g_task_return_boolean(task, TRUE);
        return;
    }

    clawt_daemon_render_enqueue(self, g_steal_pointer(&job->plan),
                                start_agent_on_rendered,
                                g_object_ref(task), start_agent_render_release);
}

/*
 * Start an agent without holding the main loop while its computer comes
 * up.
 *
 * @done runs on the main context once the agent is up or has failed,
 * which is what lets a caller bring a fleet up one at a time without
 * ever being inside a blocking read.  Failures are reported rather than
 * returned, for the same reason.
 *
 * The task is created on whichever context this was dispatched from --
 * for the autostart idle, the daemon's own -- so the completion lands
 * back on the loop that scheduled it rather than on the process default.
 * Three real bugs in this tree came from the other assumption.
 */
static void
daemon_start_agent_async(ClawtDaemon             *self,
                         const gchar             *agent_id,
                         GSourceFunc              done,
                         ClawtDaemonAgentStarted  then,
                         gpointer                 then_data,
                         GDestroyNotify           then_destroy)
{
    g_autoptr(GTask) task = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *config_path = NULL;
    g_autoptr(ClawtComputer) pending = NULL;
    g_autoptr(ClawtFilePlan) plan = NULL;
    StartProbes *probes = NULL;
    StartAgentJob *job = g_new0(StartAgentJob, 1);

    /*
     * g_task_new() captures g_main_context_ref_thread_default(), and
     * dispatching a source does *not* make its context thread-default --
     * GLib pushes nothing on the way in.  So a task created from inside
     * the autostart idle takes the process default and completes on a
     * loop the daemon may never run, which for an embedded daemon is
     * every time.  The whole fleet then sat queued and nothing started.
     *
     * The same trap as the timers and the idle already recorded in this
     * tree, one API along: name the context rather than assuming the
     * ambient one.
     */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);

    task = g_task_new(self, NULL, on_agent_computer_started, done);

    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    job->agent_id = g_strdup(agent_id);
    job->shared = g_strdup(clawt_daemon_shared_computer_id(self, agent_id));
    job->then = then;
    job->then_data = then_data;
    job->then_destroy = then_destroy;
    g_task_set_task_data(task, job, start_agent_job_free);

    /* Where a stop finds it, until start_agent_job_finish(). */
    if (self->start_jobs == NULL)
        self->start_jobs = g_ptr_array_new();
    g_ptr_array_add(self->start_jobs, job);

    if (!start_agent_prepare(self, agent_id, &config_path, &pending, &plan,
                             &probes, &error)) {
        start_agent_job_failed(job, g_steal_pointer(&error));
        /*
         * Not a computer failure, so nothing to count -- but a routine
         * that asked for this start must be free to ask again.
         */
        clawt_daemon_routine_wake_done(self, agent_id);
        g_task_return_boolean(task, TRUE);
        return;
    }

    job->config_path = g_steal_pointer(&config_path);

    /*
     * Nothing to wait on for a computer that starts on first use, the
     * same as for an agent with none -- the synchronous start skips it
     * for the same reason.
     */
    job->computer = (pending != NULL &&
                     !clawt_computer_get_start_on_first_use(pending))
                    ? g_object_ref(pending) : NULL;

    job->plan = g_steal_pointer(&plan);
    job->probes = probes;

    start_agent_probe(self, task);
}

gboolean
clawt_daemon_start_must_wait(ClawtDaemon *self, const gchar *agent_id)
{
	g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

	return !clawt_daemon_machine_check_startable(self, agent_id, NULL) ||
	       clawt_daemon_relaunch_refusal(self, agent_id, NULL) ||
	       (self->stopping != NULL &&
	        g_hash_table_contains(self->stopping, agent_id));
}

/*
 * daemon_start_agent_async() for the rest of the daemon, with nobody
 * waiting on it: the routine guard restarting an agent whose computer
 * refused, from inside the scheduler's tick.
 *
 * Nobody waiting also means nobody to try again, so one that comes while
 * the agent is still stopping, or its machine is being rebuilt or stopped,
 * is kept until that is over: a refusal then left an agent woken by a
 * message asleep on it.
 */
void
clawt_daemon_start_agent_background(
	ClawtDaemon *self,
	const gchar *agent_id
){
	g_return_if_fail(CLAWT_IS_DAEMON(self));
	g_return_if_fail(agent_id != NULL);

	if (clawt_daemon_start_must_wait(self, agent_id)) {
		if (self->starts_waiting == NULL)
			self->starts_waiting = g_hash_table_new_full(
				g_str_hash, g_str_equal, g_free, NULL);
		g_hash_table_add(self->starts_waiting, g_strdup(agent_id));
		return;
	}

	if (self->starts_waiting != NULL)
		g_hash_table_remove(self->starts_waiting, agent_id);

	daemon_start_agent_async(self, agent_id, NULL, NULL, NULL, NULL);
}

void
clawt_daemon_start_agent_then(ClawtDaemon             *self,
                              const gchar             *agent_id,
                              ClawtDaemonAgentStarted  func,
                              gpointer                 data,
                              GDestroyNotify           destroy)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /* Said through @func, as every other failure of a start is. */
    if (agent_id == NULL) {
        g_autoptr(GError) error = g_error_new_literal(
            CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
            "starting an agent needs its id");

        if (func != NULL)
            func(self, NULL, error, data);
        if (destroy != NULL)
            destroy(data);
        return;
    }

    /* With nobody told, a machine that is busy is waited for instead. */
    if (func == NULL) {
        clawt_daemon_start_agent_background(self, agent_id);
        if (destroy != NULL)
            destroy(data);
        return;
    }

    daemon_start_agent_async(self, agent_id, NULL, func, data, destroy);
}

/* A request answered once the agent it starts is up (or is not). */
typedef struct {
    ClawtIpcPending *pending;
    JsonNode        *payload;   /* the success reply's payload, nullable */
} StartAnswer;

static void
start_answer_free(gpointer data)
{
    StartAnswer *answer = data;

    if (answer->pending != NULL) {
        ClawtIpcPending *pending = g_steal_pointer(&answer->pending);

        clawt_ipc_pending_respond(pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(pending),
                                CLAWT_ERROR_FAILED,
                                "the daemon stopped before the agent "
                                "started"));
    }
    g_clear_pointer(&answer->payload, json_node_unref);
    g_free(answer);
}

static void
on_start_answered(ClawtDaemon  *self,
                  const gchar  *agent_id,
                  const GError *error,
                  gpointer      data)
{
    StartAnswer *answer = data;
    JsonNode *request = clawt_ipc_pending_get_request(answer->pending);
    JsonNode *reply;

    (void)self;
    (void)agent_id;

    reply = (error != NULL)
        ? clawt_ipc_error_new(request, error->code, error->message)
        : clawt_ipc_response_new(request, g_steal_pointer(&answer->payload));

    clawt_ipc_pending_respond(g_steal_pointer(&answer->pending), reply);
}

JsonNode *
clawt_daemon_start_agent_answering(ClawtDaemon *self,
                                   JsonNode    *request,
                                   const gchar *agent_id,
                                   JsonNode    *payload)
{
    g_autoptr(GError) error = NULL;
    StartAnswer *answer;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    /*
     * Over a connection: deferred, and answered from the start's
     * completion -- the loop is not held while the agent's files are
     * written or its computer comes up (VENTURE #358).
     */
    if (self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server)) {
        answer = g_new0(StartAnswer, 1);
        answer->pending = clawt_ipc_server_defer(self->ipc_server, request);
        answer->payload = payload;
        clawt_daemon_start_agent_then(self, agent_id, on_start_answered,
                                      answer, start_answer_free);
        return NULL;
    }

    /*
     * In-process (a test, or a caller with no connection to answer
     * later): nobody is served by this loop meanwhile, so it waits.
     */
    if (!clawt_daemon_start_agent(self, agent_id, &error)) {
        if (payload != NULL)
            json_node_unref(payload);
        return clawt_ipc_error_new(request, error->code, error->message);
    }

    return clawt_ipc_response_new(request, payload);
}

/* agent.stop's answer, once the agent and its machine are down. */
static void
on_stop_answered(ClawtDaemon *self, const gchar *agent_id,
                 gboolean was_running, gpointer data)
{
    StartAnswer *answer = data;
    g_autoptr(JsonBuilder) builder = json_builder_new();

    (void)self;
    (void)agent_id;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "stopped");
    json_builder_add_boolean_value(builder, was_running);
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        answer->pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(answer->pending),
                               json_builder_get_root(builder)));
    answer->pending = NULL;
}

JsonNode *
clawt_daemon_stop_agent_answering(ClawtDaemon *self, JsonNode *request,
                                  const gchar *agent_id, gboolean restart)
{
    g_autoptr(JsonBuilder) builder = NULL;
    gboolean stopped;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    /*
     * Over a connection the machine goes down on a worker: podman gives
     * a container ten seconds and a VM is given thirty, and every other
     * client waited behind it (VENTURE #1001).
     */
    if (self->ipc_server != NULL &&
        clawt_ipc_server_can_defer(self->ipc_server)) {
        StartAnswer *answer;

        if (restart)
            return clawt_daemon_restart_agent_answering(self, request,
                                                        agent_id);

        answer = g_new0(StartAnswer, 1);
        answer->pending = clawt_ipc_server_defer(self->ipc_server, request);
        clawt_daemon_stop_agent_then(self, agent_id, on_stop_answered,
                                     answer, start_answer_free);
        return NULL;
    }

    /* In-process: nobody is served by this loop meanwhile, so it waits. */
    stopped = clawt_daemon_stop_agent(self, agent_id, TRUE);

    if (restart)
        return clawt_daemon_start_agent_answering(self, request, agent_id,
                                                  NULL);

    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "stopped");
    json_builder_add_boolean_value(builder, stopped);
    json_builder_end_object(builder);

    return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* A start reported into a reply that is held until it is over. */
typedef struct {
    ClawtDaemon *daemon;  /* not owned: the start's task holds it */
    JsonNode    *reply;   /* owned ref */
    gpointer     hold;
} StartIntoReply;

static void
start_into_reply_free(gpointer data)
{
    StartIntoReply *start = data;

    clawt_daemon_render_release(start->daemon, start->hold);
    g_clear_pointer(&start->reply, json_node_unref);
    g_free(start);
}

static void
on_started_into_reply(ClawtDaemon  *self,
                      const gchar  *agent_id,
                      const GError *error,
                      gpointer      data)
{
    StartIntoReply *start = data;
    JsonObject *frame;
    JsonObject *payload;

    (void)self;
    (void)agent_id;

    if (start->reply == NULL || !JSON_NODE_HOLDS_OBJECT(start->reply))
        return;

    frame = json_node_get_object(start->reply);
    if (!json_object_has_member(frame, "payload") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(frame, "payload")))
        return;

    payload = json_object_get_object_member(frame, "payload");
    json_object_set_boolean_member(payload, "started", error == NULL);
    if (error != NULL)
        json_object_set_string_member(payload, "start_error",
                                      error->message);
}

void
clawt_daemon_start_agent_into_reply(ClawtDaemon *self,
                                    const gchar *agent_id,
                                    JsonNode    *reply)
{
    StartIntoReply *start;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(reply != NULL);

    start = g_new0(StartIntoReply, 1);
    start->daemon = self;
    start->reply = json_node_ref(reply);
    start->hold = clawt_daemon_render_hold(self);
    clawt_daemon_start_agent_then(self, agent_id, on_started_into_reply,
                                  start, start_into_reply_free);
}

gboolean
clawt_daemon_interrupt_agent(ClawtDaemon  *self,
                             const gchar  *agent_id,
                             guint        *out_killed,
                             GError      **error)
{
    ClawtAgent *agent;
    ClawtAgentRuntime *runtime;
    g_autoptr(ClawtEvent) event = NULL;
    guint killed = 0;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (out_killed != NULL)
        *out_killed = 0;

    agent = clawt_agent_manager_get(self->agents, agent_id);

    if (agent == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no agent called '%s'",
                    agent_id != NULL ? agent_id : "");
        return FALSE;
    }

    runtime = clawt_agent_get_runtime(agent);

    if (runtime == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "%s is not running, so it has nothing in flight to stop",
                    agent_id);
        return FALSE;
    }

    if (!clawt_agent_runtime_interrupt(runtime, &killed, error))
        return FALSE;

    if (out_killed != NULL)
        *out_killed = killed;

    /*
     * Marked idle here rather than waiting for libreclaw to lower its
     * typing indicator.
     *
     * Killing a turn mid-flight is the one case where that indicator may
     * never arrive -- the code that lowers it runs when the turn
     * finishes, and the turn was just taken out from under it. An agent
     * that shows as working for ever after somebody pressed stop is
     * precisely the state the button exists to get out of, so the daemon
     * says so itself. A later typing frame from libreclaw is idempotent.
     */
    clawt_agent_set_activity(agent, FALSE, NULL);
    clawt_daemon_activity_refresh(self, clawt_agent_get_id(agent));

    /*
     * Handoffs first, and dropped rather than run.  A turn somebody
     * stopped did not finish deciding, so carrying out the transfers it
     * had queued would be acting on half a decision -- which is the
     * opposite of what pressing stop means.  It has to happen *before*
     * the settle, because the settle is what would otherwise run them.
     *
     * Deliberately unlike the steer queue, which survives an interrupt:
     * a steer is what somebody typed *instead*, and a handoff is part of
     * what was stopped.
     */
    clawt_daemon_handoff_drop_queued(
        self, agent_id,
        "the turn that asked for it was interrupted before it finished");

    /*
     * And everything that ends with a turn.  A steer typed while the
     * agent was working is drained here on purpose: pressing stop is how
     * somebody says "not that, this", and dropping the "this" would
     * leave them having only cancelled.
     */
    clawt_daemon_turn_settle(self, agent_id);

    event = clawt_event_new("agent.interrupted", agent_id);
    clawt_event_set_detail_int(event, "killed", (gint64)killed);
    clawt_event_bus_publish(self->bus, event);

    return TRUE;
}

/* ── A stopped agent's tasks wait for it (VENTURE #219) ──────────── */

/*
 * The sender a re-handed task comes from: its delegator when that is an
 * agent the fleet still has -- the conversation the work was asked in is
 * theirs -- or the operator.
 */
static const gchar *
requeue_sender(ClawtDaemon *self, ClawtTask *task)
{
    const gchar *origin = clawt_task_get_origin(task);

    /* Another fleet's work never becomes the operator's (VENTURE #1034). */
    if (clawt_sender_kind_of(origin) == CLAWT_SENDER_REMOTE)
        return origin;

    if (origin != NULL &&
        g_strcmp0(origin, clawt_task_get_assignee(task)) != 0 &&
        clawt_agent_manager_get(self->agents, origin) != NULL)
        return origin;

    return "user";
}

/* Whether @agent_id's mailbox still holds an undelivered item for @task_id. */
gboolean
clawt_daemon_task_still_queued(ClawtDaemon *self, const gchar *agent_id,
                  const gchar *task_id)
{
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);
    ClawtMailbox *mailbox = agent != NULL ? clawt_agent_get_mailbox(agent)
                                          : NULL;
    ClawtMailboxFilter filter = { -1, 0, TRUE };
    g_autoptr(GPtrArray) items = NULL;
    guint i;

    if (mailbox == NULL)
        return FALSE;

    items = clawt_mailbox_list(mailbox, &filter);
    for (i = 0; items != NULL && i < items->len; i++) {
        ClawtMailboxItem *item = g_ptr_array_index(items, i);
        ClawtMailboxState state = clawt_mailbox_item_get_state(item);

        if ((state == CLAWT_MAILBOX_PENDING ||
             state == CLAWT_MAILBOX_LEASED) &&
            g_strcmp0(clawt_mailbox_item_get_task_id(item), task_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Hands @task back to its stopped assignee's mailbox, which keeps it
 * until the agent starts: the work, its contract, and a line saying a
 * stop interrupted it, so the agent checks what it had already done.
 * Composed the way a retry is (clawt-incident.c): a delegator's words
 * escaped, the operator's as written, into the task's own thread when
 * it has one.
 */
static gboolean
rehand_task(ClawtDaemon *self, ClawtTask *task, GError **error)
{
    const gchar *assignee = clawt_task_get_assignee(task);
    const gchar *sender = requeue_sender(self, task);
    const gchar *thread = clawt_task_get_thread_room(task);
    const gchar *target = assignee;
    g_autofree gchar *guidance = clawt_task_assignment_guidance_for(task);
    g_autofree gchar *again = g_strdup_printf(
        "You were stopped while you were working on task "
        "%s, and it is still yours: it was not failed, and it is handed "
        "back to you now that you are running again. Your earlier turn may "
        "have done part of it -- check what is already there (its checkout, "
        "its notes, what you said) before you carry on, then finish it with "
        "clawtilla_task_complete.", clawt_task_get_id(task));
    g_autoptr(GString) body = NULL;
    g_autoptr(ClawtMessage) message = NULL;

    if (clawt_sender_kind_of(sender) == CLAWT_SENDER_REMOTE) {
        message = clawt_fed_assignment_message(self->rooms, self->agents, task,
                                               assignee, NULL, again, error);
        if (message == NULL)
            return FALSE;
        clawt_message_set_redelivery(message, TRUE);
        return clawt_mailbox_router_send(self->router, message, error) >= 0;
    }

    if (g_strcmp0(sender, "user") != 0) {
        g_autofree gchar *work = clawt_preamble_escape(
            clawt_task_get_prompt(task));

        body = g_string_new(work);
    } else {
        body = g_string_new(clawt_task_get_prompt(task));
    }

    g_string_append(body, guidance);
    g_string_append_printf(body, "\n\n[clawtilla] %s", again);

    if (thread != NULL && g_strcmp0(sender, clawt_task_get_origin(task)) == 0 &&
        clawt_room_manager_get(self->rooms, thread) != NULL)
        target = thread;

    message = clawt_message_new(target, sender, body->str);
    clawt_message_set_composed(message, TRUE);
    clawt_message_set_redelivery(message, TRUE);
    clawt_message_set_task_id(message, clawt_task_get_id(task));
    clawt_message_set_brief(message, clawt_task_get_owner_round(task));
    clawt_message_set_model(message, clawt_task_get_model(task));
    clawt_message_set_depth(message, 0);

    if (clawt_task_get_consult(task))
        clawt_message_set_consult(message, CLAWT_CONSULT_ASKED);

    return clawt_mailbox_router_send(self->router, message, error) >= 0;
}

/*
 * Tells @task's delegator it was re-queued, not failed: the same room
 * and audience a settle notice would use, one way.
 */
static void
send_requeue_notice(ClawtDaemon *self, ClawtTask *task, gint64 hours)
{
    ClawtAgent *target = settle_notice_target(self, task, CLAWT_TASK_PENDING);
    const gchar *assignee = clawt_task_get_assignee(task);
    ClawtRoom *room = NULL;
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GString) body = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *prompt = NULL;
    g_autofree gchar *clipped = NULL;

    if (target == NULL || self->router == NULL || self->rooms == NULL)
        return;

    if (clawt_task_get_room(task) != NULL)
        room = clawt_room_manager_get(self->rooms, clawt_task_get_room(task));
    if (room != NULL && !clawt_room_has_member(room, clawt_task_get_origin(task)))
        room = NULL;
    if (room == NULL)
        room = clawt_room_manager_get_direct(self->rooms,
                                             clawt_task_get_origin(task),
                                             assignee);
    if (room == NULL)
        return;

    prompt = clawt_utf8_truncate(clawt_task_get_prompt(task), 200, FALSE);
    clipped = clawt_preamble_escape(prompt);
    body = g_string_new(NULL);
    g_string_append_printf(body,
        "[clawtilla] Task %s was re-queued, not failed: '%s', who you "
        "delegated it to, was stopped while working on it (\"%s\"). It "
        "stays with '%s' and is handed back when '%s' starts again",
        clawt_task_get_id(task), assignee, clipped != NULL ? clipped : "",
        assignee, assignee);
    if (hours > 0)
        g_string_append_printf(body,
            "; if '%s' is still stopped %" G_GINT64_FORMAT " hour%s from now "
            "it fails then and you will be told", assignee, hours,
            hours == 1 ? "" : "s");
    g_string_append(body,
        ". Nothing to do unless you would rather re-delegate it. This "
        "notice closes the exchange.");

    message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
                                body->str);
    clawt_message_set_task_id(message, clawt_task_get_id(task));
    clawt_message_set_depth(message, 0);
    clawt_message_set_one_way(message, TRUE);
    clawt_message_set_only_for(message, clawt_task_get_origin(task));

    if (clawt_mailbox_router_send(self->router, message, &error) < 0)
        g_warning("daemon: task %s was re-queued and its delegator %s could "
                  "not be told: %s", clawt_task_get_id(task),
                  clawt_task_get_origin(task), error->message);
}

/*
 * Tells @task's delegator it has stopped moving (daemon-stuck.c says
 * when, once per stall): the same room and audience as the notice above.
 */
void
clawt_daemon_send_stuck_notice(ClawtDaemon *self, ClawtTask *task,
                               const gchar *text)
{
    ClawtAgent *target = settle_notice_target(self, task, CLAWT_TASK_RUNNING);
    ClawtRoom *room = NULL;
    g_autoptr(ClawtMessage) message = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *body = NULL;

    if (target == NULL || self->router == NULL || self->rooms == NULL)
        return;

    if (clawt_task_get_room(task) != NULL)
        room = clawt_room_manager_get(self->rooms, clawt_task_get_room(task));
    if (room != NULL && !clawt_room_has_member(room, clawt_task_get_origin(task)))
        room = NULL;
    if (room == NULL)
        room = clawt_room_manager_get_direct(self->rooms,
                                             clawt_task_get_origin(task),
                                             clawt_task_get_assignee(task));
    if (room == NULL)
        return;

    body = g_strdup_printf("[clawtilla] %s", text);
    message = clawt_message_new(clawt_room_get_id(room), CLAWT_SYSTEM_SENDER,
                                body);
    clawt_message_set_task_id(message, clawt_task_get_id(task));
    clawt_message_set_depth(message, 0);
    clawt_message_set_one_way(message, TRUE);
    clawt_message_set_only_for(message, clawt_task_get_origin(task));

    /*
     * Delivered only while this stall lasts (VENTURE #457).  A delegator
     * busy in a long turn takes it from the queue minutes later, and by
     * then the task may have finished or moved; the drain drops it then
     * (stuck_notice_is_over() in the router) rather than report a stall
     * that is over.
     */
    clawt_message_set_stuck_since(message, clawt_task_get_stuck_since(task));

    if (clawt_mailbox_router_send(self->router, message, &error) < 0)
        g_warning("daemon: task %s is stuck and its delegator %s could not "
                  "be told: %s", clawt_task_get_id(task),
                  clawt_task_get_origin(task), error->message);
}

static GHashTable *
stop_requeued(ClawtDaemon *self)
{
    if (self->stop_requeued == NULL)
        self->stop_requeued = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                    g_free, g_free);
    return self->stop_requeued;
}

/* Every active task of @agent_id's, back to pending and handed back. */
guint
clawt_daemon_tasks_requeue_for_stop(ClawtDaemon *self, const gchar *agent_id)
{
    g_autoptr(GPtrArray) tasks = NULL;
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    gint64 hours;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    guint requeued = 0;
    guint i;

    if (self->tasks == NULL)
        return 0;

    hours = clawt_config_get_int(self->config,
                                 "orchestration.stopped_assignee_hours");
    tasks = clawt_task_manager_list_involving(self->tasks, agent_id, FALSE);

    /* Collected first: requeueing changes what the walk would see. */
    for (i = 0; tasks != NULL && i < tasks->len; i++) {
        ClawtTask *task = g_ptr_array_index(tasks, i);

        /*
         * Not a best-of group: its attempts carry it, and they go on
         * whether or not the delegator it is filed under is up.  Handed
         * back, it was ordinary work nobody could complete, and pending it
         * was never ranked (#1034).
         */
        if (clawt_task_is_best_of_group(task))
            continue;

        if (clawt_task_state_is_active(clawt_task_get_state(task)) &&
            g_strcmp0(clawt_task_get_assignee(task), agent_id) == 0)
            g_ptr_array_add(ids, g_strdup(clawt_task_get_id(task)));
    }

    for (i = 0; i < ids->len; i++) {
        const gchar *id = g_ptr_array_index(ids, i);
        ClawtTask *task = clawt_task_manager_get(self->tasks, id);
        g_autoptr(GError) error = NULL;
        g_autofree gchar *what = NULL;
        gint64 *stamp;

        if (task == NULL)
            continue;

        /*
         * Handed back only when nothing already will be: an assignment
         * still in the mailbox reaches the agent when it starts anyway.
         */
        if (!clawt_daemon_task_still_queued(self, agent_id, id) &&
            !rehand_task(self, task, &error)) {
            g_autofree gchar *why = g_strdup_printf(
                "%s was stopped and the task could not be handed back to it: "
                "%s", agent_id, error != NULL ? error->message : "no reason");

            clawt_task_manager_fail(self->tasks, id, why);
            continue;
        }

        what = g_strdup_printf("re-queued: %s was stopped while working on "
                               "it; handed back when it starts", agent_id);
        if (!clawt_task_manager_requeue_stopped(self->tasks, id, what))
            continue;

        stamp = g_new(gint64, 1);
        *stamp = now;
        g_hash_table_replace(stop_requeued(self), g_strdup(id), stamp);
        send_requeue_notice(self, task, hours);
        requeued++;
    }

    if (requeued > 0)
        g_message("tasks: %u of %s's re-queued for its next start", requeued,
                  agent_id);

    return requeued;
}

guint
clawt_daemon_stopped_tasks_expire(ClawtDaemon *self, gint64 now)
{
    g_autoptr(GPtrArray) live = NULL;
    g_autoptr(GPtrArray) expired = g_ptr_array_new_with_free_func(g_free);
    gint64 hours;
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), 0);

    if (self->tasks == NULL || self->agents == NULL)
        return 0;

    hours = clawt_config_get_int(self->config,
                                 "orchestration.stopped_assignee_hours");
    live = clawt_task_manager_list(self->tasks, NULL, FALSE);

    for (i = 0; live != NULL && i < live->len; i++) {
        ClawtTask *task = g_ptr_array_index(live, i);
        const gchar *id = clawt_task_get_id(task);
        const gchar *assignee = clawt_task_get_assignee(task);
        /*
         * A backlog task, or one blocked before anybody had it, has no
         * assignee: the lookup is not asked about it.  It was, once a
         * minute per such task, and the agent manager's precondition
         * logged a CRITICAL each time -- for ever, for a task waiting on
         * a cancelled blocker (VENTURE #454).
         */
        ClawtAgent *agent = (assignee != NULL)
            ? clawt_agent_manager_get(self->agents, assignee) : NULL;
        gint64 *since;

        if (!clawt_task_state_is_active(clawt_task_get_state(task)) ||
            clawt_task_is_best_of_group(task) ||
            agent == NULL ||
            clawt_agent_get_state(agent) != CLAWT_AGENT_STATE_STOPPED) {
            if (self->stop_requeued != NULL)
                g_hash_table_remove(self->stop_requeued, id);
            continue;
        }

        /*
         * A stopped assignee's task the table does not know -- one this
         * daemon inherited across a restart -- is timed from now.
         */
        since = g_hash_table_lookup(stop_requeued(self), id);
        if (since == NULL) {
            since = g_new(gint64, 1);
            *since = now;
            g_hash_table_replace(self->stop_requeued, g_strdup(id), since);
        }

        if (hours > 0 && now - *since >= hours * 60 * 60)
            g_ptr_array_add(expired, g_strdup(id));
    }

    for (i = 0; i < expired->len; i++) {
        const gchar *id = g_ptr_array_index(expired, i);
        ClawtTask *task = clawt_task_manager_get(self->tasks, id);
        g_autofree gchar *why = g_strdup_printf(
            "%s was stopped while working on this and has not been started "
            "again in %" G_GINT64_FORMAT " hour%s "
            "(orchestration.stopped_assignee_hours); it was re-queued, and is "
            "failed now so nobody waits on it for ever",
            task != NULL ? clawt_task_get_assignee(task) : "its agent",
            hours, hours == 1 ? "" : "s");

        clawt_task_manager_fail(self->tasks, id, why);
        g_hash_table_remove(self->stop_requeued, id);
    }

    return expired->len;
}

/* ── A machine taken down off the loop (VENTURE #1001, #1014) ────── */

typedef struct {
    ClawtDaemonComputerDown func;
    gpointer                data;
    GDestroyNotify          destroy;
    ClawtDaemon            *daemon;    /* owned */
    ClawtComputer          *computer;  /* owned */
    gchar                  *owner;     /* the machine, in machines_busy */
    gboolean                teardown;
} ComputerDown;

static void
on_computer_down(GObject *source, GAsyncResult *result, gpointer user_data);

/* clawt_daemon_machine_take()'s: the machine is this one's to take down. */
static void
computer_down_run(gpointer data)
{
    ComputerDown *down = data;

    clawt_computer_lifecycle_async(down->computer,
                                   down->teardown
                                       ? CLAWT_COMPUTER_LIFECYCLE_TEARDOWN
                                       : CLAWT_COMPUTER_LIFECYCLE_STOP,
                                   down->daemon->main_context, NULL,
                                   on_computer_down, down);
}

static void
on_computer_down(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ComputerDown *down = user_data;
    g_autoptr(ClawtDaemon) self = down->daemon;
    g_autoptr(GError) error = NULL;

    clawt_computer_lifecycle_finish(CLAWT_COMPUTER(source), result, &error);
    self->machines_down--;

    /*
     * Free before anybody is told, since a restart starts the agent from
     * @func; and the starts that waited only after it, or one of them
     * could have the machine before a rebuild that was next in line.
     */
    clawt_daemon_machine_release(self, down->owner);
    if (down->func != NULL)
        down->func(self, error, down->data);
    clawt_daemon_start_the_waiting(self);

    if (down->destroy != NULL)
        down->destroy(down->data);
    g_object_unref(down->computer);
    g_free(down->owner);
    g_free(down);
}

void
clawt_daemon_computer_down_then(ClawtDaemon             *self,
                                const gchar             *owner,
                                ClawtComputer           *computer,
                                gboolean                 teardown,
                                ClawtDaemonComputerDown  func,
                                gpointer                 data,
                                GDestroyNotify           destroy)
{
    ComputerDown *down;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(owner != NULL);
    g_return_if_fail(CLAWT_IS_COMPUTER(computer));

    down = g_new0(ComputerDown, 1);
    down->func = func;
    down->data = data;
    down->destroy = destroy;
    down->daemon = g_object_ref(self);
    down->computer = g_object_ref(computer);
    down->owner = g_strdup(owner);
    down->teardown = teardown;

    /* What clawt_daemon_stop() waits for, queued behind another or not. */
    self->machines_down++;
    clawt_daemon_machine_queue(self, owner,
                               teardown ? CLAWT_MACHINE_TEARDOWN
                                        : CLAWT_MACHINE_STOP,
                               computer_down_run, down);
}

gboolean
clawt_daemon_id_refusal(ClawtDaemon *self, const gchar *agent_id,
                        GError **error)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (agent_id == NULL)
        return FALSE;

    if (self->removing != NULL &&
        g_hash_table_contains(self->removing, agent_id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "'%s' is still being removed; try again when it is done",
                    agent_id);
        return TRUE;
    }

    if (self->renaming != NULL) {
        GHashTableIter iter;
        gpointer from;
        gpointer to;

        g_hash_table_iter_init(&iter, self->renaming);
        while (g_hash_table_iter_next(&iter, &from, &to)) {
            if (g_strcmp0(from, agent_id) != 0 &&
                g_strcmp0(to, agent_id) != 0)
                continue;

            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                        "'%s' is being renamed to '%s'; try again when it is "
                        "done", (const gchar *)from, (const gchar *)to);
            return TRUE;
        }
    }

    return FALSE;
}

gboolean
clawt_daemon_agent_unsettled(ClawtDaemon *self, const gchar *agent_id,
                             GError **error)
{
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(agent_id != NULL, FALSE);

    if (self->stopping != NULL &&
        g_hash_table_contains(self->stopping, agent_id)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                    "%s is still stopping; try again once it has stopped",
                    agent_id);
        return TRUE;
    }

    if (clawt_daemon_relaunch_refusal(self, agent_id, error))
        return TRUE;

    for (i = 0; self->start_jobs != NULL && i < self->start_jobs->len; i++) {
        StartAgentJob *job = g_ptr_array_index(self->start_jobs, i);

        if (g_strcmp0(job->agent_id, agent_id) != 0)
            continue;

        if (job->stopped)
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                        "%s was stopped while it was starting, and that "
                        "start is not over yet; try again in a moment",
                        agent_id);
        else
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_AGENT_STATE,
                        "%s is on its way up; stop it first "
                        "(clawtilla agent stop %s)", agent_id, agent_id);
        return TRUE;
    }

    return clawt_daemon_id_refusal(self, agent_id, error);
}

ClawtComputer *
clawt_daemon_agent_own_computer(ClawtDaemon *self, const gchar *agent_id)
{
    ClawtAgent *agent;
    ClawtAgentConfig *config;
    ClawtComputer *computer;
    g_autoptr(ClawtComputer) built = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    /* A shared machine belongs to its computers: entry. */
    if (clawt_daemon_shared_computer_id(self, agent_id) != NULL)
        return NULL;

    agent = clawt_agent_manager_get(self->agents, agent_id);
    computer = agent != NULL ? clawt_agent_get_computer(agent) : NULL;
    config = clawt_config_get_agent(self->config, agent_id);

    /*
     * An agent that was never started has no computer object, but its
     * container may still be there from a previous run.  Building one
     * from the config finds it by name.
     */
    if (computer == NULL && config != NULL) {
        g_autoptr(GPtrArray) defaults =
            clawt_config_get_default_mounts(self->config);

        built = clawt_computer_factory_create(config, defaults,
                                              self->pod_bridge, NULL);
        computer = built;
    }

    if (computer == NULL || clawt_computer_get_computer_type(computer) ==
                                CLAWT_COMPUTER_NONE)
        return NULL;

    return g_object_ref(computer);
}

static void
note_start_machine_down(ClawtDaemon *self, const GError *error,
                        gpointer data)
{
    (void)self;

    if (error != NULL)
        g_warning("agent %s: the machine its stopped start brought up is "
                  "still there: %s", (const gchar *)data, error->message);
}

/*
 * The computer of a start that was stopped on its way came up all the
 * same, on its thread: what the stop asked for is done to it now --
 * unless the agent has been started again since, whose machine it is.
 */
static void
end_of_start_machine(ClawtDaemon *self, StartAgentJob *job)
{
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, job->agent_id);
    g_autofree gchar *owner = NULL;

    if (job->machine == START_MACHINE_KEEP ||
        clawt_daemon_start_pending(self, job->agent_id))
        return;

    if (agent != NULL) {
        ClawtAgentState state = clawt_agent_get_state(agent);

        if (state != CLAWT_AGENT_STATE_STOPPED &&
            state != CLAWT_AGENT_STATE_ERROR)
            return;
    }

    if (job->shared != NULL) {
        g_autoptr(GPtrArray) others = clawt_daemon_shared_in_use(
            self, job->shared, job->agent_id);

        if (others->len > 0)
            return;
    }

    owner = job->shared != NULL ? clawt_computer_shared_owner(job->shared)
                                : g_strdup(job->agent_id);
    clawt_daemon_computer_down_then(
        self, owner, job->computer,
        job->machine == START_MACHINE_TEARDOWN && job->shared == NULL,
        note_start_machine_down, g_strdup(job->agent_id), g_free);
}

void
clawt_daemon_starts_teardown(ClawtDaemon *self, const gchar *agent_id)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    starts_stop(self, agent_id, START_MACHINE_TEARDOWN);
}

typedef struct {
    gchar                   *agent_id;
    ClawtDaemonAgentStopped  func;
    gpointer                 data;
    GDestroyNotify           destroy;
    gboolean                 process_only;  /* told before the machine is down */
} StopThen;

static void
stop_then_free(gpointer data)
{
    StopThen *stop = data;

    if (stop->destroy != NULL)
        stop->destroy(stop->data);
    g_free(stop->agent_id);
    g_free(stop);
}

/*
 * One stop of one agent, from its process being asked to go until its
 * machine is down.
 *
 * Everything it needs is held: requests are served while it waits, and
 * one of them can replace the agent's computer -- an agent.start did,
 * after an `agent set` had marked it stale, and the stop then stopped a
 * freed computer (VENTURE #442) -- or drop the agent with a reload.
 */
typedef struct {
    ClawtDaemon   *daemon;     /* owned */
    gchar         *agent_id;
    ClawtAgent    *agent;      /* owned */
    ClawtComputer *computer;   /* owned; NULL for none */
    gchar         *shared;     /* its computers: entry, or NULL */
    gchar         *owner;      /* the machine, in machines_busy */
    gboolean       stop_machine;
    gboolean       requeue;
    gboolean       relaunch;   /* only a restart or a reset asked for it */
    gboolean       in_machine; /* its process has gone */
    gboolean       machine_only; /* and had, before this was asked for */
    GPtrArray     *waiting;    /* StopThen */
} StopRun;

static void
stop_run_free(gpointer data)
{
    StopRun *run = data;

    g_clear_pointer(&run->waiting, g_ptr_array_unref);
    g_clear_object(&run->agent);
    g_clear_object(&run->computer);
    g_free(run->agent_id);
    g_free(run->shared);
    g_free(run->owner);
    g_clear_object(&run->daemon);
    g_free(run);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(StopRun, stop_run_free)

static StopRun *
stop_run_get(ClawtDaemon *self, const gchar *agent_id)
{
    return (self->stop_runs != NULL && agent_id != NULL)
        ? g_hash_table_lookup(self->stop_runs, agent_id) : NULL;
}

/*
 * What every stop does first, and the run when there is a process or a
 * machine to stop: %NULL otherwise, with @was_running saying whether a
 * start on its way was called off.
 */
static StopRun *
stop_run_begin(ClawtDaemon *self, const gchar *agent_id,
               gboolean stop_machine, gboolean requeue,
               gboolean *was_running)
{
    ClawtAgent *agent = clawt_agent_manager_get(self->agents, agent_id);
    ClawtComputer *computer;
    StopRun *run;
    gboolean machine_only = FALSE;

    /*
     * Its own socket closes whatever state it is in: an agent whose
     * process already exited still had the socket its tools dialled,
     * and a stop is where that ends.
     */
    clawt_daemon_agent_socket_close(self, agent_id);

    /*
     * Whatever its state says: a start on its way leaves it STOPPED
     * until the launch.  Stopping one is stopping the agent.
     */
    *was_running = starts_stop(self, agent_id, stop_machine
                                   ? START_MACHINE_STOP
                                   : START_MACHINE_KEEP) > 0;

    /* And one kept until its machine is free: it is not started then. */
    if (self->starts_waiting != NULL && agent_id != NULL &&
        g_hash_table_remove(self->starts_waiting, agent_id))
        *was_running = TRUE;

    if (agent == NULL)
        return NULL;

    /*
     * Stopped already, by a reset that left its machine up to start it on
     * again.  It will not now, and nobody else would take that machine
     * down: a later stop finds the agent stopped.
     */
    if (clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_STOPPED) {
        machine_only = stop_machine &&
                       clawt_daemon_relaunch_holds_machine(self, agent_id);
        if (!machine_only)
            return NULL;
    }

    *was_running = TRUE;

    run = g_new0(StopRun, 1);
    run->daemon = g_object_ref(self);
    run->agent_id = g_strdup(agent_id);
    run->agent = g_object_ref(agent);
    run->stop_machine = stop_machine;
    run->requeue = requeue;
    run->machine_only = machine_only;

    /* Now: a removal served while this waits takes the entry with it. */
    run->shared = g_strdup(clawt_daemon_shared_computer_id(self, agent_id));
    run->owner = clawt_daemon_machine_owner(self, agent_id);

    computer = clawt_agent_get_computer(agent);
    if (computer != NULL)
        run->computer = g_object_ref(computer);

    /*
     * And no start of it until this one is done: start_agent_prepare()
     * refuses while it is in the set, rather than building a computer
     * and a process under a stop that has not finished.
     */
    if (self->stopping == NULL)
        self->stopping = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    g_hash_table_add(self->stopping, g_strdup(agent_id));

    return run;
}

/*
 * The process has gone.  Returns whether its machine is to be stopped
 * too, which is whichever caller's own business how.
 */
static gboolean
stop_run_exited(StopRun *run)
{
    ClawtDaemon *self = run->daemon;
    gboolean stop_machine = run->stop_machine && run->computer != NULL;

    /* Its asks die with it: the hook that was waiting on each is gone. */
    if (!run->machine_only)
        clawt_daemon_policy_abandon(self, run->agent_id);

    /*
     * And its machine, when the caller meant the whole thing.
     *
     * `computer.container.keep` said "keep the container when the agent
     * stops, instead of removing it" for as long as it has existed, and
     * nothing stopped the computer when an agent stopped -- so the
     * setting described a moment that never happened, and every
     * container an agent had ever used went on running under a stopped
     * agent until somebody found it in `podman ps`.
     */
    /*
     * A shared machine stops with its last agent, not with any of them:
     * stopping it under the others would end their turns.  One of them
     * still coming up is on it too: its start may have the machine
     * already, and would launch on one that had just been stopped.
     */
    if (stop_machine && run->shared != NULL) {
        g_autoptr(GPtrArray) others = clawt_daemon_shared_in_use(
            self, run->shared, run->agent_id);

        if (others->len > 0)
            stop_machine = FALSE;
    }

    /* Said, and its tasks seen to, by the stop that ended its process. */
    if (run->machine_only)
        return stop_machine;

    clawt_event_bus_emit(self->bus, "agent.stopped", run->agent_id);

    /*
     * Its tasks wait for it rather than failing (VENTURE #219): `agent
     * stop` is as often a pause to change an account or a model as an
     * ending, and an idle stop happens with nobody deciding anything.
     * Each active task goes back to pending, keeps its assignee, and is
     * handed back when the agent starts; its delegator is told it was
     * re-queued.  orchestration.stopped_assignee_hours fails it if the
     * agent stays stopped (clawt_daemon_stopped_tasks_expire()), and
     * clawt_daemon_stop_agent_for_good() fails it at once.  Not from a
     * daemon that is stopping itself: the next one sorts those out.
     */
    if (run->requeue && self->running)
        clawt_daemon_tasks_requeue_for_stop(self, run->agent_id);

    return stop_machine;
}

/* This machine or the one the agent runs on, which nothing powers off. */
static gboolean
stops_at_once(ClawtComputer *computer)
{
    ClawtComputerType type = clawt_computer_get_computer_type(computer);

    return type == CLAWT_COMPUTER_NONE || type == CLAWT_COMPUTER_HOST;
}

static void
stop_run_machine_here(StopRun *run)
{
    g_autoptr(GError) error = NULL;

    if (!clawt_computer_stop(run->computer, &error))
        g_warning("agent %s: its machine did not stop: %s", run->agent_id,
                  error != NULL ? error->message : "no reason given");
}

/*
 * Down, all of it: the agent may start again, and everybody who asked is
 * told in the order they did.  Takes @run.
 */
static void
stop_run_end(StopRun *run)
{
    g_autoptr(StopRun) owned = run;
    g_autoptr(ClawtDaemon) self = g_object_ref(run->daemon);
    guint i;

    g_hash_table_remove(self->stopping, run->agent_id);
    g_hash_table_remove(self->stop_runs, run->agent_id);

    for (i = 0; i < run->waiting->len; i++) {
        StopThen *stop = g_ptr_array_index(run->waiting, i);

        if (stop->func != NULL)
            stop->func(self, run->agent_id, TRUE, stop->data);
    }

    clawt_daemon_start_the_waiting(self);
}

static void
on_stop_run_machine_down(ClawtDaemon *self, const GError *error,
                         gpointer data)
{
    StopRun *run = data;

    (void)self;

    if (error != NULL)
        g_warning("agent %s: its machine did not stop: %s", run->agent_id,
                  error->message);

    stop_run_end(run);
}

static void
on_stop_run_exited(GObject *source, GAsyncResult *result, gpointer user_data)
{
    StopRun *run = user_data;
    g_autoptr(ClawtDaemon) self = g_object_ref(run->daemon);
    g_autoptr(GPtrArray) told = NULL;
    guint i;

    clawt_agent_stop_finish(CLAWT_AGENT(source), result);
    self->stops_waiting--;
    run->in_machine = TRUE;

    if (!stop_run_exited(run)) {
        stop_run_end(run);
        return;
    }

    /* Nothing to power off, so no turn at a machine to wait for. */
    if (stops_at_once(run->computer)) {
        stop_run_machine_here(run);
        stop_run_end(run);
        return;
    }

    /*
     * Off the loop, a shared machine included: nobody starts on it
     * meanwhile, because it is in self->machines_busy from here until it
     * is down (VENTURE #1014).
     *
     * Whoever asked only about the process is told once the machine is in
     * that queue, so what they do to it next is behind this.
     */
    told = g_ptr_array_new_with_free_func(stop_then_free);
    for (i = 0; i < run->waiting->len; ) {
        StopThen *stop = g_ptr_array_index(run->waiting, i);

        if (stop->process_only)
            g_ptr_array_add(told, g_ptr_array_steal_index(run->waiting, i));
        else
            i++;
    }

    clawt_daemon_computer_down_then(self, run->owner, run->computer, FALSE,
                                    on_stop_run_machine_down, run, NULL);

    for (i = 0; i < told->len; i++) {
        StopThen *stop = g_ptr_array_index(told, i);

        stop->func(self, stop->agent_id, TRUE, stop->data);
    }
}

/*
 * The stop everything on the loop makes: nothing here waits.
 *
 * It used to wait for the process by iterating the daemon's context from
 * inside the request, for up to five seconds.  Whatever that iteration
 * served could be another stop, waiting inside the first, and the first
 * could not end before it: under load the oldest request was answered
 * last, or not at all (VENTURE #1023).  A second stop of an agent that
 * is already going joins the first, and both are told when it is down.
 */
static gboolean
stop_agent_async(ClawtDaemon *self, const gchar *agent_id,
                 gboolean stop_machine, gboolean requeue, gboolean relaunch,
                 ClawtDaemonAgentStopped func, gpointer data,
                 GDestroyNotify destroy)
{
    StopThen *stop = g_new0(StopThen, 1);
    StopRun *run = stop_run_get(self, agent_id);
    gboolean was_running = TRUE;

    stop->agent_id = g_strdup(agent_id);
    stop->func = func;
    stop->data = data;
    stop->destroy = destroy;
    stop->process_only = func != NULL && !stop_machine && !relaunch;

    /* Only its machine is left, and that is not what was asked about. */
    if (run != NULL && run->in_machine && stop->process_only) {
        func(self, stop->agent_id, TRUE, data);
        stop_then_free(stop);
        return TRUE;
    }

    if (run != NULL) {
        run->stop_machine |= stop_machine;
        run->requeue &= requeue;
        run->relaunch &= relaunch;
        g_ptr_array_add(run->waiting, stop);
        if (self->starts_waiting != NULL)
            g_hash_table_remove(self->starts_waiting, agent_id);
        return TRUE;
    }

    run = stop_run_begin(self, stop->agent_id, stop_machine, requeue,
                         &was_running);

    if (run == NULL) {
        if (func != NULL)
            func(self, stop->agent_id, was_running, data);
        stop_then_free(stop);
        return was_running;
    }

    run->relaunch = relaunch;
    run->waiting = g_ptr_array_new_with_free_func(stop_then_free);
    g_ptr_array_add(run->waiting, stop);

    if (self->stop_runs == NULL)
        self->stop_runs = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    g_hash_table_insert(self->stop_runs, g_strdup(run->agent_id), run);
    self->stops_waiting++;

    /* Completed on the daemon's context, which is not always pushed. */
    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);
    clawt_agent_stop_async(run->agent, on_stop_run_exited, run);
    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    return TRUE;
}

/* clawt_daemon_stop(): what the stops above still had to do, done. */
static void
stops_land(ClawtDaemon *self)
{
    GMainContext *context = (self->main_context != NULL)
        ? self->main_context : g_main_context_default();
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    while (self->stops_waiting > 0 && g_get_monotonic_time() < deadline) {
        if (!g_main_context_iteration(context, FALSE))
            g_usleep(10 * 1000);
    }
}

/*
 * The stop that waits: for a caller with no loop of its own to serve --
 * a request made in-process, a test -- and for the reaping of an agent
 * that is part of something else.
 *
 * @machine: (out) (optional): given, the machine to stop is handed back
 * instead of being stopped here.
 */
static gboolean
stop_agent_internal(ClawtDaemon *self, const gchar *agent_id,
                    gboolean stop_machine, gboolean requeue,
                    ClawtComputer **machine)
{
    g_autofree gchar *id = g_strdup(agent_id);
    g_autoptr(StopRun) run = NULL;
    StopRun *under_way;
    gboolean was_running = FALSE;

    if (machine != NULL)
        *machine = NULL;

    /*
     * One is on its way already: seen through as far as the process,
     * whose exit is what the caller waits for, and left the rest.
     */
    under_way = stop_run_get(self, id);
    if (under_way != NULL) {
        GMainContext *context = (self->main_context != NULL)
            ? self->main_context : g_main_context_default();

        under_way->stop_machine |= stop_machine;
        under_way->requeue &= requeue;
        under_way->relaunch = FALSE;

        while ((under_way = stop_run_get(self, id)) != NULL &&
               !under_way->in_machine)
            g_main_context_iteration(context, TRUE);
        return TRUE;
    }

    run = stop_run_begin(self, id, stop_machine, requeue, &was_running);
    if (run == NULL)
        return was_running;

    clawt_agent_stop(run->agent);

    if (stop_run_exited(run)) {
        if (machine != NULL)
            *machine = g_steal_pointer(&run->computer);
        else
            stop_run_machine_here(run);
    }

    /* Unless one that answers later has begun meanwhile: it is its. */
    if (stop_run_get(self, id) == NULL)
        g_hash_table_remove(self->stopping, id);

    return TRUE;
}

gboolean
clawt_daemon_stop_underway(ClawtDaemon *self, const gchar *agent_id)
{
    StopRun *run;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    run = stop_run_get(self, agent_id);
    return run != NULL && !run->relaunch;
}

gboolean
clawt_daemon_stop_agent_then(ClawtDaemon             *self,
                             const gchar             *agent_id,
                             ClawtDaemonAgentStopped  func,
                             gpointer                 data,
                             GDestroyNotify           destroy)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    clawt_daemon_relaunch_call_off(self, agent_id);
    return stop_agent_async(self, agent_id, TRUE, TRUE, FALSE, func, data,
                            destroy);
}

gboolean
clawt_daemon_stop_agent_to_relaunch(ClawtDaemon             *self,
                                    const gchar             *agent_id,
                                    gboolean                 stop_machine,
                                    ClawtDaemonAgentStopped  func,
                                    gpointer                 data)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    return stop_agent_async(self, agent_id, stop_machine, TRUE, TRUE, func,
                            data, NULL);
}

gboolean
clawt_daemon_stop_agent(ClawtDaemon *self, const gchar *agent_id,
                        gboolean stop_machine)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    clawt_daemon_relaunch_call_off(self, agent_id);
    return stop_agent_internal(self, agent_id, stop_machine, TRUE, NULL);
}

static void stopped_for_good(ClawtDaemon *self, const gchar *agent_id,
                             const gchar *why);

static void
note_last_machine_down(ClawtDaemon *self, const GError *error, gpointer data)
{
    (void)self;

    if (error != NULL)
        g_warning("agent %s: its machine did not stop: %s",
                  (const gchar *)data, error->message);
}

gboolean
clawt_daemon_stop_agent_for_good(ClawtDaemon *self, const gchar *agent_id,
                                 gboolean stop_machine, const gchar *why)
{
    g_autoptr(ClawtComputer) machine = NULL;
    g_autofree gchar *owner = NULL;
    gboolean was_running;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(why != NULL, FALSE);

    owner = clawt_daemon_machine_owner(self, agent_id);

    clawt_daemon_relaunch_call_off(self, agent_id);
    was_running = stop_agent_internal(self, agent_id, stop_machine, FALSE,
                                      &machine);
    if (machine != NULL)
        /* Nobody waits for it: a shared machine whose last helper went. */
        clawt_daemon_computer_down_then(self, owner, machine, FALSE,
                                        note_last_machine_down,
                                        g_strdup(agent_id), g_free);
    stopped_for_good(self, agent_id, why);

    return was_running;
}

typedef struct {
    gchar                   *why;
    ClawtDaemonAgentStopped  func;
    gpointer                 data;
    GDestroyNotify           destroy;
} ForGood;

static void
for_good_free(gpointer data)
{
    ForGood *end = data;

    if (end->destroy != NULL)
        end->destroy(end->data);
    g_free(end->why);
    g_free(end);
}

static void
on_stopped_for_good(ClawtDaemon *self, const gchar *agent_id,
                    gboolean was_running, gpointer data)
{
    ForGood *end = data;

    if (self->running)
        stopped_for_good(self, agent_id, end->why);
    end->func(self, agent_id, was_running, end->data);
}

void
clawt_daemon_stop_agent_for_good_then(ClawtDaemon             *self,
                                      const gchar             *agent_id,
                                      const gchar             *why,
                                      ClawtDaemonAgentStopped  func,
                                      gpointer                 data,
                                      GDestroyNotify           destroy)
{
    ForGood *end;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(why != NULL && func != NULL);

    end = g_new0(ForGood, 1);
    end->why = g_strdup(why);
    end->func = func;
    end->data = data;
    end->destroy = destroy;

    clawt_daemon_relaunch_call_off(self, agent_id);
    stop_agent_async(self, agent_id, FALSE, FALSE, FALSE,
                     on_stopped_for_good, end, for_good_free);
}

/* What the tasks of an agent that is not coming back are told. */
static void
stopped_for_good(ClawtDaemon *self, const gchar *agent_id, const gchar *why)
{
    if (self->stop_requeued != NULL && self->tasks != NULL) {
        g_autoptr(GPtrArray) tasks = clawt_task_manager_list_involving(
            self->tasks, agent_id, FALSE);
        guint i;

        for (i = 0; tasks != NULL && i < tasks->len; i++)
            g_hash_table_remove(self->stop_requeued,
                clawt_task_get_id(g_ptr_array_index(tasks, i)));
    }

    if (self->gone_for_good == NULL)
        self->gone_for_good = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                    g_free, NULL);
    g_hash_table_add(self->gone_for_good, g_strdup(agent_id));

    clawt_daemon_tasks_agent_gone(self, agent_id, why);
}

/* ── Lifecycle ───────────────────────────────────────────────────── */

/*
 * Quitting from an idle rather than inline, so the reply to
 * control.shutdown reaches the client before the socket closes.  Without
 * it a clean shutdown looks to the client exactly like a crash.
 */
gboolean
clawt_daemon_quit_idle(gpointer user_data)
{
    clawt_daemon_quit(CLAWT_DAEMON(user_data));

    return G_SOURCE_REMOVE;
}

/* The same, for a stop that drains first (VENTURE #230). */
gboolean
clawt_daemon_request_stop_idle(gpointer user_data)
{
    clawt_daemon_request_stop(CLAWT_DAEMON(user_data), FALSE);

    return G_SOURCE_REMOVE;
}

/*
 * Drops every component, in reverse dependency order.
 *
 * The order matters: the servers hold callbacks into the managers, and
 * the managers hold references to the config.  Freeing the config first
 * would leave a live server calling into it.
 */

static void autostart_cancel(ClawtDaemon *self);
static void sweep_cancel(ClawtDaemon *self);
static void
release_components(ClawtDaemon *self)
{
    /*
     * Belt as well as braces.  clawt_daemon_stop() takes this down for a
     * daemon that ran; this catches one that was built and never did.
     */
    if (self->connector_refresh != NULL) {
        g_source_destroy(self->connector_refresh);
        g_clear_pointer(&self->connector_refresh, g_source_unref);
    }

    /* No import is under way now, so the next start looks for a cut one. */
    self->packs_recovered = FALSE;

    clawt_daemon_tasks_stop(self);

    autostart_cancel(self);
    sweep_cancel(self);
    clawt_daemon_usage_stop(self);

    /*
     * Recordings before anything else.
     *
     * A demonstration that is still running holds a token in a
     * compositor and has a red frame on somebody's screen; releasing
     * the daemon's other components first would leave the observer it
     * subscribes to gone while the recorder still holds a reference to
     * it.
     */
    clawt_daemon_teach_teardown(self);

    /* Scratch agents made for skill tests: stopped and their files gone. */
    clawt_daemon_skill_tests_teardown(self);

    /* A running rehearsal ends with its report; its copies go. */
    clawt_daemon_rehearsal_teardown(self);

    /*
     * The listener before anything it can reach.  A delivery dispatched
     * after the router and the agents are gone would find a half-built
     * daemon, and the ingress holds a pointer to this one.
     */
    clawt_daemon_grok_stop(self);
    /*
     * A start that failed had connected these already and never ran, so no
     * stop took them down: kept, the retry took the old bus's ids for its
     * own, heard no answer to a wait, and its stop disconnected handlers
     * the new bus never had (VENTURE #1002).
     */
    clawt_daemon_tasks_unwatch_waits(self);
    clawt_daemon_triggers_stop(self);
    clawt_daemon_venture_stop(self);
    /* allowance reads in flight answer into nothing once this is gone */
    clawt_daemon_provider_usage_stop(self);
    clawt_daemon_ephemeral_teardown(self);
    clawt_daemon_office_teardown(self);
    clawt_daemon_federation_teardown(self);

    /*
     * The routine tick and the pods for the same reason -- both start
     * work of their own accord.  These two, the notifier and the skill
     * library were cleared only in finalize, which runs once: an
     * embedded host that stopped and started the daemon in one process
     * leaked a generation of each per restart, and the ASAN gate found
     * them one member at a time -- first the automation, then behind it
     * the runner.  tools/clawt-release-drift.sh now compares what
     * start() assigns against what this function releases, so the next
     * member added to one and not the other fails the suite instead of
     * waiting for a sanitizer run.
     */
    if (self->routines != NULL)
        clawt_routine_runner_stop(self->routines);

    /*
     * The tools hold the runner unowned. Drop that before the runner
     * itself, while the tools object is still alive (it is released
     * further down). A call that arrived during teardown then sees no
     * runner rather than a freed one.
     */
    if (self->mcp_tools != NULL)
        clawt_mcp_tools_set_routine_runner(self->mcp_tools, NULL);

    g_clear_object(&self->routines);

    /*
     * Stopped before it is dropped: a request in flight holds a
     * reference to the checker and completes on this context, so
     * unreffing without cancelling leaves a callback to arrive after
     * the daemon has gone.
     */
    if (self->updates != NULL)
        clawt_update_check_stop(self->updates);

    g_clear_object(&self->updates);

    g_clear_object(&self->hold);

    if (self->automation != NULL)
        clawt_automation_stop(self->automation);

    g_clear_object(&self->automation);

    g_clear_object(&self->plugins);

    /*
     * Emptied, not freed: a stopped daemon can be started again, and a
     * NULL table would crash the first design after it.  It has to
     * happen before the config goes, because every pending designer
     * holds a reference to it.
     */
    if (self->drafts != NULL)
        g_hash_table_remove_all(self->drafts);

    /*
     * Idempotent, and repeated here because a daemon that was never
     * started -- a construction that failed, or a test that built one and
     * dropped it -- never reaches clawt_daemon_stop().
     */
    clawt_daemon_reply_parts_teardown(self);
    clawt_daemon_ack_teardown(self);
    clawt_daemon_turn_teardown(self);
    clawt_daemon_task_scope_teardown(self);
    clawt_daemon_sentinel_teardown(self);
    clawt_daemon_tree_teardown(self);
    clawt_daemon_crosstalk_teardown(self);
    clawt_daemon_handoff_teardown(self);
    clawt_daemon_sessions_teardown(self);
    clawt_daemon_session_dirs_teardown(self);
    clawt_daemon_reads_teardown(self);
    clawt_daemon_notices_teardown(self);
    clawt_daemon_untaken_teardown(self);
    clawt_daemon_provenance_teardown(self);
    clawt_daemon_stuck_teardown(self);
    clawt_daemon_wait_teardown(self);
    clawt_daemon_search_teardown(self);
    clawt_daemon_event_reads_teardown(self);
    clawt_daemon_media_teardown(self);
    clawt_daemon_inbox_teardown(self);
    clawt_daemon_policy_teardown(self);
    clawt_daemon_rebuild_teardown(self);
    clawt_daemon_matrix_verify_teardown(self);
    clawt_daemon_matrix_tools_teardown(self);
    clawt_daemon_idle_teardown(self);
    clawt_daemon_memory_review_teardown(self);
    clawt_daemon_browser_teardown(self);
    clawt_daemon_routine_starts_teardown(self);
    g_clear_pointer(&self->shared_computers, g_hash_table_unref);
    g_clear_pointer(&self->drive_leases, g_hash_table_unref);

    /*
     * The observer first, and before the context it attached its timers
     * to can go: a timer that outlives its main context is a source
     * dispatched against freed memory, and the symptom would be a crash
     * in the loop rather than anywhere near here.
     */
    if (self->observer != NULL)
        clawt_observer_stop_all(self->observer);

    g_clear_object(&self->observer);
    g_clear_object(&self->takeover);

    if (self->mcp_tools != NULL)
        clawt_mcp_tools_set_capture_funcs(self->mcp_tools, NULL, NULL, NULL,
                                          NULL);
    g_clear_object(&self->mcp_tools);

    /* After the tools, which hold it, and before the router it sends through. */
    g_clear_object(&self->incidents);
    g_clear_pointer(&self->agent_last_state, g_hash_table_unref);

    /*
     * After the tools, which hold a pointer to it -- the order
     * clawt_daemon_reload_skills() protects on every other path.
     */
    g_clear_object(&self->skills);

    clawt_daemon_view_stop(self);
    clawt_daemon_calls_stop(self);
    clawt_daemon_attachments_stop(self);
    g_clear_object(&self->ipc_server);
    g_clear_object(&self->devices);
    g_clear_object(&self->link_server);
    g_clear_object(&self->pod_bridge);
    g_clear_object(&self->router);
    g_clear_object(&self->notifier);
    g_clear_object(&self->secrets);
    g_clear_object(&self->guard);
    g_clear_pointer(&self->turn_replies, g_hash_table_unref);
    g_clear_object(&self->usage);
    g_clear_object(&self->task_sources);
    g_clear_object(&self->tasks);
    clawt_daemon_revisions_teardown(self);

    /* Before the store goes: the factory must not reach a freed daemon. */
    clawt_daemon_selinux_teardown(self);
    /*
     * Every queued write lands, and the store's thread lets go of all it
     * holds, before the store is let go of here (VENTURE #242).
     */
    if (self->task_store != NULL)
        clawt_task_store_flush(self->task_store);
    g_clear_object(&self->task_store);
    g_clear_pointer(&self->project_spend, g_hash_table_unref);
    g_clear_pointer(&self->project_spend_failed, g_hash_table_unref);
    /* A task held again after the stop let go of these. */
    g_clear_pointer(&self->release_deferred, g_hash_table_unref);
    clawt_daemon_project_drop_pending_spend(self);
    g_clear_pointer(&self->project_spend_reading, g_hash_table_unref);
    g_clear_pointer(&self->project_warned, g_hash_table_unref);
    g_clear_pointer(&self->agent_tokens, g_hash_table_unref);
    /* by_group does not own the holds.  Free it first. */
    g_clear_pointer(&self->best_of_budget_by_group, g_hash_table_unref);
    g_clear_pointer(&self->best_of_budget_holds, g_hash_table_unref);
    g_clear_object(&self->rooms);
    g_clear_object(&self->agents);
    clawt_daemon_egress_release(self);
    clawt_daemon_broker_release(self);
    clawt_daemon_mailserver_release(self);
    g_clear_object(&self->vm_images);
    g_clear_object(&self->exchange);
    g_clear_object(&self->decisions);
    g_clear_object(&self->skill_proposals);
    g_clear_object(&self->operator_profile);
	g_clear_object(&self->ack_provider);
	g_clear_object(&self->ack_provider_override);
	g_clear_pointer(&self->ack_provider_spec, g_free);
	g_clear_object(&self->review_provider);
	g_clear_object(&self->review_provider_override);
	g_clear_pointer(&self->review_provider_spec, g_free);
	g_clear_pointer(&self->review_running, g_free);
	g_clear_pointer(&self->review_errors, g_hash_table_unref);
	g_clear_pointer(&self->app_call_command, g_strfreev);
    g_clear_object(&self->summariser);
    g_clear_object(&self->transcripts);
    g_clear_object(&self->log);
    g_clear_object(&self->bus);
    g_clear_object(&self->config);

    g_clear_pointer(&self->state_dir, g_free);
    g_clear_pointer(&self->link_socket, g_free);
    g_clear_pointer(&self->attachment_dir, g_free);
}

static void
on_models_ready(const gchar *provider_id, GStrv models, gpointer user_data)
{
    ClawtDaemon *self = user_data;

    if (self->model_cache == NULL || models == NULL || models[0] == NULL)
        return;

    g_hash_table_insert(self->model_cache, g_strdup(provider_id),
                        g_strdupv(models));
}

/*
 * Asks every provider that can be asked, without waiting for any.
 *
 * Answers land in the cache as they arrive; a request made in the
 * meantime is served from the built-in table rather than blocked.
 */
void
clawt_daemon_warm_model_cache(ClawtDaemon *self)
{
    const ClawtProviderInfo *catalog;
    gsize n_providers = 0;
    gsize i;

    catalog = clawt_model_catalog_get(&n_providers);
    self->model_cache_at = g_get_monotonic_time();

    for (i = 0; i < n_providers; i++) {
        if (!catalog[i].tools)
            continue;

        clawt_model_catalog_fetch_models_async(catalog[i].id,
                                                on_models_ready, self);
    }
}

/*
 * Shared by the periodic path below and by `connector.registry_refresh`
 * in daemon-connector.c: whichever one finished must drop the cached
 * catalogue and clear the in-flight flag, or the other could never run
 * again and a freshly imported entry would wait for a reload to appear.
 */
void
clawt_daemon_registry_refresh_landed(ClawtDaemon *self)
{
    self->registry_refreshing = FALSE;
    g_clear_pointer(&self->connector_catalog, g_ptr_array_unref);
}

static void
on_registry_swept(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    g_autoptr(GError) error = NULL;
    guint imported = 0;

    if (!clawt_connector_registry_refresh_finish(result, &imported, &error)) {
        clawt_daemon_registry_refresh_landed(self);
        g_warning("connector registry: periodic refresh failed: %s",
                  error->message);
        return;
    }

    clawt_daemon_registry_refresh_landed(self);
    g_message("connector registry: refreshed, %u entr%s cached", imported,
              (imported == 1) ? "y" : "ies");
}

/*
 * Refreshes the imported registry when it is due, never sooner.
 *
 * The cache's own `fetched_at` is the one clock consulted -- not a
 * daemon-side timestamp -- because a daemon that restarted an hour ago
 * must not treat that restart as a fresh refresh and wait a whole
 * `registry_refresh_hours` again for no reason.
 */
static void
sweep_connector_registry(ClawtDaemon *self)
{
    gint64 fetched_at = 0;
    gint64 refresh_hours;
    g_autofree gchar *cache_path = NULL;
    g_autoptr(GPtrArray) probe = NULL;

    if (self->registry_refreshing)
        return;

    if (!clawt_config_get_boolean(self->config, "connectors.registry_enabled"))
        return;

    cache_path = clawt_connector_registry_cache_path(self->state_dir);
    probe = clawt_connector_registry_cache_load(cache_path, &fetched_at);

    refresh_hours = clawt_config_get_int(self->config,
                                         "connectors.registry_refresh_hours");

    if (refresh_hours <= 0)
        refresh_hours = 24;

    if (fetched_at != 0 &&
        g_get_real_time() / G_USEC_PER_SEC - fetched_at <
            refresh_hours * 3600)
        return;

    self->registry_refreshing = TRUE;
    clawt_connector_registry_refresh_async(
        clawt_config_get_string(self->config, "connectors.registry_url"),
        cache_path, NULL, on_registry_swept, self);
}

/*
 * `connector.registry_refresh`'s own completion -- the explicit, waited
 * for path, as distinct from the periodic one above.  Both call
 * clawt_daemon_registry_refresh_landed() so a person pressing the button
 * and the sweep timer firing a moment later cannot leave the fleet
 * believing an import is still running when it is not.
 */
void
clawt_daemon_on_registry_refresh_requested(GObject *source, GAsyncResult *result,
                                           gpointer user_data)
{
    RegistryRefreshJob *job = user_data;
    g_autoptr(GError) error = NULL;
    guint imported = 0;
    gboolean ok;

    ok = clawt_connector_registry_refresh_finish(result, &imported, &error);
    clawt_daemon_registry_refresh_landed(job->daemon);

    if (job->pending != NULL) {
        if (!ok) {
            clawt_ipc_pending_respond(
                job->pending,
                clawt_ipc_error_new(
                    clawt_ipc_pending_get_request(job->pending),
                    CLAWT_ERROR_FAILED, error->message));
        } else {
            g_autoptr(JsonBuilder) builder = json_builder_new();

            json_builder_begin_object(builder);
            json_builder_set_member_name(builder, "imported");
            json_builder_add_int_value(builder, imported);
            json_builder_end_object(builder);

            clawt_ipc_pending_respond(
                job->pending,
                clawt_ipc_response_new(
                    clawt_ipc_pending_get_request(job->pending),
                    json_builder_get_root(builder)));
        }
    }

    g_free(job);
}

/* The exchange's periodic sweep is back from its worker. */
static void
on_exchange_swept(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ClawtDaemon *self = user_data;
    guint removed = clawt_exchange_sweep_finish(CLAWT_EXCHANGE(source),
                                                result, NULL);

    self->exchange_sweep_running = FALSE;

    /*
     * Said out loud, as clawt_exchange_prepare() already does on its
     * own path. Files disappearing from a shared directory on a timer
     * nobody triggered is how a cap gets reported as data loss.
     */
    if (removed > 0)
        g_message("exchange: removed %u entr%s on the periodic sweep to "
                  "stay under defaults.exchange_max_bytes",
                  removed, (removed == 1) ? "y" : "ies");

    g_object_unref(self);
}

void
clawt_daemon_sweep(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /* Tasks whose agent stayed stopped too long fail (VENTURE #219). */
    clawt_daemon_stopped_tasks_expire(self, g_get_real_time() / G_USEC_PER_SEC);
    clawt_daemon_missing_check(self, g_get_real_time() / G_USEC_PER_SEC, FALSE);

    /*
     * Ahead of the router check: a paired device's idle window has
     * nothing to do with whether any agent has a mailbox.
     */
    clawt_daemon_devices_sweep(self);

    if (self->router == NULL)
        return;

    clawt_mailbox_router_sweep(self->router);
    clawt_event_log_sweep(self->log);

    /*
     * And any incident report the router refused last time -- a daily
     * cap that has since rolled over, a guard that has cooled.  A busy
     * recipient's reports go at its turn's end, not here.
     */
    if (self->incidents != NULL)
        clawt_incident_desk_flush(self->incidents, NULL);
    sweep_connector_registry(self);

    /*
     * And the exchange, which until now had no periodic writer at all.
     *
     * clawt_exchange_prepare() applies the cap, which covers an agent
     * starting and a file put through the daemon -- but not the case the
     * exchange exists for: a file written through the mount from *inside*
     * a computer, by an agent's own shell, which the daemon never sees.
     * A long-running fleet doing that grew past defaults.exchange_max_bytes
     * and stayed there until somebody happened to restart an agent.
     *
     * 0 for the age, so this is the size cap and nothing else. Deleting a
     * file for being old is a policy nobody has asked for and there is no
     * key to ask for it with; deleting one to stay under a limit somebody
     * set is the limit doing its job.
     *
     * Skipped outright when the cap is off, because the sweep walks the
     * whole exchange to find out it has nothing to do -- and "0 disables
     * the limit" should mean the daemon stops looking, not that it looks
     * and always answers no.
     */
    /*
     * On a worker (VENTURE #212): the walk reads every directory of the
     * exchange, which on a loaded disk held the loop.  One at a time.
     */
    if (self->exchange != NULL && !self->exchange_sweep_running &&
        clawt_config_get_int(self->config, "defaults.exchange_max_bytes") > 0) {
        self->exchange_sweep_running = TRUE;
        clawt_exchange_sweep_async(self->exchange, 0, NULL,
                                   on_exchange_swept, g_object_ref(self));
    }
}

static gboolean
on_sweep(gpointer user_data)
{
    clawt_daemon_sweep(user_data);

    return G_SOURCE_CONTINUE;
}

/* ── Connectors ──────────────────────────────────────────────────── */

/* Saves repeating the two-line dance for every optional string field. */
void
clawt_daemon_add_string_member(JsonBuilder *builder, const gchar *name,
                               const gchar *value)
{
    json_builder_set_member_name(builder, name);
    json_builder_add_string_value(builder, value);
}

static void
connector_flow_free(ConnectorFlow *flow)
{
    if (flow == NULL)
        return;

    /*
     * A waiter still deferred on a flow that goes -- the sweep, a stop --
     * is let go: its pending holds the client, and was leaked.  A NULL
     * answer frees it without reading the server, which may be gone.
     */
    if (flow->waiter != NULL)
        clawt_ipc_pending_respond(g_steal_pointer(&flow->waiter), NULL);

    g_free(flow->id);
    g_free(flow->name);
    g_free(flow->token_url);
    g_free(flow->client_id);
    g_free(flow->client_secret);
    g_free(flow->verifier);
    g_free(flow->redirect_uri);
    g_free(flow->resource);
    g_free(flow->message);
    g_free(flow->server);
    g_free(flow->secret_ref);
    if (flow->poll_cancel != NULL) {
        /* nobody is left to ask the provider for */
        g_cancellable_cancel(flow->poll_cancel);
        g_object_unref(flow->poll_cancel);
    }
    if (flow->redirect_cancel != NULL) {
        /* the port goes with the flow; the wait reports to nobody */
        g_cancellable_cancel(flow->redirect_cancel);
        g_object_unref(flow->redirect_cancel);
    }
    g_free(flow);
}

ConnectorRedirectRef *
clawt_daemon_connector_redirect_ref_new(ClawtDaemon *self, const gchar *flow_id)
{
    ConnectorRedirectRef *ref = g_new0(ConnectorRedirectRef, 1);

    g_weak_ref_init(&ref->daemon, self);
    ref->flow_id = g_strdup(flow_id);
    return ref;
}

static void
connector_redirect_ref_free(ConnectorRedirectRef *ref)
{
    g_weak_ref_clear(&ref->daemon);
    g_free(ref->flow_id);
    g_free(ref);
}

/*
 * Every sign-in listens on the one redirect port, so only one can wait
 * at a time.  A person who asks again has given up on the earlier link:
 * its wait is cancelled, which closes the port before this returns.
 */
void
clawt_daemon_connector_cancel_redirects(ClawtDaemon *self, const gchar *except_id)
{
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init(&iter, self->connector_flows);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        ConnectorFlow *flow = value;

        if (flow->redirect_cancel != NULL && !flow->settled &&
            g_strcmp0(flow->id, except_id) != 0)
            g_cancellable_cancel(flow->redirect_cancel);
    }
}

/*
 * Read once and kept, because it is read on paths a person is waiting
 * on -- opening the connector list re-reads every file in connectors.d
 * otherwise.  Dropped on reload, so editing a connector file and
 * reloading the daemon picks it up.
 */
GPtrArray *
clawt_daemon_catalog(ClawtDaemon *self)
{
    if (self->connector_catalog == NULL) {
        g_autofree gchar *dir =
            clawt_config_get_path_value(self->config, "connectors.dir");

        self->connector_catalog = clawt_connector_catalog_load(dir, NULL);

        /*
         * A pure local file read -- never the network -- so this is
         * safe on the same lazy path the overlay directory already
         * uses.  Gated on the flag as well as on there being a cache: a
         * fleet that has since turned the registry off should not keep
         * showing entries from when it was on, and clawt_daemon_reload()
         * already drops this cache whenever connectors.* changes.
         */
        if (clawt_config_get_boolean(self->config,
                                     "connectors.registry_enabled")) {
            g_autofree gchar *cache_path =
                clawt_connector_registry_cache_path(self->state_dir);
            g_autoptr(GPtrArray) imported =
                clawt_connector_registry_cache_load(cache_path, NULL);

            clawt_connector_catalog_merge_registry(self->connector_catalog,
                                                   imported);
        }
    }

    return self->connector_catalog;
}

/*
 * The integration instance and its catalogue entry together, which is
 * what every connector operation needs and neither half is any use
 * without.
 */
ClawtIntegrationBinding *
clawt_daemon_connector_binding(ClawtDaemon               *self,
                               const gchar               *name,
                               const ClawtConnectorInfo **out_info,
                               GError                   **error)
{
    ClawtIntegrationConfig *instance = (name != NULL)
        ? clawt_config_get_integration(self->config, name) : NULL;
    const ClawtIntegrationInfo *info;
    const ClawtConnectorInfo *connector;
    const gchar *provider;

    if (instance == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "there is no integration called that");
        return NULL;
    }

    info = clawt_integration_find(
        clawt_integration_config_get_type_id(instance));

    if (info == NULL || g_strcmp0(info->id, "connector") != 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "that integration is not a connector");
        return NULL;
    }

    provider = clawt_integration_config_get_string(instance, NULL, "provider");
    connector = clawt_connector_catalog_find(clawt_daemon_catalog(self),
                                             provider);

    if (connector == NULL) {
        g_autofree gchar *dir =
            clawt_config_get_path_value(self->config, "connectors.dir");

        /*
         * Names the directory as well as the provider.  The fix is
         * almost always a file that adds it, and somebody who has never
         * needed one has no reason to know where it goes.
         */
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "no connector called '%s'; add one in %s or pick from "
                    "`clawtilla connector catalog`",
                    provider != NULL ? provider : "(unset)", dir);
        return NULL;
    }

    if (out_info != NULL)
        *out_info = connector;

    return clawt_integration_binding_for_instance(instance, info, NULL);
}

/*
 * A client secret is a secret reference like any other, so it is
 * resolved rather than read: somebody who put theirs in `pass` should
 * not have to make an exception for this one field.
 */
ClawtSecretRef *
clawt_daemon_connector_secret_ref(ClawtIntegrationBinding *binding)
{
    if (clawt_integration_binding_get_string(binding, "client_id") == NULL)
        return NULL;

    return clawt_integration_binding_get_secret(binding, "client_secret");
}

/*
 * One that is named and cannot be had is a refusal.  It was taken for a
 * client with no secret, so a person signed in at the provider and was
 * turned away at the last step, for a reason that named neither.
 */
gboolean
clawt_daemon_connector_client_secret(ClawtDaemon              *self,
                                     ClawtIntegrationBinding  *binding,
                                     gchar                   **out_secret,
                                     GError                  **error)
{
    g_autoptr(ClawtSecretRef) ref = clawt_daemon_connector_secret_ref(binding);
    g_autofree gchar *used_by = NULL;

    *out_secret = NULL;

    if (ref == NULL)
        return TRUE;

    used_by = g_strdup_printf("connector '%s'",
                              clawt_integration_binding_get_name(binding));
    *out_secret = clawt_daemon_secret_read(self, ref, used_by, error);

    if (*out_secret != NULL)
        return TRUE;

    g_prefix_error(error, "its client_secret could not be resolved: ");
    return FALSE;
}

/*
 * Where a connector's tool server is, when it is reached by URL.
 *
 * The same rule clawt_connector_plan_new() applies -- the integration's
 * own `command` or `url` wins over the catalogue -- so the server the
 * daemon discovers a sign-in for is the server the relay dials.
 */
gchar *
clawt_daemon_connector_remote_url(ClawtIntegrationBinding  *binding,
                                  const ClawtConnectorInfo *connector)
{
    const gchar *command = clawt_integration_binding_get_string(binding,
                                                                "command");
    const gchar *url = clawt_integration_binding_get_string(binding, "url");

    if (command != NULL)
        return NULL;

    if (url == NULL) {
        if (connector->server_command != NULL)
            return NULL;

        url = connector->server_url;
    }

    if (url == NULL)
        return NULL;

    return clawt_connector_resolve_url(
        connector, url,
        clawt_integration_binding_get_string(binding, "instance"));
}

gchar *
clawt_daemon_connector_auth_path(ClawtDaemon *self, const gchar *name)
{
    g_autofree gchar *secrets_dir =
        clawt_config_get_path_value(self->config, "secrets.dir");

    return clawt_mcp_auth_path(secrets_dir, name);
}

/*
 * Where a credential is renewed and revoked, and as whom.
 *
 * One function, because renewal happens in two places (the timer and
 * `connector.refresh`) and revocation in a third, and a discovered
 * connector keeps its endpoints in its auth file rather than in the
 * catalogue: three readers of the catalogue alone would be three
 * connectors that sign in perfectly and then never renew.
 *
 * Endpoints the catalogue names by hand win, as they do for signing in.
 * A client id from the configuration wins over a registered one, and
 * takes its own secret with it -- a configured id with a registered
 * secret would be somebody else's secret.
 *
 * %FALSE with @error when the client secret is named and cannot be had;
 * a token URL or a client id that is missing is left for the caller to
 * see.  @out_client_secret may be %NULL for a caller that has something
 * to do before it asks for it (`connector.revoke`).
 */
gboolean
clawt_daemon_connector_endpoints(ClawtDaemon               *self,
                                 ClawtIntegrationBinding   *binding,
                                 const ClawtConnectorInfo  *connector,
                                 gchar                    **out_token_url,
                                 gchar                    **out_client_id,
                                 gchar                    **out_client_secret,
                                 gchar                    **out_resource,
                                 gchar                    **out_revoke_url,
                                 gboolean                  *out_basic,
                                 GError                   **error)
{
    const gchar *instance = clawt_integration_binding_get_string(binding,
                                                                 "instance");
    const gchar *client_id = clawt_integration_binding_get_string(binding,
                                                                  "client_id");
    g_autoptr(ClawtMcpAuthMetadata) metadata = NULL;
    g_autoptr(ClawtMcpAuthClient) registered = NULL;
    g_autofree gchar *path = NULL;

    *out_token_url = NULL;
    *out_client_id = NULL;
    if (out_client_secret != NULL)
        *out_client_secret = NULL;
    *out_resource = NULL;
    *out_revoke_url = NULL;
    *out_basic = FALSE;

    if (connector->auth_url != NULL && connector->token_url != NULL) {
        *out_token_url = clawt_connector_resolve_url(connector,
                                                     connector->token_url,
                                                     instance);
        *out_revoke_url = clawt_connector_resolve_url(connector,
                                                      connector->revoke_url,
                                                      instance);
        *out_client_id = g_strdup(client_id);
        return out_client_secret == NULL ||
               clawt_daemon_connector_client_secret(self, binding,
                                                    out_client_secret, error);
    }

    path = clawt_daemon_connector_auth_path(
        self, clawt_integration_binding_get_name(binding));

    if (!clawt_mcp_auth_load(path, &metadata, &registered, NULL) ||
        metadata == NULL) {
        /* A catalogue with only a token endpoint still renews from it. */
        *out_token_url = clawt_connector_resolve_url(connector,
                                                     connector->token_url,
                                                     instance);
        *out_revoke_url = clawt_connector_resolve_url(connector,
                                                      connector->revoke_url,
                                                      instance);
        *out_client_id = g_strdup(client_id);
        return out_client_secret == NULL ||
               clawt_daemon_connector_client_secret(self, binding,
                                                    out_client_secret, error);
    }

    *out_token_url = g_strdup(metadata->token_endpoint);
    *out_revoke_url = g_strdup(metadata->revocation_endpoint);
    *out_resource = g_strdup(metadata->resource);

    if (client_id != NULL) {
        *out_client_id = g_strdup(client_id);
        if (out_client_secret != NULL &&
            !clawt_daemon_connector_client_secret(self, binding,
                                                  out_client_secret, error))
            return FALSE;
    } else if (registered != NULL) {
        *out_client_id = g_strdup(registered->client_id);
        if (out_client_secret != NULL)
            *out_client_secret = g_strdup(registered->client_secret);
    }

    /*
     * HTTP Basic only with a secret to send: a public client has none,
     * and Basic with an empty password is a different client.  A caller
     * that reads the secret itself applies that half itself.
     */
    *out_basic = (out_client_secret == NULL || *out_client_secret != NULL) &&
                 clawt_mcp_auth_uses_basic(metadata,
                                           client_id != NULL ? NULL
                                                             : registered);

    return TRUE;
}

static ClawtIntegrationBinding *
connector_instance_binding(ClawtIntegrationConfig *instance)
{
    const ClawtIntegrationInfo *info = clawt_integration_find("connector");

    return clawt_integration_binding_for_instance(instance, info, NULL);
}

gchar *
clawt_daemon_connector_server(ClawtIntegrationConfig *instance)
{
    g_autoptr(ClawtIntegrationBinding) binding =
        connector_instance_binding(instance);

    return clawt_connector_server_id(binding);
}

ClawtOauthToken *
clawt_daemon_connector_token(ClawtDaemon *self,
                             ClawtIntegrationConfig *instance, GError **error)
{
    g_autoptr(ClawtIntegrationBinding) binding =
        connector_instance_binding(instance);
    g_autofree gchar *secrets_dir =
        clawt_config_get_path_value(self->config, "secrets.dir");

    return clawt_connector_load_token(binding, secrets_dir, error);
}

/*
 * Writes the credential and remembers where it went.
 *
 * The path goes in the config; the value never does.  What is
 * deliberately *not* written back is the granted scope list -- it lives
 * in the token file, and copying it over `scopes:` would quietly rewrite
 * what the person asked for into what they were given, so re-connecting
 * later would ask for less each time.
 */
gboolean
clawt_daemon_store_connector_token(ClawtDaemon      *self,
                                   const gchar      *name,
                                   ClawtOauthToken  *token,
                                   GError          **error)
{
    g_autofree gchar *secrets_dir =
        clawt_config_get_path_value(self->config, "secrets.dir");
    g_autofree gchar *path = clawt_connector_token_path(secrets_dir, name);
    g_autofree gchar *dir = clawt_connector_token_dir(secrets_dir, name);
    g_autofree gchar *legacy =
        clawt_connector_legacy_token_path(secrets_dir, name);
    g_autofree gchar *server = NULL;
    ClawtIntegrationConfig *instance =
        clawt_config_get_integration(self->config, name);

    if (instance == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "the integration went away while connecting");
        return FALSE;
    }

    /*
     * Whose credential it is goes in the file with it.  A token asked of
     * one server while the connector was moved to another is thrown
     * away: stored, it would be presented to a server it was not for.
     */
    server = clawt_daemon_connector_server(instance);

    if (token->server == NULL) {
        token->server = g_steal_pointer(&server);
    } else if (g_strcmp0(token->server, server) != 0) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_AUTH,
                            "the connector was pointed at a different server "
                            "meanwhile; connect it again");
        return FALSE;
    }

    if (!clawt_ensure_dir(secrets_dir, 0700, error) ||
        !clawt_ensure_dir(dir, 0700, error))
        return FALSE;

    if (!clawt_oauth_token_save(token, path, error))
        return FALSE;

    /*
     * Whatever 401 asked for a credential has its answer, whichever door
     * it came through -- a sign-in, a pasted key, a renewal.
     */
    g_hash_table_remove(self->connector_sign_in_wanted, name);

    /*
     * A copy in the old flat layout is now a stale credential nobody
     * reads: removed rather than left for a later search to find.
     */
    if (g_file_test(legacy, G_FILE_TEST_EXISTS))
        g_unlink(legacy);

    clawt_integration_config_set_string(instance, NULL, "token_file", path);

    if (!clawt_config_save(self->config, error))
        return FALSE;

    /* Reloaded once the save lands (VENTURE #249). */
    return clawt_daemon_reload_after_save(self, NULL, NULL, NULL, error);
}

/*
 * Answers whoever is waiting, or remembers the answer for whoever asks
 * next.  A client may call `await` before or after the flow finishes and
 * must get the same answer either way -- a person who walked away and
 * came back should not find that the result was delivered to nobody.
 */
static void
connector_flow_settle(ConnectorFlow *flow, gboolean ok, const gchar *message)
{
    flow->settled = TRUE;
    flow->ok = ok;
    flow->settled_at = g_get_real_time() / G_USEC_PER_SEC;

    g_free(flow->message);
    flow->message = g_strdup(message);

    if (flow->waiter == NULL)
        return;

    if (ok) {
        g_autoptr(JsonBuilder) builder = json_builder_new();

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "connected");
        json_builder_add_boolean_value(builder, TRUE);
        json_builder_set_member_name(builder, "name");
        json_builder_add_string_value(builder, flow->name);
        json_builder_end_object(builder);

        clawt_ipc_pending_respond(
            flow->waiter,
            clawt_ipc_response_new(clawt_ipc_pending_get_request(flow->waiter),
                                   json_builder_get_root(builder)));
    } else {
        clawt_ipc_pending_respond(
            flow->waiter,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(flow->waiter),
                                CLAWT_ERROR_AUTH,
                                message != NULL ? message
                                                : "the flow did not complete"));
    }

    flow->waiter = NULL;

    g_hash_table_remove(flow->daemon->connector_flows, flow->id);
}

static void
connector_flow_finish_token(ConnectorFlow *flow, ClawtOauthToken *token)
{
    g_autoptr(GError) error = NULL;

    g_free(token->server);
    token->server = g_strdup(flow->server);

    if (!clawt_daemon_store_connector_token(flow->daemon, flow->name, token,
                                            &error)) {
        connector_flow_settle(flow, FALSE, error->message);
        return;
    }

    clawt_event_bus_emit(flow->daemon->bus, "integration.changed", flow->name);
    connector_flow_settle(flow, TRUE, NULL);
}

/*
 * Deletes the credential and forgets where it was.
 *
 * Both halves, and in that order: a config still naming a token_file
 * that is gone reads as connected right up until something tries to use
 * it.
 */
gboolean
clawt_daemon_forget_connector_token(ClawtDaemon *self, const gchar *name,
                                    GError **error)
{
    ClawtIntegrationConfig *instance =
        clawt_config_get_integration(self->config, name);
    const gchar *token_file;

    if (instance == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                            "there is no integration called that");
        return FALSE;
    }

    token_file = clawt_integration_config_get_string(instance, NULL,
                                                     "token_file");

    if (token_file != NULL)
        g_unlink(token_file);

    /*
     * And the daemon's own file, which a confined relay prefers over the
     * configuration its box started with.  The directory stays: it is
     * bound into every running box that holds this connector, and one
     * made again by a later connect would be a different directory from
     * the one those boxes see.
     */
    {
        g_autofree gchar *secrets_dir =
            clawt_config_get_path_value(self->config, "secrets.dir");
        g_autofree gchar *own = clawt_connector_token_path(secrets_dir, name);

        if (g_strcmp0(own, token_file) != 0)
            g_unlink(own);
    }

    clawt_integration_config_set_string(instance, NULL, "token_file", NULL);
    g_hash_table_remove(self->connector_sign_in_wanted, name);

    if (!clawt_config_save(self->config, error))
        return FALSE;

    /* Reloaded once the save lands (VENTURE #249). */
    return clawt_daemon_reload_after_save(self, NULL, NULL, NULL, error);
}

void
clawt_daemon_on_connector_revoked(GObject *source, GAsyncResult *result,
                                  gpointer user_data)
{
    RevokeJob *job = user_data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GError) error = NULL;
    gboolean told = clawt_oauth_revoke_finish(result, &error);

    /*
     * Not an error either way.  The credential is already gone from
     * here, which is what was asked for; whether the provider was
     * reachable is a separate fact and is reported as one.
     */
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "forgotten");
    json_builder_add_boolean_value(builder, TRUE);
    json_builder_set_member_name(builder, "told_provider");
    json_builder_add_boolean_value(builder, told);

    if (!told)
        clawt_daemon_add_string_member(builder, "note", error->message);

    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        job->pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(job->pending),
                               json_builder_get_root(builder)));

    clawt_oauth_token_free(job->token);
    if (job->client_secret != NULL)
        memset(job->client_secret, 0, strlen(job->client_secret));
    g_free(job->client_secret);
    clawt_secret_ref_free(job->secret_ref);
    g_free(job->revoke_url);
    g_free(job->client_id);
    g_free(job->name);
    g_free(job);
}

/*
 * The flow a poll or an exchange answers for, looked up again by id: the
 * callbacks held the flow itself, which the sweep, a failed begin or the
 * daemon's stop can free while a device poll runs for minutes -- a use
 * after free when the answer came (VENTURE #828).  NULL once it is gone.
 */
static ConnectorFlow *
connector_flow_of(ConnectorRedirectRef *ref, ClawtDaemon **out_self)
{
    ClawtDaemon *self = g_weak_ref_get(&ref->daemon);
    ConnectorFlow *flow = NULL;

    if (self != NULL && self->connector_flows != NULL)
        flow = g_hash_table_lookup(self->connector_flows, ref->flow_id);
    *out_self = self;
    return flow;
}

static void
on_connector_polled(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ConnectorRedirectRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = NULL;
    ConnectorFlow *flow = connector_flow_of(ref, &self);
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(GError) error = NULL;

    token = clawt_oauth_device_poll_finish(result, &error);
    connector_redirect_ref_free(ref);

    /* gone, or ended by a reload and waiting to be told so */
    if (flow == NULL || flow->settled)
        return;

    if (token == NULL) {
        connector_flow_settle(flow, FALSE, error->message);
        return;
    }

    connector_flow_finish_token(flow, token);
}

static void
on_connector_exchanged(GObject *source, GAsyncResult *result,
                       gpointer user_data)
{
    ConnectorRedirectRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = NULL;
    ConnectorFlow *flow = connector_flow_of(ref, &self);
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(GError) error = NULL;

    token = clawt_oauth_exchange_finish(result, &error);
    connector_redirect_ref_free(ref);

    if (flow == NULL)
        return;

    if (token == NULL) {
        connector_flow_settle(flow, FALSE, error->message);
        return;
    }

    connector_flow_finish_token(flow, token);
}

void
clawt_daemon_on_connector_redirected(GObject *source, GAsyncResult *result,
                                     gpointer user_data)
{
    ConnectorRedirectRef *ref = user_data;
    g_autoptr(ClawtDaemon) self = g_weak_ref_get(&ref->daemon);
    ConnectorFlow *flow = NULL;
    g_autofree gchar *code = NULL;
    g_autoptr(GError) error = NULL;

    code = clawt_oauth_await_redirect_finish(result, &error);
    if (self != NULL)
        flow = g_hash_table_lookup(self->connector_flows, ref->flow_id);
    connector_redirect_ref_free(ref);

    /* the flow went with its daemon, or was dropped: nobody to tell */
    if (flow == NULL)
        return;
    g_clear_object(&flow->redirect_cancel);

    if (code == NULL) {
        connector_flow_settle(flow, FALSE,
                              g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)
                              ? "replaced by a newer sign-in: only the newest link works"
                              : error->message);
        return;
    }

    clawt_oauth_exchange_async(flow->token_url, flow->client_id,
                               flow->client_secret, code, flow->redirect_uri,
                               flow->verifier, flow->resource,
                               flow->basic_auth, NULL,
                               on_connector_exchanged,
                               clawt_daemon_connector_redirect_ref_new(
                                   self, flow->id));
}

/*
 * Answers the client with the code, then starts polling.
 *
 * The device code is deliberately absent from the reply.  It is the
 * secret half of the pair -- it authorises the exchange -- and the user
 * code is the half meant to be read aloud.  Sending both would put a
 * live credential in every client's memory and in anybody's scrollback.
 */
void
clawt_daemon_on_connector_begun(GObject *source, GAsyncResult *result,
                                gpointer user_data)
{
    BeginWait *begin = user_data;
    ConnectorFlow *flow = begin->flow;
    g_autoptr(ClawtDeviceCode) code = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(GError) error = NULL;

    code = clawt_oauth_device_begin_finish(result, &error);

    if (code == NULL) {
        clawt_ipc_pending_respond(
            begin->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(begin->pending),
                                CLAWT_ERROR_AUTH, error->message));

        g_hash_table_remove(flow->daemon->connector_flows, flow->id);
        g_free(begin);
        return;
    }

    /* A reload took it away while the provider was making the code. */
    if (flow->settled) {
        clawt_ipc_pending_respond(
            begin->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(begin->pending),
                                CLAWT_ERROR_AUTH, flow->message));
        g_hash_table_remove(flow->daemon->connector_flows, flow->id);
        g_free(begin);
        return;
    }

    json_builder_begin_object(builder);
    clawt_daemon_add_string_member(builder, "flow", flow->id);
    clawt_daemon_add_string_member(builder, "method", "device");
    clawt_daemon_add_string_member(builder, "user_code", code->user_code);
    clawt_daemon_add_string_member(builder, "verification_uri",
                                   code->verification_uri);
    clawt_daemon_add_string_member(builder, "verification_uri_complete",
                                   code->verification_uri_complete);
    json_builder_set_member_name(builder, "expires_at");
    json_builder_add_int_value(builder, code->expires_at);
    json_builder_set_member_name(builder, "interval");
    json_builder_add_int_value(builder, code->interval);
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        begin->pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(begin->pending),
                               json_builder_get_root(builder)));

    g_free(begin);

    clawt_oauth_device_poll_async(flow->token_url, flow->client_id,
                                  flow->client_secret, code,
                                  flow->poll_cancel, on_connector_polled,
                                  clawt_daemon_connector_redirect_ref_new(
                                      flow->daemon, flow->id));
}

/*
 * Ends a device sign-in.  Kept for whoever asks after it, as one that
 * ended by itself is; no poll follows.
 */
static void
connector_flow_end(ConnectorFlow *flow, const gchar *why)
{
    g_cancellable_cancel(flow->poll_cancel);
    connector_flow_settle(flow, FALSE, why);
}

/*
 * Why the configuration no longer wants @flow, or %NULL while it does.
 * @out_ref is its client secret, when it has one.
 */
static const gchar *
connector_flow_unwanted(ConnectorFlow *flow, ClawtSecretRef **out_ref)
{
    const ClawtConnectorInfo *connector = NULL;
    g_autoptr(ClawtIntegrationBinding) binding =
        clawt_daemon_connector_binding(flow->daemon, flow->name, &connector,
                                       NULL);
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *described = NULL;

    if (binding == NULL)
        return "this connector was removed while the sign-in was under way";

    ref = clawt_daemon_connector_secret_ref(binding);
    described = ref != NULL ? clawt_secret_ref_describe(ref) : NULL;

    if (g_strcmp0(clawt_integration_binding_get_string(binding, "client_id"),
                  flow->client_id) != 0 ||
        g_strcmp0(described, flow->secret_ref) != 0)
        return "this connector's client_id or client_secret was changed "
               "while the sign-in was under way; start it again";

    *out_ref = g_steal_pointer(&ref);
    return NULL;
}

/* The client secret of a sign-in under way has been read again. */
static void
on_flow_secret(ClawtDaemon *self, gboolean stopped, gpointer data)
{
    g_autofree gchar *id = data;
    ConnectorFlow *flow = !stopped && self->connector_flows != NULL
        ? g_hash_table_lookup(self->connector_flows, id) : NULL;
    g_autoptr(ClawtSecretRef) ref = NULL;
    g_autofree gchar *used_by = NULL;
    g_autofree gchar *secret = NULL;
    const gchar *why;

    if (flow == NULL || flow->settled)
        return;

    why = connector_flow_unwanted(flow, &ref);

    if (why == NULL && ref != NULL) {
        used_by = g_strdup_printf("connector '%s'", flow->name);
        secret = clawt_daemon_secret_read(self, ref, used_by, NULL);

        if (secret != NULL)
            memset(secret, 0, strlen(secret));
        else
            why = "this connector's client_secret was taken away while the "
                  "sign-in was under way";
    }

    if (why != NULL)
        connector_flow_end(flow, why);
}

/*
 * A device sign-in polls for as long as its code lives, with the client
 * secret it was started with: taking that away, or the connector, did not
 * stop it for a quarter of an hour.
 */
void
clawt_daemon_connector_flows_recheck(ClawtDaemon *self, gboolean asked)
{
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer value;
    guint i;

    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (self->connector_flows == NULL)
        return;

    /* By id: ending one that somebody waits for takes it out. */
    g_hash_table_iter_init(&iter, self->connector_flows);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        ConnectorFlow *flow = value;

        if (flow->poll_cancel != NULL && !flow->settled)
            g_ptr_array_add(ids, g_strdup(flow->id));
    }

    for (i = 0; i < ids->len; i++) {
        ConnectorFlow *flow = g_hash_table_lookup(self->connector_flows,
                                                  g_ptr_array_index(ids, i));
        g_autoptr(ClawtSecretRef) ref = NULL;
        const gchar *why;

        if (flow == NULL)
            continue;

        why = connector_flow_unwanted(flow, &ref);

        if (why != NULL) {
            connector_flow_end(flow, why);
        } else if (asked && ref != NULL) {
            g_autofree gchar *used_by = g_strdup_printf("connector '%s'",
                                                        flow->name);

            clawt_daemon_secret_ask(self, ref, used_by, on_flow_secret,
                                    g_strdup(flow->id));
        }
    }
}

/*
 * Drops flows that finished long enough ago that nobody is coming back
 * for the answer.  Without it a daemon that runs for months accumulates
 * one entry per connection attempt that was started and abandoned.
 */
void
clawt_daemon_sweep_connector_flows(ClawtDaemon *self)
{
    GHashTableIter iter;
    gpointer value;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;

    g_hash_table_iter_init(&iter, self->connector_flows);

    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        ConnectorFlow *flow = value;

        if (flow->settled && now - flow->settled_at > 600)
            g_hash_table_iter_remove(&iter);
    }
}

/* ── Renewal ─────────────────────────────────────────────────────── */

void
clawt_daemon_refresh_job_free(RefreshJob *job)
{
    if (job->daemon != NULL &&
        g_hash_table_lookup(job->daemon->connector_renewals, job->name) == job)
        g_hash_table_remove(job->daemon->connector_renewals, job->name);

    g_clear_weak_pointer(&job->daemon);

    g_free(job->name);
    clawt_oauth_token_free(job->sent);
    g_ptr_array_unref(job->pending);
    g_free(job);
}

static gboolean
same_credential(const ClawtOauthToken *a, const ClawtOauthToken *b)
{
    return g_strcmp0(a->access_token, b->access_token) == 0 &&
           g_strcmp0(a->refresh_token, b->refresh_token) == 0;
}

RefreshJob *
clawt_daemon_connector_renewal(ClawtDaemon *self, const gchar *name,
                               const ClawtOauthToken *token)
{
    RefreshJob *job = g_hash_table_lookup(self->connector_renewals, name);

    return (job != NULL && same_credential(job->sent, token)) ? job : NULL;
}

static void
refresh_job_answer(RefreshJob *job, gboolean ok, const gchar *message)
{
    guint i;

    for (i = 0; i < job->pending->len; i++) {
        ClawtIpcPending *pending = g_ptr_array_index(job->pending, i);
        JsonNode *request = clawt_ipc_pending_get_request(pending);
        g_autoptr(JsonBuilder) builder = NULL;

        if (!ok) {
            clawt_ipc_pending_respond(
                pending, clawt_ipc_error_new(request, CLAWT_ERROR_AUTH,
                                             message));
            continue;
        }

        builder = json_builder_new();
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "renewed");
        json_builder_add_boolean_value(builder, TRUE);
        json_builder_end_object(builder);

        clawt_ipc_pending_respond(
            pending,
            clawt_ipc_response_new(request, json_builder_get_root(builder)));
    }
}

/* Whether what is stored is still what @job was started to renew. */
static gboolean
refresh_still_wanted(RefreshJob *job)
{
    ClawtIntegrationConfig *instance =
        clawt_config_get_integration(job->daemon->config, job->name);
    g_autoptr(ClawtOauthToken) stored = NULL;

    if (instance == NULL)
        return FALSE;

    stored = clawt_daemon_connector_token(job->daemon, instance, NULL);

    return stored != NULL && same_credential(stored, job->sent);
}

void
clawt_daemon_on_connector_refreshed(GObject *source, GAsyncResult *result,
                                    gpointer user_data)
{
    RefreshJob *job = user_data;
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(GError) error = NULL;

    token = clawt_oauth_refresh_finish(result, &error);

    /* The daemon went while it was out, and its clients with it. */
    if (job->daemon == NULL) {
        guint i;

        /* Nobody to answer; each still holds its connection and request. */
        for (i = 0; i < job->pending->len; i++)
            clawt_ipc_pending_respond(g_ptr_array_index(job->pending, i),
                                      NULL);

        clawt_daemon_refresh_job_free(job);
        return;
    }

    if (token == NULL) {
        g_warning("could not renew the credential for '%s': %s", job->name,
                  error->message);
        refresh_job_answer(job, FALSE, error->message);
        clawt_daemon_refresh_job_free(job);
        return;
    }

    /*
     * A provider that issues no new refresh token expects the old one to
     * keep working, and storing the blank would mean the next renewal
     * has nothing to renew with -- so the person is asked to authorise
     * again for a reason they cannot see.
     */
    if (token->refresh_token == NULL || *token->refresh_token == '\0') {
        g_free(token->refresh_token);
        token->refresh_token = g_strdup(job->sent->refresh_token);
    }

    /* And one that names no scope has granted the same one (RFC 6749, 5.1). */
    if (token->scopes == NULL)
        token->scopes = g_strdup(job->sent->scopes);

    g_free(token->server);
    token->server = g_strdup(job->sent->server);

    /*
     * Only over the credential it renews.  A request out for up to half a
     * minute is long enough for somebody to revoke the connector or paste
     * a key, and this answer is about the one they got rid of.
     */
    if (!refresh_still_wanted(job)) {
        g_message("connector '%s': its credential was replaced or withdrawn "
                  "while it was being renewed; the renewed one is dropped",
                  job->name);
        refresh_job_answer(job, FALSE,
                           "the credential was replaced or withdrawn while it "
                           "was being renewed");
        clawt_daemon_refresh_job_free(job);
        return;
    }

    if (!clawt_daemon_store_connector_token(job->daemon, job->name, token,
                                            &error)) {
        g_warning("could not store the renewed credential for '%s': %s",
                  job->name, error->message);
        refresh_job_answer(job, FALSE, error->message);
    } else {
        g_debug("renewed the credential for connector '%s'", job->name);
        clawt_event_bus_emit(job->daemon->bus, "integration.changed",
                             job->name);
        refresh_job_answer(job, TRUE, NULL);
    }

    clawt_daemon_refresh_job_free(job);
}

RefreshJob *
clawt_daemon_connector_renew(ClawtDaemon *self, const gchar *name,
                             ClawtOauthToken *token, gchar *server,
                             const gchar *token_url, const gchar *client_id,
                             const gchar *client_secret,
                             const gchar *resource, gboolean basic)
{
    RefreshJob *job = g_new0(RefreshJob, 1);

    g_set_weak_pointer(&job->daemon, self);
    job->name = g_strdup(name);
    job->sent = token;
    job->pending = g_ptr_array_new();

    if (job->sent->server == NULL)
        job->sent->server = server;
    else
        g_free(server);

    g_hash_table_replace(self->connector_renewals, g_strdup(name), job);
    clawt_oauth_refresh_async(token_url, client_id, client_secret,
                              job->sent->refresh_token, resource, basic, NULL,
                              clawt_daemon_on_connector_refreshed, job);

    return job;
}

static void refresh_connector(ClawtDaemon *self,
                              ClawtIntegrationConfig *instance,
                              gint64 margin);

/* Its client secret answered: the renewal that asked, looked at afresh. */
static void
on_refresh_secret(ClawtDaemon *self, gboolean stopped, gpointer data)
{
    g_autofree gchar *name = data;
    ClawtIntegrationConfig *instance = (!stopped && self->config != NULL)
        ? clawt_config_get_integration(self->config, name) : NULL;

    if (instance != NULL && clawt_integration_config_get_enabled(instance))
        refresh_connector(self, instance,
                          clawt_config_get_int(self->config,
                              "connectors.refresh_margin_seconds"));
}

static void
refresh_connector(ClawtDaemon *self, ClawtIntegrationConfig *instance,
                  gint64 margin)
{
    g_autoptr(ClawtSecretRef) secret_ref = NULL;
    const gchar *name = clawt_integration_config_get_name(instance);
    const ClawtConnectorInfo *connector;
    g_autoptr(ClawtOauthToken) token = NULL;
    g_autoptr(ClawtIntegrationBinding) binding = NULL;
    g_autofree gchar *token_url = NULL;
    g_autofree gchar *client_id = NULL;
    g_autofree gchar *secret = NULL;
    g_autofree gchar *resource = NULL;
    g_autofree gchar *revoke_url = NULL;
    gboolean basic = FALSE;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;

    token = clawt_daemon_connector_token(self, instance, NULL);

    if (token == NULL || token->refresh_token == NULL)
        return;

    if (!clawt_oauth_token_is_expired(token, now, margin) ||
        clawt_daemon_connector_renewal(self, name, token) != NULL)
        return;

    binding = clawt_daemon_connector_binding(self, name, &connector, NULL);

    if (binding == NULL)
        return;

    secret_ref = clawt_daemon_connector_secret_ref(binding);

    if (!clawt_daemon_secret_is_ready(self, secret_ref)) {
        g_autofree gchar *used_by = g_strdup_printf("connector '%s'", name);

        clawt_daemon_secret_ask(self, secret_ref, used_by,
                                on_refresh_secret, g_strdup(name));
        return;
    }

    /*
     * Not without the secret it needs: the provider refuses that, and one
     * that rotates refresh tokens may count it as a use.  The failure was
     * logged where it was found; the next tick tries again.
     */
    if (!clawt_daemon_connector_endpoints(self, binding, connector,
                                          &token_url, &client_id, &secret,
                                          &resource, &revoke_url, &basic,
                                          NULL) ||
        token_url == NULL || client_id == NULL)
        return;

    clawt_daemon_connector_renew(self, name, g_steal_pointer(&token),
                                 clawt_connector_server_id(binding), token_url,
                                 client_id, secret, resource, basic);
}

/*
 * Renewal happens here rather than when a tool server starts, because a
 * server started with a token that expires forty minutes later keeps
 * running with it.  The agent's first failure would then come long after
 * anything connected the two.
 */
static gboolean
on_connector_refresh_tick(gpointer user_data)
{
    ClawtDaemon *self = user_data;
    GPtrArray *integrations = clawt_config_get_integrations(self->config);
    gint64 margin = clawt_config_get_int(self->config,
                                         "connectors.refresh_margin_seconds");
    guint i;

    for (i = 0; integrations != NULL && i < integrations->len; i++) {
        ClawtIntegrationConfig *instance = g_ptr_array_index(integrations, i);

        if (g_strcmp0(clawt_integration_config_get_type_id(instance),
                      "connector") != 0)
            continue;

        if (!clawt_integration_config_get_enabled(instance))
            continue;

        refresh_connector(self, instance, margin);
    }

    clawt_daemon_matrix_on_tick(self);

    return G_SOURCE_CONTINUE;
}

/* An agent being created, until the reload after its save (VENTURE #251). */
typedef struct {
    gchar                   *agent_id;
    ClawtDaemonAgentCreated  func;
    gpointer                 data;
    GDestroyNotify           destroy;
} AgentCreating;

static void
agent_creating_free(gpointer data)
{
    AgentCreating *creating = data;

    if (creating->destroy != NULL)
        creating->destroy(creating->data);
    g_free(creating->agent_id);
    g_free(creating);
}

static void
on_agent_created_reloaded(ClawtDaemon *self, const GError *error,
                          gpointer data)
{
    AgentCreating *creating = data;

    if (error == NULL) {
        clawt_agent_manager_load(self->agents, NULL);
        clawt_event_bus_emit(self->bus, "agent.created",
                             creating->agent_id);
    }

    if (creating->func != NULL)
        creating->func(self, creating->agent_id, error, creating->data);
}

static void
mission_clear(gpointer data)
{
    ClawtDaemonMission *mission = data;

    g_free(mission->error);
}

void
clawt_daemon_mission_release(ClawtDaemonMission *mission)
{
    if (mission != NULL)
        g_rc_box_release_full(mission, mission_clear);
}

/* The purpose's scaffold landed: whether SOUL.org now carries it. */
static void
on_mission_landed(ClawtDaemon                *self,
                  const gchar                *agent_id,
                  const ClawtFilePlanOutcome *outcome,
                  gpointer                    data)
{
    ClawtDaemonMission *mission = data;

    (void)self;
    (void)agent_id;

    mission->done = TRUE;
    mission->written = outcome->mission_written;

    if (outcome->failures != NULL && outcome->failures->len > 0 &&
        mission->error == NULL) {
        ClawtFilePlanFailure *failure =
            g_ptr_array_index(outcome->failures, 0);

        mission->error = g_strdup(failure->error->message);
    }
}

static void
mission_release_notify(gpointer data)
{
    ClawtDaemonMission *mission = data;

    /* Never applied (the daemon stopped): it did not land. */
    mission->done = TRUE;
    clawt_daemon_mission_release(mission);
}

gboolean
clawt_daemon_value_ok(const gchar *key, const gchar *value, GError **error)
{
    const gchar *leaf = strrchr(key, '.');

    leaf = (leaf != NULL) ? leaf + 1 : key;

    if (g_strcmp0(leaf, "name") == 0 || g_strcmp0(leaf, "title") == 0 ||
        g_strcmp0(leaf, "label") == 0)
        return clawt_check_line(key, value, error);

    return clawt_check_prose(key, value, error);
}

/* One member, and whatever is in it. */
static gboolean
text_node_ok(const gchar *key, JsonNode *node, GError **error)
{
    if (node == NULL)
        return TRUE;

    if (JSON_NODE_HOLDS_VALUE(node))
        return json_node_get_value_type(node) != G_TYPE_STRING ||
               clawt_daemon_value_ok(key, json_node_get_string(node), error);

    if (JSON_NODE_HOLDS_ARRAY(node)) {
        JsonArray *array = json_node_get_array(node);
        guint i;

        for (i = 0; array != NULL && i < json_array_get_length(array); i++)
            if (!text_node_ok(key, json_array_get_element(array, i), error))
                return FALSE;
        return TRUE;
    }

    if (JSON_NODE_HOLDS_OBJECT(node))
        return clawt_daemon_text_ok(json_node_get_object(node), error);

    return TRUE;
}

gboolean
clawt_daemon_text_ok(JsonObject *payload, GError **error)
{
    g_autoptr(GList) members = NULL;
    const gchar *setting;
    GList *l;

    if (payload == NULL)
        return TRUE;

    /* {key: ..., value: ...}: the value is judged as the key it is for. */
    setting = clawt_ipc_payload_string(payload, "key");
    members = json_object_get_members(payload);

    for (l = members; l != NULL; l = l->next) {
        const gchar *name = l->data;
        gboolean value = g_strcmp0(name, "value") == 0 ||
                         g_strcmp0(name, "values") == 0;

        if (!text_node_ok(value && setting != NULL && *setting != '\0'
                              ? setting : name,
                          json_object_get_member(payload, name), error))
            return FALSE;
    }

    return TRUE;
}

gboolean
clawt_daemon_payload_text(JsonObject   *payload,
                          const gchar  *member,
                          gchar       **out,
                          GError      **error)
{
    JsonNode *node = (payload != NULL)
        ? json_object_get_member(payload, member) : NULL;

    *out = NULL;

    if (node == NULL || JSON_NODE_HOLDS_NULL(node))
        return TRUE;

    if (JSON_NODE_HOLDS_VALUE(node)) {
        GType type = json_node_get_value_type(node);

        if (type == G_TYPE_STRING)
            *out = g_strdup(json_node_get_string(node));
        else if (type == G_TYPE_BOOLEAN)
            *out = g_strdup(json_node_get_boolean(node) ? "true" : "false");
        else if (type == G_TYPE_INT64)
            *out = g_strdup_printf("%" G_GINT64_FORMAT,
                                   json_node_get_int(node));
        else if (type == G_TYPE_DOUBLE) {
            gchar text[G_ASCII_DTOSTR_BUF_SIZE];

            *out = g_strdup(g_ascii_dtostr(text, sizeof text,
                                           json_node_get_double(node)));
        }

        if (*out != NULL)
            return TRUE;
    }

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                "%s is text, a number or true or false, not a list or an "
                "object", member);
    return FALSE;
}

gboolean
clawt_daemon_agent_known(ClawtDaemon  *self,
                         const gchar  *id,
                         GError      **error)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (id == NULL || *id == '\0') {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "say which agent");
        return FALSE;
    }

    if ((self->config != NULL &&
         clawt_config_get_agent(self->config, id) != NULL) ||
        (self->agents != NULL &&
         clawt_agent_manager_get(self->agents, id) != NULL))
        return TRUE;

    g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                "there is no agent called '%s'", id);
    return FALSE;
}

gboolean
clawt_daemon_agents_known(ClawtDaemon         *self,
                          const gchar *const  *wanted,
                          const gchar *const  *already,
                          GError             **error)
{
    gsize i;

    for (i = 0; wanted != NULL && wanted[i] != NULL; i++) {
        if (*wanted[i] == '\0' ||
            (already != NULL && g_strv_contains(already, wanted[i])))
            continue;

        if (!clawt_daemon_agent_known(self, wanted[i], error))
            return FALSE;
    }

    return TRUE;
}

gboolean
clawt_daemon_reviewer_known(ClawtDaemon  *self,
                            const gchar  *spec,
                            const gchar  *assignee,
                            GError      **error)
{
    g_autoptr(GError) why = NULL;
    g_autofree gchar *who = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    /* the resolver a task asks, so what is saved is what will work */
    who = clawt_task_resolve_reviewer(self->config, spec, NULL, assignee,
                                      &why);
    if (why == NULL)
        return TRUE;

    g_propagate_error(error, g_steal_pointer(&why));
    return FALSE;
}

gboolean
clawt_daemon_field_cleared(JsonObject *payload, const gchar *member)
{
    JsonNode *node = (payload != NULL)
        ? json_object_get_member(payload, member) : NULL;

    if (node == NULL)
        return FALSE;

    return JSON_NODE_HOLDS_NULL(node) ||
           (JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING &&
            *json_node_get_string(node) == '\0');
}

gboolean
clawt_daemon_fields_typed(JsonObject   *payload,
                          const gchar  *section,
                          GError      **error)
{
    g_autoptr(GList) members = NULL;
    GList *l;

    if (payload == NULL)
        return TRUE;

    members = json_object_get_members(payload);

    for (l = members; l != NULL; l = l->next) {
        g_autofree gchar *member = g_strdup(l->data);
        g_autofree gchar *key = g_strconcat(section, member, NULL);
        g_autofree gchar *text = NULL;
        gboolean on = FALSE;
        const ClawtSchemaEntry *entry = clawt_config_schema_lookup(key);

        /*
         * Text and a tree, given something that is neither.  The readers
         * answer NULL for one, which is how a field is cleared: `at: 17`
         * moved a routine to nine in the morning and was reported as
         * changed (#1023).
         */
        if (entry != NULL && !clawt_daemon_field_cleared(payload, member)) {
            JsonNode *node = json_object_get_member(payload, member);
            gboolean tree = entry->type == CLAWT_SCHEMA_MAPPING;
            gboolean words = entry->type == CLAWT_SCHEMA_STRING ||
                             entry->type == CLAWT_SCHEMA_ENUM ||
                             entry->type == CLAWT_SCHEMA_PATH;

            if ((tree && !JSON_NODE_HOLDS_OBJECT(node)) ||
                (words && json_node_get_value_type(node) != G_TYPE_STRING)) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "%s must be %s", member,
                            tree ? "an object" : "text");
                return FALSE;
            }
        }

        if (entry == NULL || (entry->type != CLAWT_SCHEMA_BOOLEAN &&
                              entry->type != CLAWT_SCHEMA_INT))
            continue;

        if (!clawt_daemon_payload_text(payload, member, &text, error) ||
            !clawt_config_schema_check_text(entry, member, text, error))
            return FALSE;

        /*
         * 1 and 0 sent as numbers are the words they are as text.  Made a
         * flag here, where it is judged: the reader the handlers use takes
         * no number for one, and would apply its fallback instead.
         */
        if (entry->type == CLAWT_SCHEMA_BOOLEAN &&
            json_node_get_value_type(json_object_get_member(payload,
                                                            member)) ==
                G_TYPE_INT64 && clawt_boolean_from_text(text, &on))
            json_object_set_boolean_member(payload, member, on);
    }

    return TRUE;
}

/*
 * Creating an agent, once.
 *
 * Two callers: the agent.create frame, and the orchestration tool a
 * chief-of-staff uses. They disagreed about nothing yet, which is the
 * moment to make sure they cannot -- the designer's commit path is on
 * record for claiming to be "the same path as creating an agent by hand"
 * while skipping the validation around it.
 *
 * @fields is keyed by configuration key, not by whatever each caller
 * calls things, so the translation stays with the caller that has the
 * vocabulary.
 */
gboolean
clawt_daemon_create_agent(ClawtDaemon             *self,
                          const gchar             *agent_id,
                          GHashTable              *fields,
                          const gchar             *purpose,
                          ClawtDaemonMission     **mission_out,
                          ClawtDaemonAgentCreated  created_func,
                          gpointer                 data,
                          GDestroyNotify           destroy,
                          GError                 **error)
{
    AgentCreating *creating;
    ClawtAgentConfig *created;
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    if (mission_out != NULL)
        *mission_out = NULL;

    if (fields != NULL) {
        g_hash_table_iter_init(&iter, fields);
        while (g_hash_table_iter_next(&iter, &key, &value))
            if (!clawt_daemon_value_ok(key, value, error) ||
                !clawt_agent_config_check_text(key, value, error))
                goto refused;
    }
    if (clawt_daemon_id_refusal(self, agent_id, error))
        goto refused;

    created = clawt_config_add_agent(self->config, agent_id, error);

    if (created == NULL)
        goto refused;

    if (fields != NULL) {
        g_hash_table_iter_init(&iter, fields);

        while (g_hash_table_iter_next(&iter, &key, &value)) {
            /*
             * Through the schema, not straight to a scalar: a
             * STRING_LIST key written as a scalar is read back as its
             * default, so `computer.host.allow_paths` given at creation
             * reached the sandbox as an empty allowlist.
             */
            /*
             * A value the schema refuses is refused here too (VENTURE
             * #227): it used to be dropped while the call reported
             * success, leaving an agent other than the one asked for.
             */
            if (value != NULL &&
                !clawt_agent_config_set_from_string(created, key, value)) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                            "%s cannot be set to '%s'; nothing was created. "
                            "clawtilla_agent_options says what it takes.",
                            (const gchar *)key, (const gchar *)value);
                clawt_config_remove_agent(self->config, agent_id);
                goto refused;
            }
        }
    }

    /*
     * A new agent with no face or colour named gets a random one of each,
     * written to its config (0.53.0).  Here rather than in agent.create,
     * so an agent drafted by "Design it" (design.commit) gets one too:
     * whichever client or script made it, a new fleet is not a row of one
     * shape, and the face it is born with is the face it keeps.  An
     * explicit empty value still means "automatic" and is left alone.
     */
    {
        gint shape;
        const gchar *color;

        clawt_face_pick_random(&shape, &color);
        if (fields == NULL || !g_hash_table_contains(fields, "face"))
            clawt_agent_config_set_from_string(created, "face",
                                               clawt_face_shape_name(shape));
        if (fields == NULL || !g_hash_table_contains(fields, "color"))
            clawt_agent_config_set_from_string(created, "color", color);
    }

    /* A CLI it can find, or no agent (VENTURE #226). */
    if (!clawt_daemon_agent_resolve_cli(self, created, error)) {
        clawt_config_remove_agent(self->config, agent_id);
        goto refused;
    }

    /*
     * A config that renders, or no agent (VENTURE #727).  The new agent
     * takes what it was not given from the fleet: under
     * `defaults.runtime.type: embedded` and a Matrix integration on
     * matrix-glib whose scope reaches every agent, it was created,
     * saved and reported made, and then refused at its first render --
     * an agent that exists and cannot start.  The render is the one
     * refusal (check_matrix_runtime()), as agent.set asks it before it
     * saves; asked here before anything is queued for the workspace.
     */
    {
        g_autoptr(GError) render_error = NULL;

        if (!clawt_daemon_agent_renders(self, created, &render_error)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "agent %s was not created: %s", agent_id,
                        render_error != NULL ? render_error->message
                                             : "its config would not render");
            clawt_config_remove_agent(self->config, agent_id);
            goto refused;
        }
    }

    /*
     * The persona, into SOUL.org, before the save below reloads and
     * scaffolds every agent from the templates.
     *
     * SOUL.org is the one file that decides what an agent does when
     * nobody has told it what to do, and scaffolding never overwrites --
     * so writing it afterwards would land on a file that already exists
     * and lose the persona all over again.  Not `persona.system_prompt`:
     * an inline prompt *replaces* the identity files rather than adding
     * to them, and an agent without its TOOLS.org spends its first turns
     * finding out what computer it has.
     */
    if (purpose != NULL && *purpose != '\0') {
        g_autoptr(ClawtFilePlan) plan = clawt_file_plan_new(agent_id);
        ClawtDaemonMission *mission;
        g_autofree gchar *prefix = g_strdup_printf(
            "agent %s: its purpose was not written to SOUL.org: ", agent_id);

        /*
         * A caller that takes the outcome says it in its own answer; one
         * that does not leaves it to the log, which is all there is.
         */
        clawt_file_plan_begin_group(plan,
                                    mission_out != NULL
                                        ? CLAWT_FILE_PLAN_REPORT_RETURN
                                        : CLAWT_FILE_PLAN_REPORT_WARN,
                                    prefix);

        if (!clawt_workspace_plan_scaffold(created, purpose, plan, error)) {
            clawt_config_remove_agent(self->config, agent_id);
            goto refused;
        }

        /*
         * Queued, not written here (VENTURE #358): the render worker
         * applies plans in order, so this scaffold lands before the
         * render the save's reload queues -- which is what makes the
         * purpose the SOUL.org the agent starts from.  Whether it landed
         * (an existing SOUL.org is never overwritten) is known when it
         * has, through @mission_out; a SOUL.org that cannot be written at
         * all is reported in the caller's answer (@mission_out's error)
         * rather than refusing an agent already on its way to being saved.
         */
        mission = g_rc_box_new0(ClawtDaemonMission);
        mission->seq = clawt_daemon_render_enqueue(
            self, g_steal_pointer(&plan), on_mission_landed,
            g_rc_box_acquire(mission), mission_release_notify);

        if (mission_out != NULL)
            *mission_out = mission;
        else
            clawt_daemon_mission_release(mission);
    }

    /*
     * After the fields, so it sees what was written rather than what was
     * asked for -- and rolled back rather than saved, because an agent
     * that exists and cannot work is worse than one that was never
     * added: somebody has to find out it is broken and then remove it.
     */
    if (!clawt_agent_config_validate_computer(created, error)) {
        clawt_config_remove_agent(self->config, agent_id);
        goto refused;
    }

    if (!clawt_config_save(self->config, error))
        goto refused;

    /*
     * Reloaded so the agent exists as an object rather than only as a
     * line in a file: whoever created it is about to start it.  Once
     * the save has landed and from the text it wrote (VENTURE #251),
     * rather than waiting for the writer here; @created_func is told
     * then, and a request is answered after it.
     */
    creating = g_new0(AgentCreating, 1);
    creating->agent_id = g_strdup(agent_id);
    creating->func = created_func;
    creating->data = data;
    creating->destroy = destroy;
    clawt_daemon_reload_after_save_full(self, on_agent_created_reloaded,
                                        creating, agent_creating_free);
    return TRUE;

refused:
    /* @data is the caller's to have freed either way. */
    if (destroy != NULL)
        destroy(data);
    return FALSE;
}


static JsonNode *
on_ipc_request(JsonNode *request, gpointer user_data)
{
    return clawt_daemon_handle_request(CLAWT_DAEMON(user_data), request);
}

/*
 * One tool call an agent made, on its way to the turn watch.
 *
 * A thin adapter rather than the work itself: what is done with it lives
 * in daemon-turn.c beside the counters it feeds.
 */
static void
on_tool_call_observed(const gchar *agent_id, const gchar *tool,
                      const gchar *args, gpointer user_data)
{
    clawt_daemon_turn_note_tool_call(CLAWT_DAEMON(user_data), agent_id, tool,
                                     args);

    /*
     * The same hook feeds a recording.  This is the one place that sees
     * every tool call an agent makes, including clawtilla_computer_exec
     * -- adding a second would be a second place for a call to be
     * missed, and the trace would be missing exactly the steps nobody
     * thought about.
     */
    clawt_daemon_teach_note_tool_call(CLAWT_DAEMON(user_data), agent_id,
                                      tool, args);
}

/*
 * How large a message body the router takes (VENTURE #444).  Called from
 * configure_limits() and again where the router is made: start runs
 * configure_limits() before the router exists, and a limit set only on a
 * reload was no limit until the first one.
 */
static void
configure_router_limit(ClawtDaemon *self)
{
    if (self->router == NULL)
        return;

    clawt_mailbox_router_set_max_message_bytes(
        self->router,
        (gsize)MAX(clawt_config_get_int(self->config,
                                        "orchestration.max_message_bytes"),
                   0));
}

static void
configure_limits(ClawtDaemon *self)
{
    clawt_loop_guard_set_limits(
        self->guard,
        (guint)clawt_config_get_int(self->config, "orchestration.max_hops"),
        (guint)clawt_config_get_int(self->config,
                                    "orchestration.rate_limit_per_minute"),
        (guint)clawt_config_get_int(self->config,
                                    "orchestration.cycle_window"));

    clawt_loop_guard_set_cycle_seconds(
        self->guard,
        (guint)clawt_config_get_int(self->config,
                                    "orchestration.cycle_seconds"));

    clawt_loop_guard_set_task_budget(
        self->guard,
        clawt_config_get_double(self->config, "orchestration.task_budget_usd"));

    clawt_loop_guard_set_tree_budget(
        self->guard,
        (guint)MAX(clawt_config_get_int(self->config,
                                        "orchestration.tree_message_budget"),
                   0));

    clawt_loop_guard_set_pair_budget(
        self->guard,
        (guint)MAX(clawt_config_get_int(self->config,
                                        "orchestration.pair_message_budget"),
                   0),
        (guint)MAX(clawt_config_get_int(self->config,
                                        "orchestration.pair_quiet_minutes"),
                   0) * 60);

    clawt_task_manager_set_max_depth(
        self->tasks,
        (guint)clawt_config_get_int(self->config, "orchestration.max_hops"));

    configure_router_limit(self);

    /* VENTURE #194: how long an inferred result may still be amended. */
    clawt_task_manager_set_amend_minutes(
        self->tasks,
        (guint)CLAMP(clawt_config_get_int(self->config,
                                          "orchestration.task_amend_minutes"),
                     0, 7 * 24 * 60));

    /* daemon.device_idle_days, so a reload reaches it. */
    clawt_daemon_devices_configure(self);

    /*
     * The turn budgets go through here too, so a reload reaches them.
     * A no-op before clawt_daemon_turn_setup() has run, which is what
     * lets start call this before the objects exist.
     */
    clawt_daemon_turn_configure(self);

    /* orchestration.stuck.*, likewise a no-op before its setup */
    clawt_daemon_stuck_configure(self);
}

/*
 * The bearer token a remote client must present.
 *
 * `daemon.token_file` wins when it names a readable file, because that is
 * a token the person chose and may have copied to the other machine
 * already.  Otherwise one is generated into the state directory and kept.
 *
 * Generating rather than refusing is the point.  A TCP listener without a
 * token is refused outright by ClawtIpcServer, so leaving the token to be
 * configured by hand would mean `daemon.tailscale: true` -- a default --
 * failing daemon start on every machine that had never set one.  The
 * failure mode of the alternative is worse in the other direction: a
 * default that quietly listened with no authentication at all.
 */
static gchar *
ensure_tcp_token(ClawtDaemon *self, GError **error)
{
    g_autofree gchar *configured =
        clawt_config_get_path_value(self->config, "daemon.token_file");
    g_autofree gchar *path = NULL;
    gchar *token = NULL;

    if (configured != NULL && *configured != '\0') {
        if (!g_file_get_contents(configured, &token, NULL, error)) {
            g_prefix_error(error, "daemon.token_file %s: ", configured);
            return NULL;
        }

        g_strstrip(token);

        if (*token == '\0') {
            g_free(token);
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_CONFIG_INVALID,
                        "daemon.token_file %s is empty", configured);
            return NULL;
        }

        return token;
    }

    path = g_build_filename(self->state_dir, "tcp-token", NULL);

    if (g_file_get_contents(path, &token, NULL, NULL)) {
        g_strstrip(token);

        if (*token != '\0')
            return token;

        /* Truncated by a crash mid-write; make a fresh one. */
        g_clear_pointer(&token, g_free);
    }

    token = clawt_generate_token(error);

    if (token == NULL)
        return NULL;

    /*
     * 0600, like every other secret the daemon writes.  It is the whole
     * authentication for anything reaching the daemon over the network.
     */
    if (!clawt_write_file_atomic(path, token, -1, 0600, FALSE, error)) {
        g_free(token);
        return NULL;
    }

    return token;
}


/*
 * The maintenance sweep, wherever the daemon is being taken down.
 *
 * One spelling for stop() and release_components(): it lived only in
 * stop(), so a start that failed partway -- after the sweep was armed,
 * before `running` was raised -- left the source ticking, and the retry
 * armed a second one beside it.
 */
static void
sweep_cancel(ClawtDaemon *self)
{
    GSource *source;

    if (self->sweep_source_id == 0)
        return;

    source = g_main_context_find_source_by_id(self->main_context,
                                              self->sweep_source_id);

    if (source != NULL)
        g_source_destroy(source);

    self->sweep_source_id = 0;
}

/*
 * Everything the fleet has left to bring up, and nothing else.
 */
static void
autostart_cancel(ClawtDaemon *self)
{
    if (self->autostart_source != NULL) {
        g_source_destroy(self->autostart_source);
        g_clear_pointer(&self->autostart_source, g_source_unref);
    }

    g_clear_pointer(&self->autostart_queue, g_ptr_array_unref);
    self->autostart_next = 0;
}

/*
 * One agent at a time, and never with the loop inside a blocking read.
 *
 * Two things had to be true and only one of them is about ordering.
 * Autostart used to run inside clawt_daemon_start(), before any main
 * loop existed, so nothing was dispatched until the whole fleet was up.
 * Moving it to an idle fixes that and *not* the rest: a container
 * agent's start is a blocking podman request, so an idle that called it
 * directly still held the loop for the length of that request -- which,
 * measured against a podman socket that accepted and went quiet, was 60
 * seconds an agent.  `agent list` timed out and SIGTERM went unanswered
 * exactly as before, from a version that looked fixed.
 *
 * So the wait itself goes to a worker thread, and the next agent is
 * scheduled when the previous one comes back.  Between the two, the loop
 * is doing what a loop does.
 */
static gboolean on_autostart_tick(gpointer user_data);

static gboolean
autostart_next(gpointer user_data)
{
    ClawtDaemon *self = user_data;

    if (!self->running)
        return G_SOURCE_REMOVE;

    /*
     * Through an idle rather than straight on, so a fleet whose agents
     * all finish instantly still yields between them.  Without it the
     * whole queue would run inside one completion callback and the
     * blocking-read fix would be the only half that worked.
     */
    if (self->autostart_source != NULL) {
        g_source_destroy(self->autostart_source);
        g_clear_pointer(&self->autostart_source, g_source_unref);
    }

    self->autostart_source = g_idle_source_new();
    g_source_set_callback(self->autostart_source, on_autostart_tick, self,
                          NULL);
    g_source_attach(self->autostart_source, self->main_context);

    return G_SOURCE_REMOVE;
}

/*
 * An idle rather than a timeout, and left at G_PRIORITY_DEFAULT_IDLE on
 * purpose.  Sockets and signal sources sit at G_PRIORITY_DEFAULT, which
 * is higher, so anything already waiting is served before the next agent
 * is reached for rather than after it.
 */
static gboolean
on_autostart_tick(gpointer user_data)
{
    ClawtDaemon *self = user_data;
    const gchar *agent_id;

    g_clear_pointer(&self->autostart_source, g_source_unref);

    if (!self->running || self->autostart_queue == NULL ||
        self->autostart_next >= self->autostart_queue->len) {
        g_clear_pointer(&self->autostart_queue, g_ptr_array_unref);
        self->autostart_next = 0;

        return G_SOURCE_REMOVE;
    }

    agent_id = g_ptr_array_index(self->autostart_queue,
                                 self->autostart_next);
    self->autostart_next++;

    daemon_start_agent_async(self, agent_id, autostart_next, NULL, NULL,
                             NULL);

    return G_SOURCE_REMOVE;
}

/*
 * @self takes the ids rather than the agents, because an agent can be
 * removed while the fleet is still coming up -- a client is answered
 * throughout now, which is the whole point -- and a held ClawtAgent
 * would then be started after it had been deleted.  A stale id is
 * refused by start_agent_prepare() and warned about, which is the right
 * amount of noise for something somebody just did on purpose.
 */
static void
autostart_schedule(ClawtDaemon *self)
{
    GPtrArray *agents = clawt_agent_manager_list(self->agents);
    guint i;

    g_autoptr(GPtrArray) helpers = g_ptr_array_new_with_free_func(g_free);

    autostart_cancel(self);

    self->autostart_queue = g_ptr_array_new_with_free_func(g_free);

    for (i = 0; agents != NULL && i < agents->len; i++) {
        ClawtAgent *agent = g_ptr_array_index(agents, i);
        ClawtAgentConfig *config = clawt_agent_get_config(agent);

        if (clawt_agent_get_state(agent) == CLAWT_AGENT_STATE_SHADOW)
            continue;

        if (!clawt_agent_config_get_boolean(config, "enabled"))
            continue;

        /*
         * A helper is never in the autostart set, and so a helper whose
         * start had failed held its delegated task for ever across
         * restarts (VENTURE #721).  One with open work, or one the hold
         * says was running, is started -- through the helper's own
         * start, which tries again when it fails.
         */
        if (clawt_agent_config_is_ephemeral(config)) {
            if (clawt_daemon_ephemeral_wants_start(self,
                                                   clawt_agent_get_id(agent)) ||
                clawt_daemon_hold_was_running(self, clawt_agent_get_id(agent)))
                g_ptr_array_add(helpers, g_strdup(clawt_agent_get_id(agent)));
            continue;
        }

        /*
         * A hold records what was actually running, and that set wins
         * over this one for the agents it names.
         *
         * The two are different sets and the difference is the point:
         * after a restart, which agents come back was decided by
         * configuration rather than by what was running a second
         * earlier, so an operator running six of twenty-four got back
         * whatever the config listed -- a different six.
         */
        if (!clawt_agent_config_get_boolean(config, "runtime.autostart") &&
            !clawt_daemon_hold_was_running(self, clawt_agent_get_id(agent)))
            continue;

        g_ptr_array_add(self->autostart_queue,
                        g_strdup(clawt_agent_get_id(agent)));
    }

    /*
     * Spent once it has been queued.  Left in place it would resurrect
     * that set at the *next* unrelated start -- a note about a moment
     * outliving the moment.
     */
    clawt_daemon_hold_forget_running(self);

    for (i = 0; i < helpers->len; i++)
        clawt_daemon_ephemeral_start(self, g_ptr_array_index(helpers, i));

    if (self->autostart_queue->len == 0) {
        g_clear_pointer(&self->autostart_queue, g_ptr_array_unref);
        return;
    }

    self->autostart_source = g_idle_source_new();
    g_source_set_callback(self->autostart_source, on_autostart_tick, self,
                          NULL);
    g_source_attach(self->autostart_source, self->main_context);
}

/* The fleet's files, landing one agent at a time while the daemon starts. */
static void
on_agents_load_progress(ClawtAgentManager *agents, guint done, guint total,
                        gpointer user_data)
{
    ClawtDaemon *self = user_data;

    (void)agents;
    (void)done;
    (void)total;

    clawt_sd_notify_extend_start(self->sd_notify);
}

void
clawt_daemon_autostart_after_seed(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    /* Both reads, the restored tasks' and the projects' (VENTURE #718). */
    if (self->spend_seed_pending || self->spend_prime_pending)
        return;

    if (!self->autostart_after_seed)
        return;

    self->autostart_after_seed = FALSE;

    if (self->running)
        autostart_schedule(self);
}

/*
 * Whether @task_id is a routine or trigger run, or a task one of them
 * delegated.  Such a task never earns its assignee a fresh session.
 */
static gboolean
on_task_is_scheduled(ClawtMailboxRouter *router, const gchar *task_id,
                     gpointer user_data)
{
    (void)router;

    return task_source(CLAWT_DAEMON(user_data), task_id) != NULL;
}

static gboolean
daemon_start(ClawtDaemon *self, GError **error)
{
    g_autofree gchar *transcript_dir = NULL;
    g_autofree gchar *tailnet_address = NULL;
    g_autofree gchar *event_dir = NULL;
    g_autofree gchar *exchange_dir = NULL;
    guint i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (self->running)
        return TRUE;

    /* What the in-memory lists are "since"; see started_at. */
    self->started_at = g_get_real_time() / G_USEC_PER_SEC;

    /*
     * Anything left from a previous start is released first.
     *
     * start() used to overwrite every component pointer without freeing
     * what was there, so a stop-then-start -- or a retry after a start
     * that failed partway -- orphaned the whole previous generation.  A
     * standalone daemon exits and never notices; an embedding host that
     * restarts the fleet in-process leaks it every time.
     */
    release_components(self);

    if (self->main_context != NULL)
        g_main_context_push_thread_default(self->main_context);

    self->config = clawt_config_load(self->config_path, error);

    if (self->config == NULL) {
        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
        return FALSE;
    }

    /* Saves written on the config's own thread (VENTURE #243). */
    clawt_config_set_save_context(self->config, self->main_context != NULL
        ? self->main_context : g_main_context_default());

    /*
     * Warnings, not failures.  A config clawtilla partly disagrees with
     * should start the agents it does understand and say what it skipped:
     * refusing to start at all turns one bad line into an outage.
     */
    {
        GPtrArray *warnings = clawt_config_get_warnings(self->config);

        for (i = 0; warnings != NULL && i < warnings->len; i++)
            g_warning("config: %s", (const gchar *)
                      g_ptr_array_index(warnings, i));
    }

    /*
     * And what only the whole fleet can see about the shared folders: an
     * entry scoped to an agent or a team that is not there. Said at
     * start because the symptom otherwise is an agent missing a
     * directory it was meant to have, noticed by the agent, days later.
     */
    {
        g_auto(GStrv) mount_warnings = NULL;

        clawt_mount_validate_fleet(self->config, &mount_warnings);

        for (i = 0; mount_warnings != NULL && mount_warnings[i] != NULL; i++)
            g_warning("config: %s", mount_warnings[i]);
    }

    self->state_dir = clawt_config_get_path_value(self->config,
                                                  "daemon.state_dir");

    if (self->state_dir == NULL)
        self->state_dir = clawt_expand_path("~/.clawtilla");

    if (!clawt_ensure_dir(self->state_dir, 0700, error)) {
        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
        return FALSE;
    }

    /*
     * Before anything else reads or writes in here.  Everything below
     * this point -- the git repository, the transcripts, the event log,
     * the mailboxes -- assumes it is the only writer.
     */
    if (!acquire_state_lock(self->state_dir, &self->state_lock_fd, error)) {
        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
        return FALSE;
    }

    /* Before anything makes a file for an agent whose files are away. */
    clawt_daemon_renames_resume_files(self);

    /*
     * The state directory as a repository, from the first start.
     *
     * Asked for rather than left to a command somebody has to remember:
     * the workspaces, the org files and clawtilla.yaml are worth having
     * a history of, and the moment to write the ignore file that keeps
     * credentials out of that history is before there is anything to
     * commit -- not after.
     */
    {
        g_autoptr(GError) git_error = NULL;
        g_autofree gchar *ignore = NULL;
        gboolean created = FALSE;

        if (!clawt_daemon_prepare_state_git(
                self->state_dir,
                clawt_config_get_boolean(self->config, "daemon.git"),
                &created, &ignore, &git_error))
            g_warning("state: %s", git_error->message);
        else if (created)
            g_message("state: %s is now a git repository; %s keeps "
                      "credentials, tokens and databases out of it",
                      self->state_dir, ignore);

        /* A repository made just now tracks nothing. */
        if (!created)
            state_git_tracked_start(self->state_dir);
    }

    self->link_socket = clawt_config_link_socket_path(self->config);

    /*
     * Now that the state directory is known, nothing may mount it.  It
     * holds every agent's token and resolved credentials; an agent that
     * could read it could read every other agent's mail and connect as
     * any of them.  The socket directories are published beside that, so
     * a mount added later and a container provision -- neither of which
     * is holding the ClawtConfig in the check -- refuse the same paths
     * the config validator does.
     */
    {
        g_autofree gchar *secrets_dir =
            clawt_config_get_path_value(self->config, "secrets.dir");
        const gchar *forbidden[] = { self->state_dir, secrets_dir, NULL };

        clawt_mount_set_forbidden_sources(forbidden);
        clawt_mount_use_config_sockets(self->config);
    }

    event_dir = g_build_filename(self->state_dir, "events", NULL);
    transcript_dir = g_build_filename(self->state_dir, "transcripts", NULL);

    self->bus = clawt_event_bus_new(1024);
    self->log = clawt_event_log_new(
        event_dir,
        (gint)clawt_config_get_int(self->config, "daemon.event_log_days"));
    clawt_event_log_attach(self->log, self->bus);

    {
        g_autofree gchar *decision_path =
            g_build_filename(self->state_dir, "decisions.db", NULL);
        g_autoptr(GError) decision_error = NULL;

        self->decisions = clawt_decision_store_new(decision_path,
                                                   &decision_error);

        /*
         * A store that cannot open is a warning, not a refusal to
         * start.  Losing the decision inbox is bad; losing the fleet
         * because of it is worse, and every other surface still works.
         */
        if (self->decisions == NULL)
            g_warning("decisions: %s", decision_error->message);
    }

    /* Beside the inbox the proposals' decisions are filed in. */
    clawt_daemon_skill_proposals_open(self);

    {
        g_autofree gchar *transcript_db =
            g_build_filename(self->state_dir, "transcripts.db", NULL);
        g_autoptr(GError) index_error = NULL;

        self->transcripts = clawt_transcript_index_new(transcript_db,
                                                       &index_error);

        /*
         * A warning, like the decision store: a fleet that cannot search
         * what it said is a fleet with one feature missing, and refusing
         * to start over it would take the other twenty with it.
         */
        if (self->transcripts == NULL)
            g_warning("transcripts: %s", index_error->message);
    }

    {
        /*
         * Download progress reaches clients as ordinary events, so a
         * progress bar is a fold over the same stream everything else
         * uses -- and a client that connects mid-download is told where
         * it has got to by image.vm_list, rather than showing nothing
         * until it finishes.
         */
        g_autofree gchar *image_dir =
            clawt_config_get_path_value(self->config, "defaults.image_dir");

        self->vm_images = clawt_vm_image_store_new(image_dir);
        g_signal_connect(self->vm_images, "progress",
                         G_CALLBACK(on_image_progress), self);
        g_signal_connect(self->vm_images, "finished",
                         G_CALLBACK(on_image_finished), self);
    }

    exchange_dir = clawt_config_get_path_value(self->config,
                                               "defaults.exchange_dir");

    if (exchange_dir != NULL)
        self->exchange = clawt_exchange_new(
            exchange_dir,
            clawt_config_get_int(self->config, "defaults.exchange_max_bytes"));

    /*
     * Ephemeral agents are not in clawtilla.yaml; their store is read into
     * the configuration before the manager makes an agent of every entry.
     */
    clawt_daemon_ephemeral_load(self);

    self->agents = clawt_agent_manager_new(self->config);
    clawt_agent_manager_set_state_dir(self->agents, self->state_dir);

    /*
     * Each agent's files opened is the start moving, and systemd is told
     * so (VENTURE #718): a fleet read on a slow disk takes as long as it
     * takes, and the start timeout is for a start that has stopped.
     */
    g_signal_connect(self->agents, "load-progress",
                     G_CALLBACK(on_agents_load_progress), self);
    clawt_sd_notify_extend_start(self->sd_notify);

    if (!clawt_agent_manager_load(self->agents, error)) {
        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
        return FALSE;
    }

    /*
     * The model of the person this fleet works for.
     *
     * After the agent manager, because the learned half of the profile
     * lives in the fleet-scope memory database and the manager is what
     * owns the shared scopes.  Written at a fixed place --
     * `<state_dir>/OPERATOR.org` -- so it can be opened in an editor
     * whether or not anything has been recorded in it yet.
     */
    self->operator_profile = clawt_operator_profile_new(
        self->state_dir,
        clawt_agent_manager_get_memory_scopes(self->agents));

    self->rooms = clawt_room_manager_new(transcript_dir);

    /*
     * Before the config's rooms are loaded, so a `rooms:` entry named
     * after an agent is refused with the rest rather than after them.
     */
    clawt_room_manager_set_agents(self->rooms, self->agents);
    clawt_room_manager_load(self->rooms, self->config);

    /*
     * And the direct rooms, which nothing in the config names.  They are
     * made on demand, so without this a conversation between two agents
     * was invisible after a restart until they happened to speak again.
     */
    clawt_room_manager_load_direct(self->rooms);

    /*
     * The screen, before any client can ask about it.
     *
     * The observer is given this daemon's context explicitly. It attaches
     * a timer per watched agent, and g_timeout_add() would put those on
     * the global default -- which for an embedded daemon is a loop
     * nobody runs, so the preview would show its first frame and never
     * move again with nothing logged to say why.
     */
    {
        g_autofree gchar *frame_dir =
            g_build_filename(self->state_dir, "frames", NULL);

        self->observer = clawt_observer_new(frame_dir, self->main_context);
    }

    self->takeover = clawt_takeover_new();
    clawt_takeover_set_context(self->takeover, self->main_context);

    g_signal_connect(self->observer, "frame",
                     G_CALLBACK(clawt_daemon_on_observer_frame), self);
    g_signal_connect(self->observer, "failed",
                     G_CALLBACK(clawt_daemon_on_observer_failed), self);
    g_signal_connect(self->takeover, "changed",
                     G_CALLBACK(clawt_daemon_on_takeover_changed), self);

    self->tasks = clawt_task_manager_new();
    self->guard = clawt_loop_guard_new();
    self->usage = clawt_usage_new();
    /*
     * On disk, under the state directory the daemon holds the lock on:
     * a run spanning a restart is still its routine's bill.
     */
    {
        g_autofree gchar *sources_path =
            g_build_filename(self->state_dir, "task-sources.tsv", NULL);

        self->task_sources = clawt_task_sources_new(sources_path);
    }

    /*
     * Before anything connects to ::task-changed: the tasks the last
     * daemon left are restored without a word, so none of them is
     * reported, settled or raised a second time.
     */
    /*
     * The task store is read back whole next, and the revisions opened:
     * both side by side, off the main thread, with systemd told the
     * start is moving as each lands (VENTURE #718, #726).  Taken up here
     * in the order they always were.
     */
    clawt_sd_notify_extend_start(self->sd_notify);
    {
        g_autoptr(ClawtDaemonStartStores) opened =
            clawt_daemon_start_stores_open(self);

        clawt_daemon_tasks_setup(self, opened);

        /*
         * Before any agent starts: a team's first container asks the
         * store for the team's SELinux level, and the store is tasks.db.
         */
        clawt_daemon_selinux_setup(self);
        clawt_daemon_revisions_setup(self, opened);
    }
	{
		GPtrArray *loaded = clawt_agent_manager_list(self->agents);
		guint index;

		/* This precedes routine catch-up, listeners and agent autostart. */
		for (index = 0; loaded != NULL && index < loaded->len; index++)
			prime_agent_usage(self, clawt_agent_get_id(g_ptr_array_index(loaded, index)));
	}
    configure_limits(self);

    /* It works on the context it is made under, so that is named. */
    g_main_context_push_thread_default(self->main_context);
    self->notifier = clawt_notifier_new(self->config);
    g_main_context_pop_thread_default(self->main_context);

    clawt_daemon_hold_start(self);

    {
        g_autofree gchar *routine_state =
            g_build_filename(self->state_dir, "routines.yaml", NULL);

        self->routines = clawt_routine_runner_new(self->config,
                                                  routine_state);
        clawt_routine_runner_set_run_func(self->routines, run_routine, self);
        clawt_routine_runner_set_withheld_func(self->routines,
                                               routine_agent_withheld, self);
        clawt_routine_runner_set_store(self->routines, self->task_store);
        clawt_routine_runner_set_context_func(self->routines,
                                              clawt_daemon_routine_context,
                                              self);
        clawt_routine_runner_set_incident_func(
            self->routines, clawt_daemon_condition_incident, self);
        clawt_routine_runner_set_disable_func(
            self->routines, clawt_daemon_condition_disable, self);
        clawt_routine_runner_set_fired_func(
            self->routines, clawt_daemon_condition_fired, self);
        /* Caught up and started below, once the tasks are reconciled. */
    }
    clawt_daemon_updates_start(self);
    clawt_daemon_triggers_start(self);
    clawt_daemon_venture_start(self);

    {
        g_autofree gchar *pods =
            clawt_config_get_path_value(self->config, "daemon.automation_dir");
        g_autofree gchar *writer = clawt_daemon_automation_writer(self, pods);
        g_autoptr(GError) local = NULL;

        self->automation = clawt_automation_new(self->bus, self->main_context,
                                                clawt_daemon_pod_action, self);
        if (clawt_config_has_key(self->config, "daemon.pod_module_dir"))
            clawt_automation_set_module_dir(self->automation,
                clawt_config_get_string(self->config,
                                        "daemon.pod_module_dir"));

        /*
         * A failure here disables the automation and nothing else. Pods
         * are a convenience on top of a fleet; a fleet that would not
         * start because one of them had a syntax error would be the
         * convenience taking the thing it decorates down with it.
         */
        if (writer != NULL)
            g_warning("automation: no pod in %s is loaded: %s, and a pod "
                      "file is code the daemon runs; point "
                      "daemon.automation_dir somewhere only you write",
                      pods, writer);
        else if (!clawt_automation_load(self->automation, pods, &local))
            g_warning("automation: %s", local->message);
    }

    /*
     * The manager has emitted `agent-state-changed` since it was
     * written and nothing had ever connected to it, so an agent that
     * crashed produced no event at all: clients found out by polling,
     * and nobody found out at 3am. It is now both an event on the bus
     * and, for the states nobody asked for, a notification.
     */
    g_signal_connect(self->agents, "agent-state-changed",
                     G_CALLBACK(on_agent_state_changed), self);

    /*
     * An agent a reload removed is stopped by the manager, not through
     * clawt_daemon_stop_agent(), so its own socket is closed here too.
     */
    g_signal_connect(self->agents, "agent-removed",
                     G_CALLBACK(on_agent_removed_close_socket), self);
    g_signal_connect(self->agents, "agent-removed",
                     G_CALLBACK(on_agent_removed_announce), self);
    g_signal_connect(self->agents, "agent-added",
                     G_CALLBACK(on_agent_added_keeps_its_machine), self);
    clawt_daemon_tasks_watch_waits(self);
    g_signal_connect(self->tasks, "task-changed",
                     G_CALLBACK(on_task_changed), self);
    g_signal_connect(self->tasks, "task-amended",
                     G_CALLBACK(on_task_amended), self);
    g_signal_connect(self->tasks, "blockers-changed",
                     G_CALLBACK(clawt_daemon_tasks_on_blockers_changed), self);
    g_signal_connect(self->tasks, "review-requested",
                     G_CALLBACK(clawt_daemon_tasks_on_review_requested), self);
    /* VENTURE #491: an inferred result goes to its delegator for review. */
    clawt_task_manager_set_run_func(self->tasks, task_is_a_run, self, NULL);
    clawt_task_manager_set_inferred_reviewer_func(
        self->tasks, clawt_daemon_tasks_inferred_reviewer, self, NULL);
    /*
     * A one-way notice in the task's room is not the assignee's result.
     * The turn's input item is the source, the same one the preamble read.
     */
    clawt_task_manager_set_one_way_turn_func(self->tasks,
                                             task_turn_is_one_way, self,
                                             NULL);

    self->router = clawt_mailbox_router_new(self->agents, self->rooms,
                                            self->guard);
    clawt_mailbox_router_set_event_bus(self->router, self->bus);
    clawt_mailbox_router_set_task_manager(self->router, self->tasks);
    configure_router_limit(self);
    /*
     * The daily caps from figures read on workers, never from the disk
     * on this loop (VENTURE #311): seeded now when a cap is set, read
     * again after each turn (charge_turn_to_task()) and media job.
     */
    clawt_mailbox_router_track_daily_spend(self->router, self->main_context);
    /* Fresh sessions and each session's age (daemon-fresh.c, #225). */
    clawt_daemon_fresh_setup(self);
    clawt_mailbox_router_set_scheduled_task_func(self->router,
                                                 on_task_is_scheduled,
                                                 self);
    /* A replayed fork's history, on its first delivery (#152). */
    clawt_mailbox_router_set_preface_func(self->router,
                                          clawt_daemon_session_preface,
                                          self);
    clawt_mailbox_router_set_transcript_index(self->router,
                                              self->transcripts);
    clawt_daemon_task_scope_setup(self);
    /*
     * And what the fleet said before there was an index to say it into.
     *
     * Only when the index is empty.  Every message from here on is
     * indexed by the router as it is routed, so the one gap is the
     * conversations that predate the index -- and re-walking every room
     * on every start would cost a large fleet seconds of a daemon that
     * answers nothing, to write rows it already has.  Deleting
     * transcripts.db is therefore how a rebuild is asked for, which is
     * also the only way to ask for one that cannot go wrong.
     *
     * The transcripts are already in memory: clawt_room_manager_load()
     * has just read every one of them back through clawt_room_restore().
     */
    if (self->transcripts != NULL) {
        GWeakRef *weak = g_new0(GWeakRef, 1);

        /*
         * Counted on the store writer, and gathered back here only when
         * the index is empty (VENTURE #416): the count is a query, and
         * this is daemon start on the main context.  Held weakly, since
         * the gather lands after this returns and the daemon may be gone.
         */
        g_weak_ref_init(weak, self);
        clawt_transcript_index_seed_queued(self->transcripts,
                                           self->main_context,
                                           gather_transcripts, weak,
                                           free_weak_daemon);
    }

    self->mcp_tools = clawt_mcp_tools_new(self->agents, self->tasks,
                                          self->guard);

    /* a tool an action rule held posts durably too (VENTURE #361) */
    clawt_mcp_tools_set_capture_funcs(self->mcp_tools,
                                      deferred_tool_capture_begin,
                                      deferred_tool_capture_end,
                                      deferred_tool_capture_finish, self);

    /*
     * Every routine room decided from the configuration as soon as the
     * tools exist.  Until then a routine room reads as read-only, which
     * is the safe direction for a turn redelivered from before a restart.
     */
    note_routine_rooms(self);

    /*
     * The daemon is the only thing that knows which context its answers
     * must arrive on, so it says so rather than leaving the tools to take
     * whatever is thread-default when a call comes in.  NULL here would
     * be correct for an embedding host that runs the process default.
     */
    clawt_mcp_tools_set_main_context(self->mcp_tools, self->main_context);

    clawt_mcp_tools_set_project_func(self->mcp_tools,
                                     clawt_daemon_project_place_for_tools,
                                     self);
    clawt_mcp_tools_set_review_func(self->mcp_tools,
                                    clawt_daemon_review_for_tools, self);
    clawt_mcp_tools_set_rank_func(self->mcp_tools,
                                  clawt_daemon_rank_for_tools, self);
    clawt_mcp_tools_set_deliver_reply_func(self->mcp_tools, deliver_for_tools,
                                     self, NULL);

    /*
     * After the router and before anything can fail a task: the desk
     * listens to the task manager from the moment it exists, and a
     * failure before that is one nobody hears about.
     */
    self->incidents = clawt_incident_desk_new(self->config, self->agents,
                                              self->rooms, self->router,
                                              self->tasks);
    clawt_incident_desk_set_event_bus(self->incidents, self->bus);
    clawt_incident_desk_set_routine_hooks(self->incidents,
                                          incident_routine_of,
                                          incident_rerun, self);
    clawt_incident_desk_set_reopen_hook(self->incidents,
                                        clawt_daemon_tasks_reopen_room, self);
    clawt_mcp_tools_set_incident_desk(self->mcp_tools, self->incidents);
    clawt_daemon_tasks_restore_incidents(self);

    /*
     * After the desk is listening: a group this fails is a failure like
     * any other, and it was reported to nobody (#1035).
     */
    clawt_daemon_best_of_resume(self);

    /*
     * After the tools exist, because reload_skills() hands them the
     * library it just built.  Doing it earlier and setting the pointer
     * again here would be the same rule at two call sites, which is how
     * one of them comes to be forgotten.
     */
    clawt_daemon_reload_skills(self);

    /*
     * So an agent's own tool calls land on the same audit trail as a
     * person's.  The client `computer.exec` handler has published one
     * per command since the daemon was written; the tools had no route
     * to a bus at all, so exactly the half somebody would want to look
     * up -- what the agent ran on its own initiative -- was missing.
     */
    clawt_mcp_tools_set_event_bus(self->mcp_tools, self->bus);
    clawt_mcp_tools_set_takeover(self->mcp_tools, self->takeover);
    clawt_mcp_tools_set_room_manager(self->mcp_tools, self->rooms);
    clawt_mcp_tools_set_transcript_index(self->mcp_tools,
                                         self->transcripts);

    /*
     * Where a file an agent sends its operator is kept.
     *
     * Under the daemon's own state directory rather than the exchange:
     * the exchange is mounted into computers and readable by every agent
     * that shares it, and a message's attachment belongs to the
     * conversation rather than to the fleet.
     */
    {
        g_autofree gchar *state_dir =
            clawt_config_get_path_value(self->config, "daemon.state_dir");
        g_autofree gchar *dir = (state_dir != NULL)
            ? g_build_filename(state_dir, "attachments", NULL) : NULL;

        clawt_mcp_tools_set_attachment_dir(self->mcp_tools, dir);
        g_free(self->attachment_dir);
        self->attachment_dir = g_steal_pointer(&dir);
    }

    /*
     * The fleet tools are not offered at all without these, whatever an
     * agent's permissions say -- a library embedded without a daemon has
     * no fleet to add to, and a tool that is listed and then fails
     * teaches an agent to keep trying.
     */
    clawt_mcp_tools_set_create_agent_func(self->mcp_tools,
                                          create_agent_for_tools, self, NULL);
    clawt_mcp_tools_set_create_room_func(self->mcp_tools,
                                         create_room_for_tools, self, NULL);
    clawt_mcp_tools_set_react_func(self->mcp_tools, react_for_tools, self,
                                   NULL);
    clawt_mcp_tools_set_routine_func(self->mcp_tools,
                                     clawt_daemon_routine_for_tools, self,
                                     NULL);
    clawt_mcp_tools_set_routine_runner(self->mcp_tools, self->routines);
    clawt_mcp_tools_set_ask_decision_func(self->mcp_tools,
                                          file_decision_for_tools, self,
                                          NULL);
    clawt_mcp_tools_set_answer_decision_func(self->mcp_tools,
                                             answer_decision_for_tools,
                                             self, NULL);
    clawt_mcp_tools_set_skill_propose_func(self->mcp_tools,
                                           clawt_daemon_skill_propose_for_tools,
                                           self, NULL);
    clawt_mcp_tools_set_image_store(self->mcp_tools, self->vm_images);

    /*
     * Every tool call is reported to the turn watch: it is both the
     * clearest sign of life the daemon gets and the only place a
     * repeated call can be counted.
     */
    clawt_mcp_tools_set_observer(self->mcp_tools, on_tool_call_observed,
                                 self, NULL);

    {
        /*
         * NULL means "search", which is what we want unless the config
         * names a directory.  The environment variable is read by the
         * bridge as part of that search, so it keeps working and keeps
         * its priority over the compiled-in location.
         */
        const gchar *module_dir =
            clawt_config_has_key(self->config, "daemon.pod_module_dir")
            ? clawt_config_get_string(self->config, "daemon.pod_module_dir")
            : NULL;

        self->pod_bridge = clawt_pod_bridge_new(module_dir);
    }

    /*
     * Plugins load before the listeners open, so a plugin that adds a
     * computer backend or a tool is in place before the first agent
     * connects and asks what it can do.
     */
    self->plugins = clawt_plugin_manager_new(self->config);
    clawt_plugin_manager_add_service(self->plugins, "agents",
                                     G_OBJECT(self->agents));
    clawt_plugin_manager_add_service(self->plugins, "rooms",
                                     G_OBJECT(self->rooms));
    clawt_plugin_manager_add_service(self->plugins, "tasks",
                                     G_OBJECT(self->tasks));
    clawt_plugin_manager_add_service(self->plugins, "router",
                                     G_OBJECT(self->router));
    clawt_plugin_manager_add_service(self->plugins, "events",
                                     G_OBJECT(self->bus));
    clawt_plugin_manager_add_service(self->plugins, "config",
                                     G_OBJECT(self->config));
    clawt_plugin_manager_load_all(self->plugins);
    clawt_plugin_manager_attach_bus(self->plugins, self->bus);

    {
        g_autoptr(GPtrArray) providers =
            clawt_plugin_manager_tool_providers(self->plugins);

        clawt_mcp_tools_set_tool_providers(self->mcp_tools, providers);
    }

    self->link_server = clawt_link_server_new(self->link_socket);
    clawt_link_server_set_auth_func(
        self->link_server, clawt_daemon_authenticate_agent, self, NULL);
    g_signal_connect(self->link_server, "link-added",
                     G_CALLBACK(on_link_added), self);
    g_signal_connect(self->link_server, "link-removed",
                     G_CALLBACK(on_link_removed), self);
    g_signal_connect(self->link_server, "message",
                     G_CALLBACK(on_link_message), self);
    g_signal_connect(self->link_server, "step",
                     G_CALLBACK(on_link_step), self);
    g_signal_connect(self->link_server, "failover",
                     G_CALLBACK(on_link_failover), self);
    g_signal_connect(self->link_server, "channel-turn",
                     G_CALLBACK(on_link_channel_turn), self);
    g_signal_connect(self->link_server, "channel-waiting",
                     G_CALLBACK(on_link_channel_waiting), self);
    g_signal_connect(self->link_server, "steered",
                     G_CALLBACK(on_link_steered), self);
    g_signal_connect(self->link_server, "delta",
                     G_CALLBACK(on_link_delta), self);
    g_signal_connect(self->link_server, "reaction",
                     G_CALLBACK(on_link_reaction), self);
    g_signal_connect(self->link_server, "session-dropped",
                     G_CALLBACK(clawt_daemon_on_session_dropped), self);
    g_signal_connect(self->link_server, "session-forked",
                     G_CALLBACK(clawt_daemon_on_session_forked), self);
    g_signal_connect(self->link_server, "matrix-verification",
                     G_CALLBACK(clawt_daemon_on_matrix_verification), self);
    g_signal_connect(self->link_server, "matrix-verify-result",
                     G_CALLBACK(clawt_daemon_on_matrix_verify_result), self);
    g_signal_connect(self->link_server, "matrix-tool-result",
                     G_CALLBACK(clawt_daemon_on_matrix_tool_result), self);
    g_signal_connect(self->link_server, "typing",
                     G_CALLBACK(on_link_typing), self);
    g_signal_connect(self->link_server, "link-contested",
                     G_CALLBACK(on_link_contested), self);

    if (!clawt_link_server_start(self->link_server, error)) {
        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
        return FALSE;
    }

    {
        g_autofree gchar *socket_path =
            clawt_config_daemon_socket_path(self->config);

        self->ipc_server = clawt_ipc_server_new(socket_path);
    }

    clawt_ipc_server_set_handler(self->ipc_server, on_ipc_request, self,
                                 NULL);
    /*
     * A reply waits for the renders its request queued (VENTURE #358):
     * the files are written on the render worker, and a client told
     * "done" reads them next.  And one about a task waits for its row,
     * so that "done" is not said of a change the disk refused (#1023).
     */
    clawt_ipc_server_set_reply_gate(self->ipc_server,
                                    clawt_daemon_render_reply_stamp,
                                    clawt_daemon_reply_gate, self);
    clawt_ipc_server_attach_bus(self->ipc_server, self->bus);

    /*
     * Before any listener binds, so the first network client to say
     * hello can already be a paired device.
     */
    clawt_daemon_devices_start(self);

    /* Before any listener binds, for the same reason: a client's first
     * request may be view.list. */
    clawt_daemon_view_start(self);
    clawt_daemon_calls_start(self);

    {
        g_autoptr(GError) port_error = NULL;
        guint16 port = 0;
        gboolean port_ok = clawt_config_get_port(self->config,
                                                 "daemon.tcp_port", &port,
                                                 &port_error);
        gboolean want_network;

        /*
         * A command-line override replaces the configuration wholesale
         * rather than adding to it.  `clawtillad --bind 10.0.0.5:9000`
         * that also brought up the tailnet address would be listening
         * somewhere the person did not ask for and did not see.
         */
        if (self->bind_override) {
            want_network = self->bind_specs != NULL &&
                           self->bind_specs->len > 0;
        } else {
            gboolean tcp = clawt_config_get_boolean(self->config,
                                                     "daemon.tcp_enabled");

            /*
             * Looked up before deciding, because a token is only worth
             * generating for a listener that will exist: on a machine
             * without Tailscale this whole block is a no-op and writing
             * a secret for it would be litter.
             */
            if (clawt_config_get_boolean(self->config, "daemon.tailscale"))
                tailnet_address = clawt_tailscale_find_address();

            /*
             * A port that is none: an error for the address somebody
             * switched on, and a warning for the tailnet's, which is a
             * convenience and never stops the daemon.
             */
            if (!port_ok && tcp) {
                g_propagate_error(error, g_steal_pointer(&port_error));
                clawt_link_server_stop(self->link_server);

                if (self->main_context != NULL)
                    g_main_context_pop_thread_default(self->main_context);
                return FALSE;
            }

            if (!port_ok && tailnet_address != NULL) {
                g_warning("ipc: %s; not listening on the tailnet",
                          port_error->message);
                g_clear_pointer(&tailnet_address, g_free);
            }

            want_network = tcp || tailnet_address != NULL;
        }

        if (want_network) {
            g_autofree gchar *token = ensure_tcp_token(self, error);

            if (token == NULL) {
                clawt_link_server_stop(self->link_server);

                if (self->main_context != NULL)
                    g_main_context_pop_thread_default(self->main_context);
                return FALSE;
            }

            clawt_ipc_server_set_token(self->ipc_server, token);

            if (self->bind_override) {
                guint spec_index;

                for (spec_index = 0; spec_index < self->bind_specs->len;
                     spec_index++) {
                    const BindSpec *spec =
                        g_ptr_array_index(self->bind_specs, spec_index);

                    /*
                     * Never optional.  Somebody wrote it on a command
                     * line, so a daemon that could not bind it and
                     * carried on regardless would be running somewhere
                     * other than where they asked.
                     */
                    clawt_ipc_server_add_listener(self->ipc_server,
                                                  spec->host, spec->port,
                                                  FALSE);
                }
            } else {
                if (clawt_config_get_boolean(self->config,
                                             "daemon.tcp_enabled")) {
                    const gchar *configured =
                        clawt_config_get_string(self->config,
                                                "daemon.tcp_address");

                    if (configured != NULL && *configured != '\0')
                        clawt_ipc_server_add_listener(self->ipc_server,
                                                      configured, port,
                                                      FALSE);
                }

                if (tailnet_address != NULL)
                    clawt_ipc_server_add_listener(self->ipc_server,
                                                  tailnet_address, port,
                                                  TRUE);
            }

            clawt_ipc_server_set_tls(
                self->ipc_server,
                clawt_config_get_string(self->config, "daemon.tls_cert"),
                clawt_config_get_string(self->config, "daemon.tls_key"));
        }
    }

    if (!clawt_ipc_server_start(self->ipc_server, error)) {
        clawt_link_server_stop(self->link_server);

        if (self->main_context != NULL)
            g_main_context_pop_thread_default(self->main_context);
        return FALSE;
    }

    /*
     * Each agent's own socket is served by this same server, through the
     * agent filter, and the directory they live in is cleared of any a
     * crashed daemon left -- safe now that the operator socket is bound,
     * which proves no other daemon is serving it (daemon-agent-socket.c).
     */
    clawt_daemon_agent_sockets_setup(self);

    /*
     * Announced after the bind, and only if it took.  Saying it first
     * meant a daemon whose tailnet port was already held printed that it
     * was reachable there and then warned that it was not, one line
     * apart.
     *
     * Said at all because a daemon that quietly became reachable from
     * another machine is something a person should learn from its own
     * output rather than from a port scan.
     */
    if (tailnet_address != NULL &&
        clawt_ipc_server_is_listening_on(
            self->ipc_server, tailnet_address,
            (guint16)clawt_config_get_int(self->config, "daemon.tcp_port")))
        g_message("ipc: reachable on the tailnet at %s:%" G_GINT64_FORMAT
                  " -- `clawtilla daemon token` prints the token a remote "
                  "client needs", tailnet_address,
                  clawt_config_get_int(self->config, "daemon.tcp_port"));

    {
        GSource *source = g_timeout_source_new_seconds(SWEEP_INTERVAL_SECONDS);

        /*
         * Attached to the daemon's own context rather than added with
         * g_timeout_add_seconds(), which always uses the default context
         * -- so an embedded daemon's sweep would never run.
         */
        g_source_set_callback(source, on_sweep, self, NULL);
        self->sweep_source_id = g_source_attach(source, self->main_context);
        g_source_unref(source);
    }

    /* The container computers' use and OOM kills; see daemon-usage.c. */
    clawt_daemon_usage_start(self);

    /*
     * The turn budgets, the repeat counter and the steer queue.  Here
     * rather than beside the guard, because this builds a timer of its
     * own and start can still refuse after the components exist -- a
     * timer armed before that point belongs to a daemon that never ran
     * and nothing takes it down again.
     */
    clawt_daemon_turn_setup(self);
    clawt_daemon_reply_parts_setup(self);
    clawt_daemon_tree_setup(self);

    /*
     * After the turn machinery, because the handoff queue drains from
     * clawt_daemon_turn_settle() and setup runs anything that was left
     * queued when this daemon last stopped -- which settles turns.
     */
    clawt_daemon_handoff_setup(self);
    clawt_daemon_search_setup(self);
    clawt_daemon_media_setup(self);
    clawt_daemon_inbox_setup(self);

    /*
     * The read marks, after the rooms are loaded -- the first open of
     * the file seeds a mark at every room's newest message, and a room
     * not yet loaded would be left to count its whole history.
     */
    clawt_daemon_sessions_setup(self);
    clawt_daemon_sessions_restore(self);
    /* After the tasks and the sessions: its sweep asks which are over. */
    clawt_daemon_session_dirs_setup(self);
    clawt_daemon_reads_setup(self);

    /*
     * The notification list, after the bus and the read marks: its
     * notice.list counts unread conversations from the marks, and it
     * starts listening to the bus here.
     */
    clawt_daemon_notices_setup(self);

    /* Deliveries no turn takes, timed from mailbox.delivered (#429). */
    clawt_daemon_untaken_setup(self);
    /*
     * The provenance ledger, after the bus (it listens for
     * computer.exec) and the tools (it hooks their calls).
     */
    clawt_daemon_provenance_setup(self);
    /*
     * Rehearsals (VENTURE #148): the tools' hooks, and what a daemon
     * that stopped mid-rehearsal left, swept.  After the tools and the
     * ledger, which a rehearsal records into.
     */
    clawt_daemon_rehearsal_setup(self);
    /* the ephemeral tools' hooks and the reap-reminder sweep */
    clawt_daemon_ephemeral_setup(self);
    clawt_daemon_office_custodial_setup(self);
    /*
     * Federation before the office, whose people carry the fleet id
     * federation decides.  Its links are dialled from a timer, never from
     * here: daemon start does not wait on the network.
     */
    /* Every LocalAPI call from here on dials the configured tailscaled. */
    clawt_tailscale_set_socket_path(
        clawt_config_get_string(self->config, "daemon.tailscale_socket"));
    clawt_daemon_federation_setup(self);
    /* the office, when office.enabled: after the agents and the bus exist */
    clawt_daemon_office_setup(self);

    /*
     * After the tools exist, whose wait tools it supplies, and after
     * start can no longer refuse: it arms a timer, and one armed by a
     * daemon that never ran is one nothing takes down.
     */
    clawt_daemon_wait_setup(self);

    /*
     * Stuck tasks, after the waits (an agent's activity counts them) and
     * the tasks, which it seeds from; it arms timers, so after start can
     * no longer refuse.
     */
    clawt_daemon_stuck_setup(self);

    /*
     * After the trigger listener, whose Grok routes it answers, and after
     * the tools exist, whose clawtilla_grok_* it supplies.
     */
    clawt_daemon_grok_start(self);

    /*
     * After everything that publishes what it watches -- the router, the
     * tasks, the turns -- and after start can no longer refuse, because
     * it arms a timer.
     */
    clawt_daemon_crosstalk_setup(self);
    clawt_daemon_policy_setup(self);
    clawt_daemon_rebuild_setup(self);
    clawt_daemon_matrix_verify_setup(self);
    clawt_daemon_matrix_tools_setup(self);
    clawt_daemon_idle_setup(self);
    clawt_daemon_memory_review_setup(self);
    clawt_daemon_browser_setup(self);

    /*
     * Started here rather than earlier, because start can still refuse
     * after the components are built -- a second daemon on the same
     * fleet is turned away at the socket.  A timer armed before that
     * point belonged to a daemon that never ran, and nothing would take
     * it down again: clawt_daemon_stop() returns early when `running`
     * was never set.
     *
     * clawt_timeout_add_seconds() rather than g_timeout_add_seconds():
     * the latter attaches to the global default context, so in an
     * embedded daemon this would never fire and every credential would
     * quietly be left to expire.
     */
    self->connector_refresh = clawt_timeout_add_seconds(
        60, on_connector_refresh_tick, self);

    /*
     * Before the autostart idle runs: a confined agent's box binds each
     * connector's own directory, so a credential still in the flat
     * layout would be bound as a file and frozen at the box's start.
     */
    clawt_daemon_connector_migrate_tokens(self);

    /* Stray Matrix token temporaries from a crash, swept on a worker. */
    clawt_daemon_matrix_start(self);

    self->running = TRUE;

    /*
     * The integration broker, when it is on: in the background, so a pull
     * of several hundred megabytes holds nothing up.  Here rather than
     * earlier for the reason the timer above is -- a start refused at the
     * socket must not leave containers behind.
     */
    clawt_daemon_broker_sync(self);
    clawt_daemon_mailserver_sync(self, TRUE);

    /*
     * The one caller with nobody to answer.  Every other site that
     * re-renders the fleet hands the refusals back in its reply; a start
     * has no reply, so it says so on the console -- once, naming every
     * agent, after the per-agent warnings rather than among them.  A
     * start that refused to come up over one operator-typed block would
     * be a far worse failure than a fleet that starts and says which
     * agents are running against a stale config.
     */
    {
        g_autoptr(GPtrArray) refusals = clawt_daemon_render_refusals_new();
        g_autoptr(GString) names = g_string_new(NULL);
        guint refused;

        clawt_daemon_render_all_agents_into(self, refusals);

        for (refused = 0; refused < refusals->len; refused++) {
            RenderRefusal *refusal = g_ptr_array_index(refusals, refused);

            if (names->len > 0)
                g_string_append(names, ", ");

            g_string_append(names, refusal->agent_id);
        }

        if (refusals->len == 1)
            g_warning("%s is starting against the config.yaml it already "
                      "had: clawtilla would not render its files",
                      names->str);
        else if (refusals->len > 1)
            g_warning("%u agents are starting against the config.yaml they "
                      "already had, because clawtilla would not render "
                      "their files: %s", refusals->len, names->str);
    }

    /*
     * Queued, not started.
     *
     * This ran inline, and starting a container agent is a blocking
     * podman request each -- so on a real fleet clawt_daemon_start() sat
     * there for minutes, before the main loop existed.  For that whole
     * window the daemon answered no IPC frame and dispatched no signal
     * source: `agent list` hung with no reply and no error, `kill -TERM`
     * did nothing because the handler could not run, and systemd's stop
     * timed out and escalated to SIGABRT -- so the agents were SIGKILLed
     * rather than stopped, and the daemon dumped core on the way out.
     *
     * The comment immediately below this one records the model cache
     * being moved out of here for the same reason, and the rule was
     * already written down as "an IPC handler must not wait on the
     * network -- nor may daemon start".  It was applied to the caller
     * that had been noticed rather than to the function, so the second
     * blocking thing in the same function was never looked at.
     */
    /* Before what follows asks whether an agent a record names exists. */
    clawt_daemon_renames_resume_stores(self);

    /*
     * Turns the last daemon left cut short, settled before any agent is
     * started: a rerun is queued ahead of anything new, and an
     * interrupted notice is in its room before anybody opens it.
     */
    clawt_daemon_turns_recover_all(self);

    /*
     * After turn recovery, which turns a cut-short turn into a queued
     * item or an interrupted notice: only then can a restored task with
     * nothing carrying it be told apart from one that is waiting.
     */
    clawt_daemon_tasks_reconcile(self);
    clawt_daemon_tasks_start_pruning(self);

    /*
     * Caught up before the tick starts, so a routine whose time passed
     * while the daemon was down is dealt with once rather than found by
     * the first tick and treated as due right now.  Conditional routines
     * are not caught up: a check is not a model wake.
     *
     * And after the reconcile, which fails every task nothing carries.  A
     * run made before it, of an agent the daemon had not opened yet, was
     * such a task: caught up and failed in the same start (VENTURE #1043).
     */
    clawt_routine_runner_catch_up(self->routines);
    clawt_routine_runner_start(self->routines, self->main_context);

    /*
     * The session-directory sweep (VENTURE #213), once the restart's task
     * decisions above have settled: it asks whether each task is
     * terminal, and a task the restart re-queues must read as live.
     */
    clawt_daemon_session_dirs_sweep(self);

    /* Scratch agents a previous daemon made for skill tests: their files. */
    clawt_daemon_skill_tests_sweep(self);

    /* What one of those removals was in the middle of. */
    if (self->state_dir != NULL)
        (void)clawt_matrix_state_tidy(self->state_dir);

    /* Agents removed as the last daemon stopped: their machines and files. */
    clawt_daemon_teardowns_resume(self);

    /*
     * Not before the restored tasks' spend is in (seed_task_spend()):
     * an agent's first turn must be checked against what its task had
     * already cost, and that is read on a worker so the loop is free
     * meanwhile.  The read schedules it when it lands.
     */
    if (self->spend_seed_pending || self->spend_prime_pending)
        self->autostart_after_seed = TRUE;
    else
        autostart_schedule(self);

    /*
     * The model cache is not warmed here.
     *
     * It was, so that the first client to open a model list got the
     * real one -- but that made every daemon start call five provider
     * APIs whether or not anybody was ever going to look, and it made
     * `make test` reach the network from every daemon fixture, which is
     * the one thing the suite is not allowed to do. It is warmed on the
     * first `model.list refresh: true` instead, which is a client
     * actually asking.
     */
    /*
     * From here an agent is added while the daemon serves -- a create, a
     * reload, a scratch, ephemeral or rehearsal agent -- and its mailbox
     * and memory are opened off the daemon's context (VENTURE #416).
     * Not before: the fleet the daemon starts with is read whole, so the
     * turns recovered and the tasks reconciled above saw every record.
     */
    clawt_agent_manager_set_open_deferred(self->agents, TRUE);

    /* each agent's has_avatar, found on a pool thread (VENTURE #416) */
    clawt_daemon_avatar_prime(self);

    clawt_event_bus_emit(self->bus, "daemon.started", NULL);
    g_signal_emit(self, signals[SIGNAL_STARTED], 0);

    if (self->main_context != NULL)
        g_main_context_pop_thread_default(self->main_context);

    return TRUE;
}

/*
 * Lets go of the state directory.  Whoever embeds the daemon may start
 * one again in this process, and flock() is held by the open file: a
 * second descriptor of the same process is refused like anybody else's.
 */
static void
release_state_lock(ClawtDaemon *self)
{
    if (self->state_lock_fd < 0)
        return;

    close(self->state_lock_fd);
    self->state_lock_fd = -1;
}

gboolean
clawt_daemon_start(ClawtDaemon *self, GError **error)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    if (daemon_start(self, error))
        return TRUE;

    /*
     * Every way a start can fail after taking the lock comes through
     * here.  clawt_daemon_stop() is what lets go of it otherwise, and
     * that does nothing for a daemon that never ran, so a start that
     * failed on its socket kept the directory until the process ended
     * (VENTURE #1002).  What the start had already queued is written
     * first: until it lets go, this daemon is the one writing there.
     */
    if (!self->running && self->state_lock_fd >= 0) {
        clawt_store_writer_flush_removals();
        release_state_lock(self);
    }

    return FALSE;
}

void
clawt_daemon_stop(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    if (!self->running)
        return;

    self->running = FALSE;

    /* Said before the teardown below, which holds the loop for a while. */
    clawt_sd_notify_stopping(self->sd_notify);
    g_clear_pointer(&self->sd_notify, clawt_sd_notify_free);

    /*
     * First, and before the fleet is stopped: a pending autostart would
     * otherwise carry on starting agents behind a stop that had already
     * walked past them.
     */
    autostart_cancel(self);
    self->autostart_after_seed = FALSE;
    clawt_daemon_ephemeral_retries_cancel(self);
    clawt_daemon_tasks_seed_cancel(self);
    clawt_daemon_project_prime_cancel(self);

    /*
     * A rename in progress goes through (VENTURE #1023), with a bound: its
     * files move in a moment, and its container's commit may take an hour.
     * While everything it needs is still up -- it may be waiting for a
     * render, and it ends in a reload.  One that outlasts this is taken up
     * by the next daemon from its record.
     */
    if (self->renaming != NULL &&
        (g_hash_table_size(self->renaming) > 0 || self->rename_records > 0)) {
        GMainContext *context = (self->main_context != NULL)
            ? self->main_context : g_main_context_default();
        gint64 deadline = g_get_monotonic_time() +
                          STOP_RENAME_WAIT_SECONDS * G_USEC_PER_SEC;

        while ((g_hash_table_size(self->renaming) > 0 ||
                self->rename_records > 0) &&
               g_get_monotonic_time() < deadline) {
            if (!g_main_context_iteration(context, FALSE))
                g_usleep(10 * 1000);
        }
        if (g_hash_table_size(self->renaming) > 0)
            g_message("a rename is still going on after %d s; the next start "
                      "takes it up", STOP_RENAME_WAIT_SECONDS);
    }

    /*
     * The render worker drained (VENTURE #358): every file a render
     * already decided on is written, before anything below tears down
     * what a reply or a start chained on it would touch.  Its callbacks
     * are released, not run -- nothing starts into a stopping daemon.
     * A fleet re-render still being planned is finished first: the
     * change behind it was already answered (VENTURE #370).
     */
    clawt_daemon_render_fleet_finish(self);
    clawt_daemon_render_teardown(self);

    /*
     * The stop drain and the restart's re-queues (VENTURE #230): both
     * hold sources on the loop that is about to stop being iterated.
     */
    clawt_daemon_drain_cancel(self);
    clawt_daemon_tasks_restart_retry_cancel(self);

    /*
     * The other initiators with it.  Everything here can start new work
     * on its own -- a routine tick, a pod acting on an event, a webhook
     * delivery, a venture poll -- and stop() used to quiesce none of
     * them, so a stopped daemon kept ticking its routines and listening
     * for webhooks for as long as it stayed in the process.  The
     * standalone daemon exits right after and never noticed; the
     * embedded one is exactly the caller stop() exists for.
     *
     * The runner and the automation are stopped here and *released* in
     * release_components(), like the servers.  The trigger and venture
     * helpers release as they stop -- they were written for
     * release_components() and are safe to repeat, so one spelling
     * serves both callers.
     */
    if (self->routines != NULL)
        clawt_routine_runner_stop(self->routines);

    if (self->automation != NULL)
        clawt_automation_stop(self->automation);

    clawt_daemon_grok_stop(self);
    clawt_daemon_held_stop(self);
    clawt_daemon_tasks_unwatch_waits(self);
    clawt_daemon_triggers_stop(self);
    clawt_daemon_venture_stop(self);

    sweep_cancel(self);
    clawt_daemon_usage_stop(self);

    /*
     * Before the fleet is stopped, because a grace timer left armed past
     * this point fires into a daemon that has already dropped the agent
     * manager it would look an agent up in.  The reply parts first: a
     * part still held is a turn's answer, settled while there is still
     * a task manager and a router to settle it with.
     */
    clawt_daemon_reply_parts_teardown(self);
    clawt_daemon_ack_teardown(self);
    clawt_daemon_turn_teardown(self);
    clawt_daemon_sentinel_teardown(self);
    clawt_daemon_tree_teardown(self);
    clawt_daemon_crosstalk_teardown(self);
    clawt_daemon_handoff_teardown(self);
    clawt_daemon_sessions_teardown(self);
    clawt_daemon_session_dirs_teardown(self);
    clawt_daemon_reads_teardown(self);
    clawt_daemon_notices_teardown(self);
    clawt_daemon_untaken_teardown(self);
    clawt_daemon_provenance_teardown(self);
    clawt_daemon_stuck_teardown(self);
    clawt_daemon_wait_teardown(self);
    clawt_daemon_search_teardown(self);
    clawt_daemon_event_reads_teardown(self);
    clawt_daemon_media_teardown(self);
    clawt_daemon_inbox_teardown(self);
    clawt_daemon_policy_teardown(self);
    clawt_daemon_idle_teardown(self);
    clawt_daemon_memory_review_teardown(self);
    clawt_daemon_browser_teardown(self);
    g_clear_pointer(&self->shared_computers, g_hash_table_unref);
    g_clear_pointer(&self->drive_leases, g_hash_table_unref);

    if (self->connector_refresh != NULL) {
        g_source_destroy(self->connector_refresh);
        g_clear_pointer(&self->connector_refresh, g_source_unref);
    }

    clawt_daemon_tasks_stop(self);

    /* Whoever is waiting for a restart that will not happen is told. */
    clawt_daemon_relaunch_teardown(self);

    if (self->agents != NULL)
        clawt_agent_manager_stop_all(self->agents);

    /*
     * The stops that answer later, now that every process has gone: what
     * each still has to do is on this context, and is what answers the
     * request that asked for it.
     */
    stops_land(self);

    clawt_daemon_task_scope_teardown(self);

    /* After the fleet, whose exits are what revoke the broker's tokens. */
    clawt_daemon_egress_stop(self);

    /*
     * The integration broker, after the fleet that used it.  Blocking,
     * like the agents' own computers above: there is no loop left to
     * answer on, and a gateway left running would hold its ports against
     * the next daemon.
     */
    clawt_daemon_broker_stop(self);
    clawt_daemon_mailserver_stop(self);

    if (self->rooms != NULL)
        clawt_room_manager_flush(self->rooms);

    /*
     * Before the IPC server stops: ending the leases answers every
     * remote-view call in flight, and those answers go out through it.
     */
    clawt_daemon_view_stop(self);
    clawt_daemon_calls_stop(self);
    clawt_daemon_attachments_stop(self);

    /* Likewise what another fleet sent and is still being recorded. */
    clawt_daemon_federation_quiesce(self);

    if (self->ipc_server != NULL)
        clawt_ipc_server_stop(self->ipc_server);

    if (self->link_server != NULL)
        clawt_link_server_stop(self->link_server);

    /*
     * A machine still on its way down (VENTURE #1014) is waited for, with
     * a bound: podman gives a container ten seconds, and the files of an
     * agent being removed go after its machine.  Here rather than later,
     * since what follows a machine queues writes the flush below makes.
     * Whatever outlasts it goes on without this daemon.
     */
    {
        GMainContext *context = (self->main_context != NULL)
            ? self->main_context : g_main_context_default();
        gint64 deadline = g_get_monotonic_time() +
                          STOP_MACHINES_WAIT_SECONDS * G_USEC_PER_SEC;

        while (self->machines_down > 0 &&
               g_get_monotonic_time() < deadline) {
            if (!g_main_context_iteration(context, FALSE))
                g_usleep(10 * 1000);
        }
        if (self->machines_down > 0)
            g_message("%u machine%s still going down after %d s; stopping "
                      "anyway", self->machines_down,
                      self->machines_down == 1 ? " is" : "s are",
                      STOP_MACHINES_WAIT_SECONDS);
    }

    /*
     * A direct qemu is a child of this process, not a machine another
     * daemon holds: nothing would find it again, so it ends here
     * (VENTURE #1014).  Nothing is waited for unless one is running.
     */
    clawt_vm_computer_end_qemus(STOP_QEMUS_WAIT_SECONDS);

    /* A session's start or its clear, still on its worker (VENTURE #1032). */
    clawt_daemon_fresh_quiesce(self);

    /*
     * The store writer's jobs first (VENTURE #361): mailbox writes, usage
     * drains, media spend, waited for once nothing is left to push more.
     * Then every drain that has run is landed here, so its turns are
     * tagged now -- the tags go to the ledger's writer, flushed next --
     * rather than on a turn of this context that may never come.
     *
     * Through the rooms, whose lines that found no descriptor or no room
     * on the disk get a last try: every agent and client has let go of
     * its own by now.
     */
    if (self->rooms != NULL)
        clawt_room_manager_flush(self->rooms);
    clawt_store_writer_flush_removals();
    if (self->usage != NULL)
        clawt_usage_land_pending(self->usage);
    g_clear_pointer(&self->turn_replies, g_hash_table_unref);

    /*
     * The usage ledger's queued tags, once no link is left to queue
     * more: they are writes in the state directory too, and a tag still
     * queued when the process exits is never written.
     */
    clawt_usage_ledger_flush();

    /*
     * A checkout tidy still on its worker (VENTURE #430) writes its
     * history line from the loop: waited for, with a bound, so the line
     * is written by this daemon rather than lost with the process.  No
     * new one starts once the daemon is stopping; the next start's sweep
     * finishes what was left.
     */
    {
        GMainContext *context = (self->main_context != NULL)
            ? self->main_context : g_main_context_default();
        gint64 deadline = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;

        while (clawt_daemon_tasks_checkout_tidying(self) &&
               g_get_monotonic_time() < deadline) {
            if (!g_main_context_iteration(context, FALSE))
                g_usleep(10 * 1000);
        }
    }

    if (self->bus != NULL)
        clawt_event_bus_emit(self->bus, "daemon.stopped", NULL);

    /*
     * Last, after the rooms have been flushed and the servers are down:
     * until here this daemon is still the one writing in the state
     * directory, and releasing the lock early would let another take it
     * while the flush was still running.
     *
     * Released explicitly rather than left to process exit, because an
     * embedded host may stop and start the daemon in one process and the
     * second start has to be able to take the lock back.
     */
    release_state_lock(self);

    g_signal_emit(self, signals[SIGNAL_STOPPED], 0);
}

gint
clawt_daemon_run(ClawtDaemon *self)
{
    g_autoptr(GError) error = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), 1);

    /*
     * Here and not in clawt_daemon_start(): an embedding host owns its
     * process, and answering systemd for it is not ours to do.
     */
    if (self->sd_notify == NULL)
        self->sd_notify = clawt_sd_notify_new();

    if (!clawt_daemon_start(self, &error)) {
        g_printerr("clawtillad: %s\n", error->message);
        g_clear_pointer(&self->sd_notify, clawt_sd_notify_free);
        return 1;
    }

    /*
     * READY=1 once the daemon serves, and the watchdog from then
     * (VENTURE #718).  It used to wait for the last autostart agent, and
     * each agent asked systemd for five more minutes: a fleet coming up
     * held the unit in `activating` for as long as that took -- 37
     * minutes on one -- with no watchdog armed, while `systemctl
     * is-active` said down about a daemon already answering clients.
     * The agents still start one after another; that is the fleet's
     * business, reported in each agent's own state.
     */
    clawt_sd_notify_ready(self->sd_notify, self->main_context);

    while (!g_atomic_int_compare_and_exchange(&self->quit_requested,
                                              TRUE, FALSE))
        g_main_context_iteration(self->main_context, TRUE);

    /*
     * The process exits after this stop, so its flushes are bounded
     * (VENTURE #719): a writer stuck in a journald sendmsg() held the
     * stop in clawt_read_store_dispose() until systemd aborted the
     * daemon.  What the writer had not written yet is lost, as it would
     * be in a crash; an embedded host's stop is left unbounded, since
     * its process goes on and may start a daemon on the same files.
     */
    clawt_store_writer_set_flush_limit(self->stop_store_wait_seconds > 0
                                       ? self->stop_store_wait_seconds
                                       : CLAWT_STOP_STORE_WAIT_SECONDS);

    /*
     * The usage ledger's tags have a writer of their own, and its flush
     * in the stop waited without a limit after #719 bounded the store
     * writer's (VENTURE #728): the same bound, for the same reason.
     */
    clawt_usage_ledger_set_flush_limit(self->stop_store_wait_seconds > 0
                                       ? self->stop_store_wait_seconds
                                       : CLAWT_STOP_STORE_WAIT_SECONDS);

    clawt_daemon_stop(self);

    /*
     * Back to waiting in full, for whatever this process does next with
     * the writer -- a test that ran a daemon, or a host that runs
     * another.  clawtillad flushes nothing after this.
     */
    clawt_store_writer_set_flush_limit(0);
    clawt_usage_ledger_set_flush_limit(0);

    /*
     * Stop queued the Grok store's close behind whatever was still
     * queued -- an agent's reply said a moment before the signal -- and
     * returned without waiting, as it must while a loop runs.  None runs
     * now: the process exits next, and an exit would kill the worker in
     * the middle of those writes.  So wait for it here, bounded, since
     * a store stuck on a lock must not keep a stopping daemon alive.
     */
    if (!clawt_daemon_grok_wait_closed(CLAWT_GROK_CLOSE_WAIT_SECONDS *
                                       G_USEC_PER_SEC))
        g_message("grok: the store worker had not finished after %d s; "
                  "exiting anyway", CLAWT_GROK_CLOSE_WAIT_SECONDS);

    return 0;
}

void
clawt_daemon_quit(ClawtDaemon *self)
{
    g_return_if_fail(CLAWT_IS_DAEMON(self));

    g_atomic_int_set(&self->quit_requested, TRUE);
    g_main_context_wakeup(self->main_context);
}

/*
 * An agent whose files this reload could not render is not a failed
 * reload -- the new configuration is in force, and the rest of the fleet
 * is rendered from it -- so it is reported alongside success rather than
 * instead of it: the fleet render is queued (VENTURE #370), and its
 * refusals reach the reply's `refused` list through the reply gate.
 */
static gboolean reload_with(ClawtDaemon *self, gboolean from_saved,
                            GError **error);

gboolean
clawt_daemon_reload_internal(ClawtDaemon *self, GError **error)
{
    return reload_with(self, FALSE, error);
}

gboolean
clawt_daemon_reload_from_saved(ClawtDaemon *self, GError **error)
{
    return reload_with(self, TRUE, error);
}

static gboolean
reload_with(ClawtDaemon *self, gboolean from_saved, GError **error)
{
    /* not the reload every saved setting ends in */
    gboolean asked = !from_saved;
    g_autoptr(ClawtConfig) reloaded = NULL;
    g_autoptr(GHashTable) levels_before = NULL;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    /*
     * A picture put in a workspace by hand is found by the next probe:
     * every has_avatar answer is checked again at its next listing.
     */
    clawt_daemon_avatar_forget_all(self);

    /*
     * Parsed before anything is replaced.  Swapping in a config and then
     * discovering it is malformed would leave the daemon running on half
     * of each.  The file is read after every save already queued has
     * landed, so the reload is of what this daemon last wrote.
     *
     * After a save that landed with nothing queued behind it, the text
     * it wrote is parsed instead (VENTURE #249): the same bytes, without
     * the wait or the read on the main loop.
     */
    if (from_saved && self->config != NULL)
        reloaded = clawt_config_load_as_saved(self->config, NULL);

    if (reloaded == NULL) {
        if (self->config != NULL)
            clawt_config_wait_for_saves(self->config);

        reloaded = clawt_config_load(self->config_path, error);
        from_saved = FALSE;
    }

    if (reloaded == NULL)
        return FALSE;

    clawt_config_set_save_context(reloaded, self->main_context != NULL
        ? self->main_context : g_main_context_default());

    /*
     * Every container's SELinux level as the old config has it, so a
     * reload that moves one can say the container must be recreated --
     * the level is podman's to set at create and nobody's to change
     * after, so without this the edit would look applied and not be.
     */
    levels_before = clawt_daemon_selinux_snapshot(self);

    /*
     * The file as it is being taken up: a hand edit made outside the
     * daemon becomes a version here, since no save of ours saw it.  The
     * text is read here, beside the load, rather than on the revisions
     * thread later: a save landing in between would otherwise be kept as
     * this hand edit, and its own author's record dropped as unchanged.
     */
    if (!from_saved) {
        g_autofree gchar *taken_up = NULL;

        if (g_file_get_contents(self->config_path, &taken_up, NULL, NULL))
            clawt_daemon_revisions_record_text(self, "config", "config",
                                               taken_up,
                                               self->revision_author != NULL
                                                   ? self->revision_author
                                                   : "edit");
    }

    /*
     * And the change notes' snapshot, without a note: a hand edit has
     * nobody to name, and leaving it in the snapshot's past would pin it
     * on whoever saves next.
     */
    clawt_daemon_change_notes_rebase(self);

    /*
     * Dropped rather than rebuilt here: connectors.dir may itself have
     * changed, and nothing needs the catalogue until something asks.
     */
    g_clear_pointer(&self->connector_catalog, g_ptr_array_unref);

    /*
     * Scratch agents are not in the file, so the configuration just read
     * has none: carried over, so a skill test running across a reload
     * keeps its agent.
     */
    {
        ClawtConfig *previous = self->config;

        self->config = g_steal_pointer(&reloaded);
        clawt_daemon_skill_tests_readd(self, previous);
        clawt_daemon_rehearsal_readd(self, previous);
        /*
         * ...and neither are ephemeral agents: carried from memory, which
         * is ahead of their store while its write is queued.
         */
        clawt_daemon_ephemeral_carry(self, previous);
        g_clear_object(&previous);
    }

    configure_limits(self);

    /*
     * The manager holds its own reference, so it has to be pointed at the
     * new configuration and then reconciled.  Without both, a reload
     * changed the daemon's config while the fleet carried on reading the
     * old one -- an added agent never appeared, a removed one never went
     * away, and nothing a reload changed ever took effect.
     */
    clawt_agent_manager_set_config(self->agents, self->config);
    clawt_daemon_search_forget(self, asked);
    clawt_daemon_media_forget(self, asked);
    if (asked)
        clawt_daemon_secret_expire(self);
    clawt_daemon_secret_forget(self);
    clawt_daemon_trigger_secrets_forget(self, asked);
    clawt_daemon_connector_flows_recheck(self, asked);
    /* office.enabled may have changed */
    clawt_daemon_office_reconfigure(self);
    clawt_agent_manager_load(self->agents, NULL);

    /*
     * Container limits, at whichever level the edit changed them, reach
     * the running machines in place -- one inspect each when nothing did.
     */
    clawt_daemon_apply_limits_everywhere(self);

    {
        g_autoptr(GPtrArray) moved =
            clawt_daemon_selinux_changes(self, levels_before);
        guint i;

        /* Said, not raised: the reload itself succeeded. */
        for (i = 0; i < moved->len; i++)
            g_message("config: %s",
                      (const gchar *)g_ptr_array_index(moved, i));
    }

    clawt_room_manager_load(self->rooms, self->config);
    clawt_room_manager_load_direct(self->rooms);
    clawt_daemon_sessions_setup(self);
    clawt_daemon_sessions_restore(self);

    /*
     * The notifier holds a reference too, and this is also when it
     * resolves credentials -- so a token rotated in the file reaches it
     * on a reload rather than on a restart.
     */
    if (self->notifier != NULL)
        clawt_notifier_reload(self->notifier, self->config);

    if (self->routines != NULL)
        clawt_routine_runner_set_config(self->routines, self->config);

    /* A routine added or made read-only by this edit (VENTURE #115). */
    note_routine_rooms(self);

    if (self->incidents != NULL)
        clawt_incident_desk_set_config(self->incidents, self->config);

    /*
     * Rebuilt rather than rescanned, because `skills.dir` and
     * `skills.enabled` are both in the file that just changed.  Keeping
     * the old library would leave it watching a directory nobody has
     * configured any more, which is invisible: every listing would be
     * right about the wrong directory.
     */
    clawt_daemon_reload_skills(self);

    /*
     * And the venture bridge, for the same reason the notifier is
     * reloaded here: its credential is resolved from a file the config
     * names, so a connector added, removed or re-authorised reaches it
     * on a reload rather than on a restart.
     */
    clawt_daemon_venture_sync(self);

    /*
     * Files are re-rendered for running agents too, so a restart picks up
     * the change -- but nothing is restarted here.  A reload that
     * interrupted every agent mid-turn would make editing one description
     * cost the whole fleet's work.
     */
    clawt_daemon_render_fleet_queue(self);

    /* A parent's rules or network may be tighter than its helpers' now. */
    clawt_daemon_ephemeral_judge(self, NULL);

    /* egress.allow is read per connection, so it applies at once. */
    clawt_daemon_egress_refresh_allowlist(self);

    /* broker.enabled turned on or off starts or stops it, in the background. */
    clawt_tailscale_set_socket_path(
        clawt_config_get_string(self->config, "daemon.tailscale_socket"));
    clawt_daemon_broker_sync(self);
    clawt_daemon_mailserver_sync(self, asked);

    /* inboxes added, changed or removed in the file */
    clawt_daemon_inbox_sync(self, asked);

    clawt_event_bus_emit(self->bus, "daemon.reloaded", NULL);
    g_signal_emit(self, signals[SIGNAL_RELOADED], 0);

    return TRUE;
}

gboolean
clawt_daemon_reload(ClawtDaemon *self, GError **error)
{
    return clawt_daemon_reload_internal(self, error);
}


/* ── The client surface ──────────────────────────────────────────── */

/*
 * The schema entry an agent-relative key names, or %NULL for one the
 * schema has never heard of.
 *
 * Found by asking every entry what it is called inside an agent block,
 * because that is the same question clawt_daemon_add_agent_settings()
 * below walks the schema to answer -- and the two have to agree.
 * `mailbox.overflow` in an agent is the schema's
 * `orchestration.mailbox.overflow`, so a lookup that only tried
 * `agents.<key>` would find nothing for exactly the nine options that
 * are settable in two places.
 */
const ClawtSchemaEntry *
clawt_daemon_agent_setting_entry(const gchar *key)
{
    const ClawtSchemaEntry *schema;
    gsize n_entries = 0;
    gsize i;

    if (key == NULL)
        return NULL;

    schema = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        if (g_strcmp0(clawt_config_schema_agent_name(&schema[i]), key) == 0)
            return &schema[i];
    }

    return NULL;
}

/*
 * Whether changing @key reaches a running agent's files and not the
 * session it is in the middle of.
 *
 * An AI CLI reads two things exactly once, when a session starts: the
 * system prompt it is handed, and the tool list it asks its MCP servers
 * for. A setting in that set, changed under a running agent, therefore
 * lands everywhere except the conversation actually happening -- and the
 * agent then reports, accurately, not having what was just granted.
 *
 * The two prefixes were the whole rule and they do not state the set.
 * `chief_of_staff` and `team_role` are the two halves of one condition
 * in clawt_mcp_tools_is_permitted(): between them they decide whether
 * the delegation tool is offered at all, exactly as `tools.manage_fleet`
 * does, and neither of them begins with `tools.`. So a chief granted its
 * role while it ran got the gate, the files and the TOOLS.org region,
 * kept a session that had already listed its tools, and nothing said so.
 * Which is how a bug report gets answered with an instruction to flip a
 * switch that was flipped before it was read.
 *
 * Named here rather than derived, because nothing in the schema records
 * "read once per session" -- it is a property of the CLI on the other
 * side, not of the option.
 *
 * One answer for every key on it, though the remedy differs and the
 * clients say so: a tool list is read at session start, so a restart is
 * enough, while a resumed session is never handed a system prompt at
 * all and only `agent reset` applies a `persona.` change.
 */
gboolean
clawt_daemon_setting_needs_a_new_session(const gchar *key)
{
    static const gchar *const session_scoped[] = {
        /* Both gate NEEDS_ASSIGNMENT, which decides the tool list. */
        "chief_of_staff",
        "team_role",

        /*
         * Read by libreclaw's router at process start and skipped by
         * its hot reload, so a change lands in config.yaml and reaches
         * nothing until the agent restarts -- and the restart is the
         * moment the re-keying happens, so "needs a new session" is
         * literally what a mode change means.
         */
        "session.routing_mode",

        /*
         * The sandbox is built when the child is spawned and the child
         * is already running inside -- or outside -- one.  Saying so is
         * the difference between "saved" and an agent that is still
         * unconfined an hour later.
         */
        "runtime.confine",
        "runtime.confine_paths",

        /*
         * The network namespace is made when the child is spawned, and
         * the broker's token is minted for that process.
         */
        "runtime.network",

        /*
         * The PreToolUse hook, including --offline-reads, is written
         * when the session starts (write_claude_settings) and not again
         * until the next one. A rule change reaches the files at once
         * and the hook only then, so Read, Glob, Grep and LS keep the
         * allowance they were started with. federation.enabled also
         * drops --offline-reads
         * (clawt_policy_agent_reads_without_daemon) but it is a fleet
         * key and never arrives here.
         */
        "policy.rules",

        /*
         * TOOLS.org is part of the system prompt, which a resumed
         * session never re-reads. prompt.tools_listing changes that
         * region, so the running process keeps the listing it started
         * with until it is started again.
         */
        "prompt.tools_listing",

        /*
         * The CLI's tool flags are fixed when it is spawned, and the
         * prompt that tells a confined agent where its files are is part
         * of an identity a resumed session never re-reads (VENTURE #431).
         */
        "computer.confine_tools"
    };
    gsize i;

    if (key == NULL)
        return FALSE;

    if (g_str_has_prefix(key, "tools.") || g_str_has_prefix(key, "persona."))
        return TRUE;

    for (i = 0; i < G_N_ELEMENTS(session_scoped); i++) {
        if (g_strcmp0(key, session_scoped[i]) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Every per-agent option, with the value this agent has for it.
 *
 * Walked from the schema rather than listed, which is the same rule the
 * integrations and the starter config already follow: a hand-written list
 * of an option's keys drifts silently, and the symptom is a setting that
 * is accepted, reported as saved, and then ignored at the default.
 *
 * Reported as strings throughout. A client puts these into form fields
 * and hands them back to `agent.set`, which parses them against the same
 * schema -- so a second opinion here about what an integer looks like
 * would be a second parser to disagree with.
 */
void
clawt_daemon_add_agent_settings(JsonBuilder *builder, ClawtAgent *agent)
{
    ClawtAgentConfig *config = clawt_agent_get_config(agent);
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                       g_free, NULL);
    const ClawtSchemaEntry *schema;
    gsize n_entries = 0;
    gsize i;

    schema = clawt_config_schema_get(&n_entries);

    json_builder_set_member_name(builder, "settings");
    json_builder_begin_object(builder);

    for (i = 0; i < n_entries; i++) {
        const ClawtSchemaEntry *entry = &schema[i];
        const gchar *key;

        /*
         * What this option is called inside an agent block, or nothing
         * if it is not settable there. The rule lives in the schema so
         * that a client building an editor derives the same set -- it
         * did not, once, and the daemon and the web client disagreed
         * about whether nine options existed.
         */
        key = clawt_config_schema_agent_name(entry);

        if (key == NULL)
            continue;

        /*
         * Two entries resolving to one agent-relative name would emit
         * the member twice, and json-glib keeps the last -- the same
         * silent overwrite this project already refuses in generated
         * YAML.
         */
        if (g_hash_table_contains(seen, key)) {
            g_warning("agent.show: two schema keys claim '%s'; "
                      "reporting the first", key);
            continue;
        }

        g_hash_table_add(seen, g_strdup(key));

        json_builder_set_member_name(builder, key);

        if (entry->type == CLAWT_SCHEMA_SECRET) {
            g_autoptr(ClawtSecretRef) secret =
                clawt_agent_config_get_secret(config, key);

            /*
             * Whether one is configured, never what it is. A client
             * needs only that much to offer replacing it, and a value
             * put into an IPC response is a value in every client's
             * memory and in every transcript of this exchange.
             */
            json_builder_add_string_value(builder,
                                          secret != NULL ? "(set)" : "");
            continue;
        }

        switch (entry->type) {
        case CLAWT_SCHEMA_BOOLEAN:
            json_builder_add_string_value(
                builder,
                clawt_agent_config_get_boolean(config, key) ? "true" : "false");
            break;

        case CLAWT_SCHEMA_INT: {
            g_autofree gchar *text = g_strdup_printf(
                "%" G_GINT64_FORMAT, clawt_agent_config_get_int(config, key));

            json_builder_add_string_value(builder, text);
            break;
        }

        case CLAWT_SCHEMA_ENUM: {
            const gchar *nick = clawt_agent_config_get_string(config, key);

            json_builder_add_string_value(builder, nick != NULL ? nick : "");
            break;
        }

        case CLAWT_SCHEMA_STRING_LIST: {
            g_auto(GStrv) values =
                clawt_agent_config_get_string_list(config, key);
            /*
             * A command's argv is shown as the line that splits back into
             * it: joined with commas it would be saved back split on
             * spaces, and an argument holding a space would come apart.
             */
            g_autofree gchar *joined =
                (entry->flags & CLAWT_SCHEMA_FLAG_ARGV)
                ? clawt_command_line_join((const gchar * const *)values)
                : (values != NULL) ? g_strjoinv(", ", values) : NULL;

            json_builder_add_string_value(builder,
                                          joined != NULL ? joined : "");
            break;
        }

        default: {
            const gchar *value = clawt_agent_config_get_string(config, key);

            json_builder_add_string_value(builder, value != NULL ? value : "");
            break;
        }
        }
    }

    /*
     * The fallback list, in the spelling agent.set takes back.  A list
     * of mappings has no agent-relative name, so the walk above skips
     * it; without this a client's editor would open empty and saving
     * the page would write the empty list over the real one.
     */
    {
        g_autoptr(GPtrArray) fallbacks = clawt_agent_config_get_fallbacks(config);
        g_autofree gchar *spelled = clawt_model_fallback_list_to_string(fallbacks);

        json_builder_set_member_name(builder, "model.fallbacks");
        json_builder_add_string_value(builder, spelled);
    }

    json_builder_end_object(builder);
}

/*
 * An answered decision goes back to whoever asked.
 *
 * Without this the inbox is a suggestion box: the operator answers into
 * the void and the agent never learns.  Sent as an ordinary message so
 * it arrives through the machinery everything else uses and costs the
 * agent a turn, which is the point -- an answer that did not interrupt
 * anything would not change what the agent does next.
 *
 * From `user`, because it *is* from the person, and carrying the task
 * id so an answer arriving after the agent has moved on can still be
 * attached to what it was about.  Depth 0: this starts a new exchange
 * rather than continuing the one that raised the question, and stamping
 * it deeper would spend the hop budget on the operator's own reply.
 */
void
clawt_daemon_deliver_decision_answer(ClawtDaemon *self,
                                     ClawtDecision *decision)
{
    g_autofree gchar *body = NULL;
	g_autofree gchar *question = NULL;
	g_autofree gchar *fallback = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *agent;

    if (self->router == NULL || decision == NULL)
        return;

    agent = clawt_decision_get_agent(decision);

    if (agent == NULL || *agent == '\0')
        return;

    /*
     * The clock starts again with whatever was left.  Clamped at zero in
     * the watch itself, because a resolve can arrive for a card the
     * current turn never opened -- the stale cleanup after an interrupt
     * does exactly that.
     */
    clawt_daemon_turn_release(self, agent);

    /*
     * The question is repeated back.  The agent asked it some time ago
     * and may have handled a hundred messages since; an answer of
     * "after the release" with nothing around it is unattributable.
     */
	/*
	 * The question and the default are the agent's own words, quoted
	 * inside a notice sent as the operator -- whose messages the router
	 * delivers as written -- so they are escaped here.
	 */
	question = clawt_preamble_escape(clawt_decision_get_question(decision));
	fallback = clawt_preamble_escape(clawt_decision_get_default(decision));

    /*
     * Answered by an agent -- the delegator it was routed to, or one
     * with the CLI in its shell (VENTURE #977): the answer is that
     * agent's words, so it is escaped as theirs, attributed to
     * them, and sent by the system into the conversation the work is
     * in -- the task's own room when it has one, else the room the two
     * share -- rather than as the operator, who did not say it.
     */
    if (clawt_decision_get_answered_by(decision) != NULL) {
        const gchar *by = clawt_decision_get_answered_by(decision);
        ClawtTask *task = (self->tasks != NULL)
            ? clawt_task_manager_get(self->tasks,
                                     clawt_decision_get_task(decision))
            : NULL;
        ClawtRoom *room = NULL;
        g_autoptr(ClawtMessage) message = NULL;
        g_autofree gchar *answer =
            clawt_preamble_escape(clawt_decision_get_answer(decision));

        if (task != NULL && clawt_task_get_thread_room(task) != NULL)
            room = clawt_room_manager_get(self->rooms,
                                          clawt_task_get_thread_room(task));
        /* Only a room the asker is in (VENTURE #87). */
        if (room != NULL && !clawt_room_has_member(room, agent))
            room = NULL;
        if (room == NULL)
            room = clawt_room_manager_get_direct(self->rooms, by, agent);

        /*
         * The notice carries the task's id, so while the task is open and
         * the asker is its assignee the turn it starts is a turn of the
         * task, and what it ends with is the result -- the rule a wait's
         * notice in the task's room follows too (VENTURE #193).  It used
         * to say the exchange was closed, which was true only once the
         * task had settled.
         */
        body = g_strdup_printf(
            "[clawtilla] Your decision was answered by '%s'%s.\n\n"
            "You asked: %s\n"
            "The answer is: %s\n\n"
            "This replaces the default you said you would take (%s). If you "
            "have already acted on that default, say so rather than silently "
            "redoing the work. %s",
            by, g_strcmp0(clawt_decision_get_routed_to(decision), by) == 0
                ? ", who delegated this work to you" : "",
            question != NULL ? question : "",
            answer != NULL ? answer : "",
            fallback != NULL ? fallback : "none stated",
            (task != NULL &&
             clawt_task_state_is_active(clawt_task_get_state(task)) &&
             g_strcmp0(clawt_task_get_assignee(task), agent) == 0)
                ? "This turn is a turn of that task: your final message "
                  "becomes its result and the delegator is notified, "
                  "unless you call clawtilla_task_progress to keep it "
                  "open."
                : "This notice closes the exchange; act on it with your "
                  "tools.");

        message = clawt_message_new(clawt_room_get_id(room),
                                    CLAWT_SYSTEM_SENDER, body);
        clawt_message_set_task_id(message, clawt_decision_get_task(decision));
        clawt_message_set_depth(message, 0);
        clawt_message_set_invites_reply(message, FALSE);
        clawt_message_set_only_for(message, agent);
        /* The answer the agent is waiting on: never held for a digest. */
        clawt_message_set_priority(message, CLAWT_PRIORITY_HIGH);

        if (clawt_mailbox_router_send(self->router, message, &error) < 0)
            g_warning("decisions: could not tell %s its answer: %s", agent,
                      error != NULL ? error->message : "unknown");
        return;
    }

    body = g_strdup_printf(
        "[clawtilla] Your decision was answered.\n\n"
        "You asked: %s\n"
        "The answer is: %s\n\n"
        "This replaces the default you said you would take (%s). If you "
        "have already acted on that default, say so rather than silently "
        "redoing the work.",
        question != NULL ? question : "",
        clawt_decision_get_answer(decision),
        fallback != NULL ? fallback : "none stated");

    if (clawt_mailbox_router_send_to(self->router, "user", agent, body,
                                     clawt_decision_get_task(decision),
                                     0, &error) < 0)
        g_warning("decisions: could not tell %s its answer: %s", agent,
                  error != NULL ? error->message : "unknown");
}

/*
 * One decision on the wire.
 *
 * `urgent` and `settled_by_default` are computed here rather than left
 * to each client, because both are the same rule about the same clock
 * and two clients each deriving them would differ exactly once -- on
 * the item whose deadline had just passed, which is the one that
 * matters.  The raw deadline goes too, so a client can still say when.
 */
void
clawt_daemon_add_decision_object(JsonBuilder   *builder,
                                 ClawtDecision *decision,
                                 gint64         now)
{
    const gchar * const *options = clawt_decision_get_options(decision);

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, clawt_decision_get_id(decision));

    json_builder_set_member_name(builder, "agent");
    json_builder_add_string_value(builder,
                                  clawt_decision_get_agent(decision));

    json_builder_set_member_name(builder, "question");
    json_builder_add_string_value(builder,
                                  clawt_decision_get_question(decision));

    /* Said, so a client can: the unmasked text is decision.reveal's. */
    json_builder_set_member_name(builder, "masked");
    json_builder_add_boolean_value(builder,
                                   clawt_decision_is_masked(decision));

    json_builder_set_member_name(builder, "options");
    json_builder_begin_array(builder);

    {
        guint i;

        for (i = 0; options != NULL && options[i] != NULL; i++)
            json_builder_add_string_value(builder, options[i]);
    }

    json_builder_end_array(builder);

    json_builder_set_member_name(builder, "default");
    json_builder_add_string_value(builder,
                                  clawt_decision_get_default(decision));

    json_builder_set_member_name(builder, "default_reason");
    json_builder_add_string_value(
        builder, clawt_decision_get_default_reason(decision));

    json_builder_set_member_name(builder, "task");
    json_builder_add_string_value(builder,
                                  clawt_decision_get_task(decision));

    json_builder_set_member_name(builder, "answer");
    json_builder_add_string_value(builder,
                                  clawt_decision_get_answer(decision));

    json_builder_set_member_name(builder, "reversible_until");
    json_builder_add_int_value(
        builder, clawt_decision_get_reversible_until(decision));

    json_builder_set_member_name(builder, "created_at");
    json_builder_add_int_value(builder,
                               clawt_decision_get_created_at(decision));

    json_builder_set_member_name(builder, "state");
    json_builder_add_int_value(builder,
                               (gint)clawt_decision_get_state(decision));

    json_builder_set_member_name(builder, "urgent");
    json_builder_add_boolean_value(builder,
                                   clawt_decision_is_urgent(decision, now));

    json_builder_set_member_name(builder, "settled_by_default");
    json_builder_add_boolean_value(
        builder, clawt_decision_default_has_taken_effect(decision, now));

    /*
     * Who it was put to first, and who answered, only when there is one
     * -- a client draws clawt_decision_routed_label() from the pair.
     */
    if (clawt_decision_get_routed_to(decision) != NULL) {
        json_builder_set_member_name(builder, "routed_to");
        json_builder_add_string_value(builder,
                                      clawt_decision_get_routed_to(decision));
    }

    if (clawt_decision_get_answered_by(decision) != NULL) {
        json_builder_set_member_name(builder, "answered_by");
        json_builder_add_string_value(
            builder, clawt_decision_get_answered_by(decision));
    }

    /*
     * Where it was asked (null when nobody could say), where a person
     * settled it, and when -- what the inline view in the chat needs to
     * draw the same record the inbox lists.
     */
    json_builder_set_member_name(builder, "room");
    json_builder_add_string_value(builder, clawt_decision_get_room(decision));

    json_builder_set_member_name(builder, "settled_via");
    json_builder_add_string_value(builder,
                                  clawt_decision_get_settled_via(decision));

    json_builder_set_member_name(builder, "answered_at");
    json_builder_add_int_value(builder,
                               clawt_decision_get_answered_at(decision));

    /*
     * What kind of question it is, for the one kind a client draws on
     * its own: a rebuild request, with what it destroys in a member of
     * its own so it can be shown as a warning rather than lost in the
     * question's last paragraph.  Read back from the question, which
     * is where the loss was written when it was asked.
     */
    if (g_str_has_prefix(clawt_decision_get_id(decision),
                         CLAWT_REBUILD_DECISION_PREFIX)) {
        const gchar *question = clawt_decision_get_question(decision);
        const gchar *loss = question != NULL
            ? g_strrstr(question, CLAWT_REBUILD_LOSS_MARKER) : NULL;

        json_builder_set_member_name(builder, "kind");
        json_builder_add_string_value(builder, "rebuild");

        if (loss != NULL) {
            json_builder_set_member_name(builder, "loses");
            json_builder_add_string_value(
                builder, loss + strlen(CLAWT_REBUILD_LOSS_MARKER));
        }
    }

    json_builder_end_object(builder);
}

/*
 * Whether stopping this agent's machine destroys it.
 *
 * `computer.container.keep` is false by default, and container_stop()
 * removes the container when it is -- so a Stop is a Stop for a VM and a
 * Stop-and-delete for a container. Answered in one place because the
 * listing has to say it *before* somebody presses the button and the
 * stop handler has to report it afterwards, and two readings of one
 * setting is how those two would come to disagree.
 */
gboolean
clawt_daemon_computer_stop_removes(ClawtAgentConfig *config)
{
    ClawtComputerType type;

    if (config == NULL)
        return FALSE;

    type = (ClawtComputerType)clawt_agent_config_get_enum(config,
                                                          "computer.type");

    if (type == CLAWT_COMPUTER_CONTAINER)
        return !clawt_agent_config_get_boolean(config,
                                               "computer.container.keep");

    if (type == CLAWT_COMPUTER_DISTROBOX)
        return !clawt_agent_config_get_boolean(config,
                                               "computer.distrobox.keep");

    return FALSE;
}

void
clawt_daemon_add_agent_object(ClawtDaemon *self, JsonBuilder *builder,
                              ClawtAgent *agent)
{
    ClawtAgentConfig *config = clawt_agent_get_config(agent);
    g_autofree gchar *caps = NULL;
    ClawtMailbox *mailbox;

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, clawt_agent_get_id(agent));

    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder, clawt_agent_get_name(agent));

    if (clawt_agent_get_description(agent) != NULL) {
        json_builder_set_member_name(builder, "description");
        json_builder_add_string_value(builder,
                                      clawt_agent_get_description(agent));
    }

    json_builder_set_member_name(builder, "state");
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(CLAWT_TYPE_AGENT_STATE,
                                    clawt_agent_get_state(agent)));

    if (clawt_agent_get_status_detail(agent) != NULL) {
        json_builder_set_member_name(builder, "detail");
        json_builder_add_string_value(builder,
                                      clawt_agent_get_status_detail(agent));
    }

    caps = clawt_flags_to_string(CLAWT_TYPE_AGENT_CAPS,
                                 clawt_agent_get_caps(agent));
    json_builder_set_member_name(builder, "caps");
    json_builder_add_string_value(builder, caps);

    json_builder_set_member_name(builder, "chief_of_staff");
    json_builder_add_boolean_value(builder,
                                   clawt_agent_is_chief_of_staff(agent));

    /* ephemeral, parent, ephemeral_since, awaiting_reap (0.55.0) */
    if (config != NULL)
        clawt_daemon_ephemeral_add_members(config, builder);

    /*
     * Which room the operator's conversation with this agent is.
     *
     * Reported rather than derived, because how a direct room is named
     * is the daemon's business and a client that takes "dm:a:b" apart
     * breaks when that changes -- the comment saying so is already in
     * clawt-window.c.  A client needs it to tell a message meant for the
     * person from the fleet's own peer traffic, and it needs it for
     * agents it has *never opened*, which is exactly the agent an unread
     * count exists for.  Asking room.history would resolve one agent and
     * create the room as a side effect.
     */
    {
        g_autofree gchar *dm =
            clawt_room_manager_direct_id("user", clawt_agent_get_id(agent));

        json_builder_set_member_name(builder, "dm_room");
        json_builder_add_string_value(builder, dm);
    }

    /*
     * How the agent looks, for the clients that draw a face beside its
     * turns.  Both keys were declared in the schema from the beginning
     * and read by nothing at all -- a config surface that existed and
     * reached no code, which is the same "no caller" gap this codebase
     * has already found twice.
     *
     * Neither is required: a client with neither derives the initials
     * and a colour from the name, which is what makes an avatar cost
     * nothing to have and these two an improvement rather than a
     * prerequisite.
     */
    clawt_daemon_add_string_member(
        builder, "avatar", clawt_agent_config_get_string(config, "avatar"));
    clawt_daemon_add_string_member(
        builder, "color", clawt_agent_config_get_string(config, "color"));

    /*
     * The face, already decided (0.53.0).  `face` is what to draw -- a
     * shape name, or `initials` -- resolved here so a client on an older
     * or newer build draws what this daemon decided rather than what its
     * own copy of the shape table would pick.  `face_configured` is the
     * raw setting, for a picker to show "automatic" as selected, and
     * `color_resolved` the colour the face is painted in when none is
     * set, so no client has to know how a tone is derived.
     */
    {
        const gchar *agent_id = clawt_agent_config_get_id(config);
        const gchar *face = clawt_agent_config_get_string(config, "face");

        clawt_daemon_add_string_member(
            builder, "face", clawt_face_resolve_name(agent_id, face));
        clawt_daemon_add_string_member(builder, "face_configured", face);
        clawt_daemon_add_string_member(
            builder, "color_resolved",
            clawt_avatar_color(agent_id, NULL,
                               clawt_agent_config_get_string(config,
                                                             "color")));
    }

    /*
     * Whether `agent.avatar` has anything to hand back, so a client
     * knows whether to ask for it at all -- a request for bytes that do
     * not exist is one round trip spent finding that out, on every
     * agent, every time a list is drawn.
     *
     * Never the raw "avatar" string above: that is the *setting*, and an
     * agent with none configured can still have a picture through
     * auto-detection.  This is the answer clawt_avatar_resolve_path()
     * would give, kept by the daemon (clawt_daemon_avatar_known()) so a
     * listing does no stat() on the daemon's context (VENTURE #416) --
     * no bytes read and no etag computed, which is why the etag is only
     * ever reported by `agent.avatar` itself.
     */
    json_builder_set_member_name(builder, "has_avatar");
    json_builder_add_boolean_value(
        builder, clawt_daemon_avatar_known(self, clawt_agent_get_id(agent),
                                           config));

    /*
     * Reported so a client can show it beside chief_of_staff. The two
     * are separate settings and the obvious-sounding one is not the one
     * that grants the tool -- which is how somebody enabled the wrong
     * switch and was told by their own agent that it could not create
     * agents.
     */
    /*
     * The team and the standing in it, so a client can group the sidebar
     * and an inspector can show what an agent may assign.
     */
    json_builder_set_member_name(builder, "team");
    json_builder_add_string_value(
        builder, clawt_agent_config_get_string(clawt_agent_get_config(agent),
                                               "team"));

    json_builder_set_member_name(builder, "team_role");
    json_builder_add_string_value(
        builder,
        clawt_team_role_of(clawt_agent_get_config(agent)) == CLAWT_TEAM_LEAD
            ? "lead" : "member");

    /* agents.steer, for the clients' agent settings. */
    json_builder_set_member_name(builder, "steer");
    json_builder_add_string_value(
        builder, clawt_steer_policy_nick((ClawtSteerPolicy)
            clawt_agent_config_get_enum(clawt_agent_get_config(agent),
                                        "steer")));

    /*
     * crosstalk_summary as this agent resolves it -- its own value, or
     * the fleet's -- for the clients' agent settings.
     */
    json_builder_set_member_name(builder, "crosstalk_summary");
    json_builder_add_string_value(
        builder, clawt_crosstalk_summary_nick((ClawtCrosstalkSummary)
            clawt_agent_config_get_enum(clawt_agent_get_config(agent),
                                        "crosstalk_summary")));

    /* crosstalk_summary_to likewise (since 0.33.0). */
    json_builder_set_member_name(builder, "crosstalk_summary_to");
    json_builder_add_string_value(
        builder, clawt_crosstalk_summary_to_nick((ClawtCrosstalkSummaryTo)
            clawt_agent_config_get_enum(clawt_agent_get_config(agent),
                                        "crosstalk_summary_to")));

    json_builder_set_member_name(builder, "manage_fleet");
    json_builder_add_boolean_value(
        builder, clawt_agent_config_get_boolean(clawt_agent_get_config(agent),
                                                "tools.manage_fleet"));

    json_builder_set_member_name(builder, "connected");
    json_builder_add_boolean_value(
        builder, clawt_agent_get_link(agent) != NULL &&
                 clawt_link_is_open(clawt_agent_get_link(agent)));

    json_builder_set_member_name(builder, "computer");
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(
                     CLAWT_TYPE_COMPUTER_TYPE,
                     clawt_agent_config_get_enum(config, "computer.type")));

    /*
     * Whether that type has a machine of its own to power on and off,
     * and whether stopping it destroys it.
     *
     * Reported rather than worked out from the type by each client.
     * Which types have a machine is a library question --
     * clawt_computer_type_has_machine() -- and a client answering it
     * from a list of its own would offer Stop on a backend added later,
     * or fail to, with nothing to say which. `computer_stop_removes` has
     * to be known *before* the button is pressed: for a container the
     * contents do not come back.
     *
     * Flat, beside `computer`, rather than nested under it. The first
     * draft made `computer` an object and json-glib kept the *last* of
     * the two members with that name -- so the object was silently
     * discarded, and the only reason it showed up at all was a client
     * reading a string where an object was expected.
     */
    json_builder_set_member_name(builder, "computer_machine");
    json_builder_add_boolean_value(
        builder, clawt_computer_type_has_machine(
                     (ClawtComputerType)clawt_agent_config_get_enum(
                         config, "computer.type")));

    /*
     * And whether there could be a screen, for the same reason and from
     * the same kind of predicate: a client deciding for itself which
     * types have one would draw a Screen tab on a backend that has none.
     */
    json_builder_set_member_name(builder, "computer_screen");
    json_builder_add_boolean_value(
        builder, clawt_computer_type_has_screen(
                     (ClawtComputerType)clawt_agent_config_get_enum(
                         config, "computer.type")));

    /* The Computer page draws a Browser view from this, computer or not. */
    json_builder_set_member_name(builder, "browser");
    json_builder_add_string_value(builder, clawt_enum_to_nick(
        CLAWT_TYPE_BROWSER_MODE, clawt_agent_config_get_enum(config, "browser.mode")));

    json_builder_set_member_name(builder, "computer_stop_removes");
    json_builder_add_boolean_value(builder,
                                   clawt_daemon_computer_stop_removes(config));

    /*
     * When the machine starts, for each type where that is a choice; left
     * out where it is not, so no client offers a setting nothing reads.
     */
    if (clawt_computer_type_starts_lazily(
            (ClawtComputerType)clawt_agent_config_get_enum(config,
                                                           "computer.type"))) {
        json_builder_set_member_name(builder, "computer_start");
        json_builder_add_string_value(
            builder, clawt_enum_to_nick(
                         CLAWT_TYPE_COMPUTER_START,
                         clawt_agent_config_get_enum(config,
                                                     "computer.start")));
    }

    /*
     * The podman limits, for both kinds of podman machine. Strings, and
     * empty for unset, so a client's text field shows exactly what will
     * be saved back; the process limit's 0 is shown as empty for the same
     * reason -- it means "podman's default", not a limit of nothing.
     */
    if (clawt_agent_config_get_enum(config, "computer.type") ==
            CLAWT_COMPUTER_CONTAINER ||
        clawt_agent_config_get_enum(config, "computer.type") ==
            CLAWT_COMPUTER_DISTROBOX) {
        gint64 pids = clawt_agent_config_get_int(
            config, "computer.container.pids_limit");
        g_autofree gchar *pids_text = (pids != 0)
            ? g_strdup_printf("%" G_GINT64_FORMAT, pids) : g_strdup("");
        const gchar *memory = clawt_agent_config_get_string(
            config, "computer.container.memory");
        const gchar *swap = clawt_agent_config_get_string(
            config, "computer.container.memory_swap");

        json_builder_set_member_name(builder, "container_pids_limit");
        json_builder_add_string_value(builder, pids_text);
        json_builder_set_member_name(builder, "container_memory");
        json_builder_add_string_value(builder, memory != NULL ? memory : "");
        json_builder_set_member_name(builder, "container_memory_swap");
        json_builder_add_string_value(builder, swap != NULL ? swap : "");

        /* The CPU keys likewise: the agent's own, empty for unset. */
        {
            const gchar *cpus = clawt_agent_config_get_string(
                config, "computer.container.cpus");
            gint64 weight = clawt_agent_config_get_int(
                config, "computer.container.cpu_weight");
            g_autofree gchar *weight_text = (weight != 0)
                ? g_strdup_printf("%" G_GINT64_FORMAT, weight) : g_strdup("");
            const gchar *cpuset = clawt_agent_config_get_string(
                config, "computer.container.cpuset");

            json_builder_set_member_name(builder, "container_cpus");
            json_builder_add_string_value(builder, cpus != NULL ? cpus : "");
            json_builder_set_member_name(builder, "container_cpu_weight");
            json_builder_add_string_value(builder, weight_text);
            json_builder_set_member_name(builder, "container_cpuset");
            json_builder_add_string_value(builder,
                                          cpuset != NULL ? cpuset : "");
        }

        /*
         * And what the machine actually gets, key by key, with where each
         * value came from -- agent, team or defaults -- and what it is
         * using now. See clawt_daemon_add_container_limits().
         */
        clawt_daemon_add_container_limits(builder, agent);
        clawt_daemon_add_computer_disk(self, builder,
                                       clawt_agent_get_id(agent));
    }

    /*
     * The wake command as one line, in the spelling that splits back into
     * the same argv, so a field that is opened and saved changes nothing.
     */
    if (clawt_agent_config_get_enum(config, "computer.type") ==
        CLAWT_COMPUTER_SSH) {
        g_auto(GStrv) wake = clawt_agent_config_get_string_list(
            config, "computer.ssh.wake_command");
        g_autofree gchar *line =
            clawt_command_line_join((const gchar * const *)wake);

        json_builder_set_member_name(builder, "ssh_wake_command");
        json_builder_add_string_value(builder, line);
    }

    /*
     * Reported for a container agent so a client can show what it will
     * run in, including the default it inherited.  Left out otherwise:
     * no other backend reads it, and reporting a key the agent does not
     * use invites a client to offer editing it.
     */
    if (clawt_agent_config_get_enum(config, "computer.type") ==
        CLAWT_COMPUTER_CONTAINER) {
        json_builder_set_member_name(builder, "image");
        json_builder_add_string_value(
            builder, clawt_agent_config_get_string(config,
                                                   "computer.container.image"));

        /*
         * Why its kept container was last removed and made again, when
         * it was -- only then, so a client shows it only when there is
         * something to say.  See clawt_container_computer_compare().
         */
        if (clawt_daemon_container_recreate_note(agent) != NULL) {
            json_builder_set_member_name(builder, "computer_recreated");
            json_builder_add_string_value(
                builder, clawt_daemon_container_recreate_note(agent));
        }
    }

    /*
     * The VM's disk, size and address, so a client can show and edit
     * them.  Reported only for a VM: no other backend reads these, and
     * reporting a key an agent does not use invites a client to offer
     * editing it.
     *
     * The disk matters most.  clawtilla ships no image and downloads
     * none, so a VM agent with this unset has no disk at all and cannot
     * boot -- which a client has no way to say unless it is told.
     */
    if (clawt_agent_config_get_enum(config, "computer.type") ==
        CLAWT_COMPUTER_VM) {
        g_autofree gchar *cpus = g_strdup_printf(
            "%" G_GINT64_FORMAT,
            clawt_agent_config_get_int(config, "computer.vm.cpus"));
        g_autofree gchar *memory = g_strdup_printf(
            "%" G_GINT64_FORMAT,
            clawt_agent_config_get_int(config, "computer.vm.memory_mb"));
        g_autofree gchar *disk = g_strdup_printf(
            "%" G_GINT64_FORMAT,
            clawt_agent_config_get_int(config, "computer.vm.disk_gb"));

        json_builder_set_member_name(builder, "vm_image");
        json_builder_add_string_value(
            builder, clawt_agent_config_get_string(config,
                                                   "computer.vm.image"));
        json_builder_set_member_name(builder, "vm_cpus");
        json_builder_add_string_value(builder, cpus);
        json_builder_set_member_name(builder, "vm_memory_mb");
        json_builder_add_string_value(builder, memory);
        json_builder_set_member_name(builder, "vm_disk_gb");
        json_builder_add_string_value(builder, disk);

        /*
         * Reported so the editor can show what this VM actually has.
         * Without it the row would open at the default every time and
         * saving the page would write that back over a size somebody
         * had chosen.
         */
        json_builder_set_member_name(builder, "vm_resolution");
        json_builder_add_string_value(
            builder, clawt_agent_config_get_string(config,
                                                   "computer.vm.resolution"));
        json_builder_set_member_name(builder, "vm_ssh_host");
        json_builder_add_string_value(
            builder, clawt_agent_config_get_string(config,
                                                   "computer.vm.ssh_host"));

        /*
         * Whether the guest gets a GNOME session, and whether the agent
         * may click in it.  Two grants rather than one: an agent that can
         * screenshot but not type is a genuinely useful amount of access
         * and a much smaller thing to hand over.
         */
        json_builder_set_member_name(builder, "desktop_enabled");
        json_builder_add_boolean_value(
            builder, clawt_agent_config_get_boolean(
                         config, "computer.desktop.enabled"));
        json_builder_set_member_name(builder, "desktop_input");
        json_builder_add_boolean_value(
            builder, clawt_agent_config_get_boolean(
                         config, "computer.desktop.allow_input"));
    }

    json_builder_set_member_name(builder, "model");
    json_builder_add_string_value(
        builder, clawt_agent_config_get_string(config, "model.model"));

    /*
     * The settings a client offers for editing, so it can show what is
     * currently set rather than guessing at defaults.
     */
    json_builder_set_member_name(builder, "provider");
    json_builder_add_string_value(
        builder, clawt_agent_config_get_string(config, "model.provider"));

    json_builder_set_member_name(builder, "effort");
    json_builder_add_string_value(
        builder, clawt_agent_config_get_string(config, "model.effort"));

    json_builder_set_member_name(builder, "restart");
    json_builder_add_string_value(
        builder, clawt_agent_config_get_string(config, "runtime.restart"));

    json_builder_set_member_name(builder, "autostart");
    json_builder_add_boolean_value(
        builder, clawt_agent_config_get_boolean(config, "runtime.autostart"));

    /*
     * Whether the agent's own tools are sandboxed, and whether they can
     * be here: a client draws the switch from the first, and from all
     * three the warning clawt_agent_confine_notice() words -- an agent
     * asked to be confined on a machine with no bubblewrap is a shadow,
     * and the setting is where somebody will look for why.  Asked of
     * PATH only when it matters, since this runs for every agent in
     * every listing.
     */
    json_builder_set_member_name(builder, "confine");
    json_builder_add_string_value(
        builder, clawt_agent_config_get_string(config, "runtime.confine"));
    json_builder_set_member_name(builder, "runtime_type");
    json_builder_add_string_value(
        builder, clawt_agent_config_get_string(config, "runtime.type"));
    json_builder_set_member_name(builder, "network");
    json_builder_add_string_value(
        builder, clawt_agent_config_get_string(config, "runtime.network"));
    json_builder_set_member_name(builder, "confine_available");
    json_builder_add_boolean_value(
        builder, !clawt_agent_confine_wanted(config) ||
                 clawt_agent_confine_available());

    /*
     * Confined tools (VENTURE #431): whether they are on, for the switch
     * and the "confined" badge, and why they could not be turned on, for
     * the switch's disabled state -- asked whatever the current value is,
     * so a client can say before somebody tries.  The CLI answer is
     * cached per CLI, so a listing pays for no probe.
     */
    json_builder_set_member_name(builder, "confine_tools");
    json_builder_add_boolean_value(builder,
                                   clawt_agent_confine_tools_wanted(config));
    {
        g_autofree gchar *refusal = clawt_agent_confine_tools_refusal(config);

        json_builder_set_member_name(builder, "confine_tools_refusal");
        if (refusal != NULL)
            json_builder_add_string_value(builder, refusal);
        else
            json_builder_add_null_value(builder);
    }

    json_builder_set_member_name(builder, "enabled");
    json_builder_add_boolean_value(
        builder, clawt_agent_config_get_boolean(config, "enabled"));

    mailbox = clawt_agent_get_mailbox(agent);
    json_builder_set_member_name(builder, "mailbox_depth");
    json_builder_add_int_value(builder, mailbox != NULL
                                        ? clawt_mailbox_depth(mailbox) : 0);

    /*
     * Credentials are named, never valued.  A client that displays an
     * agent should be able to say "a Matrix token is configured" without
     * the token itself crossing the socket or landing in a screenshot.
     */
    {
        g_autoptr(GHashTable) credentials =
            clawt_agent_config_get_credentials(config);
        GHashTableIter iter;
        gpointer key;
        gpointer value;

        json_builder_set_member_name(builder, "credentials");
        json_builder_begin_object(builder);

        if (credentials != NULL) {
            g_hash_table_iter_init(&iter, credentials);

            while (g_hash_table_iter_next(&iter, &key, &value)) {
                g_autofree gchar *described =
                    clawt_secret_ref_describe(value);

                json_builder_set_member_name(builder, key);
                json_builder_add_string_value(builder, described);
            }
        }

        json_builder_end_object(builder);
    }

    /*
     * What it is doing, so a listing can say more than "running".
     *
     * Note the nesting: these belong to the agent object, not to the
     * credentials one above it. Put a member in the wrong object and it
     * is still valid JSON -- it simply never reaches the client that
     * was looking for it, which is what happened here.
     */
    json_builder_set_member_name(builder, "busy");
    json_builder_add_boolean_value(builder, clawt_agent_get_busy(agent));

    /*
     * And what that comes to with its waits: working, waiting on
     * something it set going, or idle (since 0.78.0).  Only the daemon
     * holds the waits, so a caller without one gets `busy` alone.
     */
    if (self != NULL)
        clawt_daemon_activity_add_members(self, builder, agent);

    /*
     * Which backend it is really running on, only while that is not its
     * own.  As libreclaw reported it plus `since`, and the sentence the
     * alert carried, so a client can badge it and say why without a
     * second copy of the wording.
     */
    clawt_daemon_add_failover_members(builder, agent);

    if (clawt_agent_get_activity_peer(agent) != NULL) {
        json_builder_set_member_name(builder, "peer");
        json_builder_add_string_value(builder,
                                      clawt_agent_get_activity_peer(agent));
    }

    /*
     * Whether an operator is holding it, and whether it is still
     * finishing a turn under that hold.
     *
     * Not an agent *state*.  A held agent is running -- its process is
     * up and its link is attached -- and folding that into the state
     * enum would put it beside `stopped`, which is the pair this
     * codebase has already been bitten by: "STATE stopped + LINK up" is
     * not a state an agent can be in, and neither is "held" a substitute
     * for "running".  So it rides beside `busy`, which describes the
     * same agent the same way, and the clients draw it the same way they
     * draw that.
     *
     * `draining` is derived rather than remembered: it is exactly "held
     * and still busy", and a remembered copy is a thing that outlives
     * what it describes -- which for this one would mean telling
     * somebody a restart is unsafe long after the turn ended.
     */
    if (clawt_daemon_agent_held(agent)) {
        json_builder_set_member_name(builder, "held");
        json_builder_add_boolean_value(builder, TRUE);

        json_builder_set_member_name(builder, "draining");
        json_builder_add_boolean_value(builder,
                                       clawt_agent_get_busy(agent));
    }

    /*
     * And which OS process is serving it.
     *
     * clawt_agent_runtime_get_pid() was declared, documented and
     * implemented by both runtimes, and had no caller anywhere outside
     * the test suite -- so diagnosing a stuck agent meant leaving
     * clawtilla for pgrep and /proc and then guessing which of N
     * identical libreclaw children belonged to which agent.
     *
     * Emitted only when there is a process to name.  An absent member
     * says "no process" once; a `pid: 0` invites a client to render it
     * as though it were one, and 0 is a pid the caller could hand to
     * kill(2) meaning its own process group.
     *
     * Deliberately not offered to agents: clawt_mcp_tools_call() builds
     * its own listing rather than going through this function, and an
     * agent whose bash tool runs on the daemon's host has no business
     * being handed a sibling's pid.
     */
    {
        ClawtAgentRuntime *runtime = clawt_agent_get_runtime(agent);
        GPid pid = (runtime != NULL) ? clawt_agent_runtime_get_pid(runtime)
                                     : 0;

        if (pid > 0) {
            json_builder_set_member_name(builder, "pid");
            json_builder_add_int_value(builder, (gint64)pid);

            json_builder_set_member_name(builder, "uptime");
            json_builder_add_int_value(
                builder, clawt_agent_runtime_get_uptime_seconds(runtime));
        }

        /*
         * The respawn count stands on its own, and is reported even at
         * zero: "this child has never been replaced" is the answer that
         * makes the others trustworthy, and an absent member cannot say
         * it.
         */
        if (runtime != NULL) {
            json_builder_set_member_name(builder, "restarts");
            json_builder_add_int_value(
                builder,
                (gint64)clawt_agent_runtime_get_restarts(runtime));
        }
    }

    json_builder_end_object(builder);
}

/*
 * The task manager the wire object reads blockers from.  The function
 * that writes a task object takes no daemon -- six call sites, all with
 * one in hand, none needing to say so -- so the running daemon's manager
 * is kept here, weakly: it clears itself when the manager goes.
 */
static ClawtTaskManager *task_manager_for_wire = NULL;

void
clawt_daemon_set_wire_tasks(ClawtTaskManager *tasks)
{
    if (task_manager_for_wire != NULL)
        g_object_remove_weak_pointer(G_OBJECT(task_manager_for_wire),
                                     (gpointer *)&task_manager_for_wire);

    task_manager_for_wire = tasks;

    if (tasks != NULL)
        g_object_add_weak_pointer(G_OBJECT(tasks),
                                  (gpointer *)&task_manager_for_wire);
}

/*
 * The members the function below writes, in its order.  A member added
 * there is added here: /task-store/daemon/fields-are-the-task-object
 * reads both and fails when they differ.
 */
const gchar * const *
clawt_daemon_task_object_fields(void)
{
    static const gchar * const fields[] = {
        "id", "origin", "assignee", "state", "prompt", "tags", "title",
        "remote_peer", "created_at", "started_at", "finished_at", "room",
        "request_message", "after", "waiting_on", "checkout", "project",
        "reviewer", "review_round", "cancelled_by", "stopped_by", "result", "reason",
        "model", "progress_note", "question", "result_inferred", "parent",
        "thread_room", "consult", "stuck_since", "stuck_nudges", "depth",
        "retries", "retried_by", "retried_after_restart",
        "retryable", "missing_agent", "missing_since", "missing_note", NULL
    };

    return fields;
}

void
clawt_daemon_add_task_object(JsonBuilder *builder, ClawtTask *task)
{
    g_autoptr(JsonBuilder) own = NULL;
    JsonNode *node;

    if (clawt_task_get_remote_peer(task) == NULL ||
        !clawt_daemon_agent_is_asking()) {
        clawt_daemon_add_task_object_raw(builder, task);
        return;
    }

    own = json_builder_new();
    clawt_daemon_add_task_object_raw(own, task);
    node = json_builder_get_root(own);
    clawt_daemon_fence_task(json_node_get_object(node), task);
    json_builder_add_value(builder, node);
}

void
clawt_daemon_add_task_object_raw(JsonBuilder *builder, ClawtTask *task)
{
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, clawt_task_get_id(task));

    json_builder_set_member_name(builder, "origin");
    json_builder_add_string_value(builder, clawt_task_get_origin(task));

    /* Absent on a backlog task, which has nobody yet. */
    if (clawt_task_get_assignee(task) != NULL) {
        json_builder_set_member_name(builder, "assignee");
        json_builder_add_string_value(builder, clawt_task_get_assignee(task));
    }

    json_builder_set_member_name(builder, "state");
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(CLAWT_TYPE_TASK_STATE,
                                    clawt_task_get_state(task)));

    json_builder_set_member_name(builder, "prompt");
    json_builder_add_string_value(builder, clawt_task_get_prompt(task));

    if (clawt_task_get_tags(task) != NULL) {
        const gchar *const *tags = clawt_task_get_tags(task);
        guint i;

        json_builder_set_member_name(builder, "tags");
        json_builder_begin_array(builder);
        for (i = 0; tags[i] != NULL; i++)
            json_builder_add_string_value(builder, tags[i]);
        json_builder_end_array(builder);
    }

    /* What a list shows instead of a page of prompt. */
    json_builder_set_member_name(builder, "title");
    json_builder_add_string_value(builder, clawt_task_get_title(task));

    /* Work that crosses fleets (0.69.0): the linked fleet at the other end. */
    if (clawt_task_get_remote_peer(task) != NULL) {
        json_builder_set_member_name(builder, "remote_peer");
        json_builder_add_string_value(builder, clawt_task_get_remote_peer(task));
    }

    /*
     * When, which a list that now outlives restarts needs: "failed" from
     * five minutes ago and from last month are different questions.
     * started_at and finished_at only once they happened.
     */
    json_builder_set_member_name(builder, "created_at");
    json_builder_add_int_value(builder, clawt_task_get_created_at(task));

    if (clawt_task_get_started_at(task) > 0) {
        json_builder_set_member_name(builder, "started_at");
        json_builder_add_int_value(builder, clawt_task_get_started_at(task));
    }

    if (clawt_task_get_finished_at(task) > 0) {
        json_builder_set_member_name(builder, "finished_at");
        json_builder_add_int_value(builder, clawt_task_get_finished_at(task));
    }

    /* The conversation it was delegated from, where its notice goes. */
    if (clawt_task_get_room(task) != NULL) {
        json_builder_set_member_name(builder, "room");
        json_builder_add_string_value(builder, clawt_task_get_room(task));
    }

    /* The message in that room that asked for it (0.82.0, VENTURE #149). */
    if (clawt_task_get_request_message(task) != NULL) {
        json_builder_set_member_name(builder, "request_message");
        json_builder_add_string_value(builder,
                                      clawt_task_get_request_message(task));
    }

    /*
     * What it waits for, and which of that still holds it: a task held
     * for its blockers says for what.  Only when there is any.
     */
    if (task_manager_for_wire != NULL) {
        g_autoptr(GPtrArray) after = clawt_task_manager_blockers(
            task_manager_for_wire, clawt_task_get_id(task));
        g_autoptr(GPtrArray) open = clawt_task_manager_waiting_on(
            task_manager_for_wire, clawt_task_get_id(task));
        guint i;

        if (after->len > 0) {
            json_builder_set_member_name(builder, "after");
            json_builder_begin_array(builder);
            for (i = 0; i < after->len; i++)
                json_builder_add_string_value(builder,
                                              g_ptr_array_index(after, i));
            json_builder_end_array(builder);

            json_builder_set_member_name(builder, "waiting_on");
            json_builder_begin_array(builder);
            for (i = 0; i < open->len; i++)
                json_builder_add_string_value(builder,
                                              g_ptr_array_index(open, i));
            json_builder_end_array(builder);
        }
    }

    /*
     * Its checkout: where, on which branch, from which commit, and
     * whether it is still there (the branch outlives it).
     */
    if (clawt_task_get_checkout_mode(task) != CLAWT_CHECKOUT_NONE) {
        json_builder_set_member_name(builder, "checkout");
        json_builder_begin_object(builder);
        clawt_daemon_add_string_member(builder, "repo",
                                       clawt_task_get_checkout_repo(task));
        clawt_daemon_add_string_member(builder, "path",
                                       clawt_task_get_checkout_path(task));
        clawt_daemon_add_string_member(builder, "branch",
                                       clawt_task_get_checkout_branch(task));
        clawt_daemon_add_string_member(builder, "base",
                                       clawt_task_get_checkout_base(task));
        clawt_daemon_add_string_member(builder, "mode",
            clawt_enum_to_nick(CLAWT_TYPE_CHECKOUT_MODE,
                               clawt_task_get_checkout_mode(task)));
        json_builder_set_member_name(builder, "present");
        json_builder_add_boolean_value(builder,
            g_file_test(clawt_task_get_checkout_path(task),
                        G_FILE_TEST_IS_DIR));
        json_builder_end_object(builder);
    }

    if (clawt_task_get_project(task) != NULL) {
        json_builder_set_member_name(builder, "project");
        json_builder_add_string_value(builder, clawt_task_get_project(task));
    }

    /* Who checks it, and how many times changes were asked for. */
    if (clawt_task_get_reviewer(task) != NULL) {
        json_builder_set_member_name(builder, "reviewer");
        json_builder_add_string_value(builder, clawt_task_get_reviewer(task));
        json_builder_set_member_name(builder, "review_round");
        json_builder_add_int_value(builder,
                                   clawt_task_get_review_round(task));
    }

    if (clawt_task_get_cancelled_by(task) != NULL) {
        json_builder_set_member_name(builder, "cancelled_by");
        json_builder_add_string_value(builder,
                                      clawt_task_get_cancelled_by(task));
    }

    if (clawt_task_get_result(task) != NULL) {
        json_builder_set_member_name(builder, "result");
        json_builder_add_string_value(builder, clawt_task_get_result(task));
    }

    if (clawt_task_get_reason(task) != NULL) {
        json_builder_set_member_name(builder, "reason");
        json_builder_add_string_value(builder, clawt_task_get_reason(task));
    }

    /* whose stop it was, so no client shows it as the delegator's words */
    if (clawt_task_get_stopped_by(task) != NULL) {
        json_builder_set_member_name(builder, "stopped_by");
        json_builder_add_string_value(builder,
                                      clawt_task_get_stopped_by(task));
    }

    /* the model the assignment's turn ran on, when the delegator chose one */
    if (clawt_task_get_model(task) != NULL) {
        json_builder_set_member_name(builder, "model");
        json_builder_add_string_value(builder, clawt_task_get_model(task));
    }

    /*
     * The latest word from the assignee on a task that has not ended.
     * A person looking at a task that has been running an hour is asking
     * the same question a delegating agent asks, and the answer was only
     * reachable through the agent-facing tools.
     */
    if (clawt_task_get_progress_note(task) != NULL) {
        json_builder_set_member_name(builder, "progress_note");
        json_builder_add_string_value(builder,
                                      clawt_task_get_progress_note(task));
    }

    /* Who a blocked task waits on, as its assignee said (0.78). */
    if (clawt_task_get_waiting_on(task) != NULL) {
        json_builder_set_member_name(builder, "waiting_on");
        json_builder_add_string_value(builder,
                                      clawt_task_get_waiting_on(task));
        if (clawt_task_get_question(task) != NULL) {
            json_builder_set_member_name(builder, "question");
            json_builder_add_string_value(builder,
                                          clawt_task_get_question(task));
        }
    }

    /*
     * And whether anybody actually reported it finished.  Emitted only
     * when true, so it reads as a caveat on the tasks that have one
     * rather than as a column that is usually "no".
     */
    if (clawt_task_get_result_inferred(task)) {
        json_builder_set_member_name(builder, "result_inferred");
        json_builder_add_boolean_value(builder, TRUE);
    }

    if (clawt_task_get_parent_id(task) != NULL) {
        json_builder_set_member_name(builder, "parent");
        json_builder_add_string_value(builder,
                                      clawt_task_get_parent_id(task));
    }

    /*
     * The room the work runs in, when it has one of its own (`thread:
     * new`): a client offers to open it.  And whether it is a
     * consultation.  Both only when true, like result_inferred.
     */
    if (clawt_task_get_thread_room(task) != NULL) {
        json_builder_set_member_name(builder, "thread_room");
        json_builder_add_string_value(builder,
                                      clawt_task_get_thread_room(task));
    }

    if (clawt_task_get_consult(task)) {
        json_builder_set_member_name(builder, "consult");
        json_builder_add_boolean_value(builder, TRUE);
    }

    /* Reported stuck and not moved since; absent otherwise. */
    if (clawt_task_get_stuck_since(task) > 0) {
        json_builder_set_member_name(builder, "stuck_since");
        json_builder_add_int_value(builder, clawt_task_get_stuck_since(task));
    }
    /* An agent it needs that is not in the file any more (#1034). */
    {
        g_autofree gchar *missing = clawt_task_dup_missing_note(task);

        if (missing != NULL) {
            json_builder_set_member_name(builder, "missing_agent");
            json_builder_add_string_value(builder,
                                          clawt_task_get_missing_agent(task));
            json_builder_set_member_name(builder, "missing_since");
            json_builder_add_int_value(builder,
                                       clawt_task_get_missing_since(task));
            json_builder_set_member_name(builder, "missing_note");
            json_builder_add_string_value(builder, missing);
        }
    }

    if (clawt_task_get_stuck_nudges(task) > 0) {
        json_builder_set_member_name(builder, "stuck_nudges");
        json_builder_add_int_value(builder, clawt_task_get_stuck_nudges(task));
    }

    json_builder_set_member_name(builder, "depth");
    json_builder_add_int_value(builder, clawt_task_get_depth(task));

    /*
     * Who sent it round again, when somebody did -- the question a
     * person asks of a task that failed an hour ago and is running now.
     * Only when it has been, like `result_inferred`.
     */
    if (clawt_task_get_retries(task) > 0) {
        json_builder_set_member_name(builder, "retries");
        json_builder_add_int_value(builder, clawt_task_get_retries(task));
        json_builder_set_member_name(builder, "retried_by");
        json_builder_add_string_value(builder,
                                      clawt_task_get_retried_by(task));
    }

    /*
     * Re-queued by the daemon after a restart cut it (VENTURE #230), so
     * a delegator reading task.status or task.result can tell its own
     * retry from clawtilla's -- and knows a second restart fails it.
     */
    if (clawt_task_get_retried_after_restart(task)) {
        json_builder_set_member_name(builder, "retried_after_restart");
        json_builder_add_boolean_value(builder, TRUE);
    }

    /*
     * Whether task.retry would take it, said for every task that failed or
     * stalled: a best-of group is one and cannot be, which its state does
     * not say (#1034).  Clients read it with clawt_task_json_retryable().
     */
    if (task_manager_for_wire != NULL &&
        clawt_task_state_is_retryable(clawt_task_get_state(task))) {
        json_builder_set_member_name(builder, "retryable");
        json_builder_add_boolean_value(
            builder, clawt_task_manager_can_retry(
                         task_manager_for_wire, clawt_task_get_id(task),
                         NULL));
    }

    json_builder_end_object(builder);
}

void
clawt_daemon_add_mailbox_item(JsonBuilder *builder, ClawtMailboxItem *item)
{
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "id");
    json_builder_add_string_value(builder, clawt_mailbox_item_get_id(item));

    json_builder_set_member_name(builder, "from");
    json_builder_add_string_value(builder, clawt_mailbox_item_get_from(item));

    json_builder_set_member_name(builder, "to");
    json_builder_add_string_value(builder, clawt_mailbox_item_get_to(item));

    json_builder_set_member_name(builder, "body");
    json_builder_add_string_value(builder, clawt_mailbox_item_get_body(item));

    if (clawt_mailbox_item_get_room(item) != NULL) {
        json_builder_set_member_name(builder, "room");
        json_builder_add_string_value(builder,
                                      clawt_mailbox_item_get_room(item));
    }

    json_builder_set_member_name(builder, "priority");
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(CLAWT_TYPE_PRIORITY,
                                    clawt_mailbox_item_get_priority(item)));

    json_builder_set_member_name(builder, "state");
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(CLAWT_TYPE_MAILBOX_STATE,
                                    clawt_mailbox_item_get_state(item)));

    json_builder_set_member_name(builder, "attempts");
    json_builder_add_int_value(builder,
                               clawt_mailbox_item_get_attempts(item));

    json_builder_set_member_name(builder, "created_at");
    json_builder_add_int_value(builder,
                               clawt_mailbox_item_get_created_at(item));

    if (clawt_mailbox_item_get_last_error(item) != NULL) {
        json_builder_set_member_name(builder, "last_error");
        json_builder_add_string_value(
            builder, clawt_mailbox_item_get_last_error(item));
    }

    json_builder_end_object(builder);
}

ClawtMailbox *
clawt_daemon_mailbox_for(ClawtDaemon *self, JsonObject *payload,
                         GError **error)
{
    const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
    ClawtAgent *agent;

    if (agent_id == NULL) {
        g_set_error_literal(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "which agent's mailbox?");
        return NULL;
    }

    agent = clawt_agent_manager_get(self->agents, agent_id);

    if (agent == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "there is no agent called '%s'", agent_id);
        return NULL;
    }

    if (clawt_agent_get_mailbox(agent) == NULL) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_NOT_FOUND,
                    "%s has no mailbox", agent_id);
        return NULL;
    }

    return clawt_agent_get_mailbox(agent);
}

/* ── Integrations ────────────────────────────────────────────────── */

void
clawt_daemon_add_key_array(JsonBuilder *builder, const gchar *member,
                           const gchar *const *keys)
{
    gsize i;

    json_builder_set_member_name(builder, member);
    json_builder_begin_array(builder);

    for (i = 0; keys != NULL && keys[i] != NULL; i++)
        json_builder_add_string_value(builder, keys[i]);

    json_builder_end_array(builder);
}

/*
 * The keys an integration entry may hold, taken from the schema.
 *
 * Not a list written out here.  There were two of them -- one to read an
 * instance and one to write it -- plus a third in the CLI, and adding
 * `backend` to the schema without adding it to all three produced a
 * notifier that accepted the setting, reported success, saved a file
 * without it and then used the default. Nothing warned. The schema is
 * the single source of truth for what an option *is*; it may as well be
 * the source of truth for what the options *are*.
 */
static gboolean
is_own_key(const gchar *leaf)
{
    static const gchar *const structural[] = {
        "name", "type", "enabled", "scope", "agents", "per_agent", NULL
    };
    gsize i;

    for (i = 0; structural[i] != NULL; i++) {
        if (g_strcmp0(structural[i], leaf) == 0)
            return FALSE;
    }

    return TRUE;
}

static const gchar *
integration_leaf(const ClawtSchemaEntry *entry)
{
    const gchar *leaf;

    if (!g_str_has_prefix(entry->key, "integrations."))
        return NULL;

    leaf = entry->key + strlen("integrations.");

    /* One level only: nothing nested belongs to an entry. */
    if (strchr(leaf, '.') != NULL)
        return NULL;

    return is_own_key(leaf) ? leaf : NULL;
}

/*
 * Every key of an instance except its secrets, which are described
 * rather than read.
 *
 * A secret's *reference* is not a secret -- `{env: MATRIX_TOKEN}` is a
 * variable name, and a client that could not show it would leave a
 * person unable to tell a configured integration from an unconfigured
 * one.  The value behind it never leaves the daemon.
 */
static void
add_integration_values(JsonBuilder            *builder,
                       ClawtIntegrationConfig *instance,
                       const gchar            *agent_id)
{
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    gsize i;

    entries = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const gchar *leaf = integration_leaf(&entries[i]);

        if (leaf == NULL)
            continue;

        switch (entries[i].type) {
        case CLAWT_SCHEMA_SECRET: {
            g_autoptr(ClawtSecretRef) ref = NULL;
            g_autofree gchar *described = NULL;

            ref = clawt_integration_config_get_secret(instance, agent_id,
                                                      leaf);

            if (ref == NULL)
                break;

            /*
             * The reference, never the value.  `{env: MATRIX_TOKEN}` is
             * a variable name, and a client that could not show it would
             * leave a person unable to tell a configured integration
             * from an unconfigured one.
             */
            described = clawt_secret_ref_describe(ref);
            json_builder_set_member_name(builder, leaf);
            json_builder_add_string_value(builder, described);
            break;
        }

        case CLAWT_SCHEMA_INT:
            if (!clawt_integration_config_has_key(instance, agent_id, leaf))
                break;

            json_builder_set_member_name(builder, leaf);
            json_builder_add_int_value(
                builder,
                clawt_integration_config_get_int(instance, agent_id, leaf));
            break;

        case CLAWT_SCHEMA_BOOLEAN:
            if (!clawt_integration_config_has_key(instance, agent_id, leaf))
                break;

            json_builder_set_member_name(builder, leaf);
            json_builder_add_boolean_value(
                builder,
                clawt_integration_config_get_boolean(instance, agent_id,
                                                     leaf));
            break;

        case CLAWT_SCHEMA_STRING_LIST: {
            g_auto(GStrv) values = NULL;
            guint k;

            if (!clawt_integration_config_has_key(instance, agent_id, leaf))
                break;

            values = clawt_integration_config_get_string_list(instance,
                                                              agent_id, leaf);

            json_builder_set_member_name(builder, leaf);
            json_builder_begin_array(builder);

            for (k = 0; values != NULL && values[k] != NULL; k++)
                json_builder_add_string_value(builder, values[k]);

            json_builder_end_array(builder);
            break;
        }

        case CLAWT_SCHEMA_MAPPING:
            /*
             * Left out on purpose: the only mapping an entry has is an
             * MCP server's `env`, whose values may be secret references
             * and whose resolved form must never leave the daemon.
             */
            break;

        default: {
            const gchar *value;

            /*
             * Written, as the kinds above ask: the schema has one default
             * for a key several types share, and `backend`'s is notify's
             * `desktop`.  A Matrix integration made before 0.94.0 was
             * reported with it, no choice of the form's matched, and the
             * next save of the unchanged form wrote whichever one the
             * client had fallen back to.  A client that needs the value a
             * missing one stands for asks its own type's field
             * (clawt_integration_field_default()).
             */
            if (!clawt_integration_config_has_key(instance, agent_id, leaf))
                break;

            value = clawt_integration_config_get_string(instance, agent_id,
                                                        leaf);

            if (value == NULL)
                break;

            json_builder_set_member_name(builder, leaf);
            json_builder_add_string_value(builder, value);
            break;
        }
        }
    }
}

void
clawt_daemon_add_integration_object(JsonBuilder            *builder,
                                    ClawtConfig            *config,
                                    ClawtIntegrationConfig *instance,
                                    const gchar            *agent_id)
{
    const ClawtIntegrationInfo *info;
    g_auto(GStrv) agents = NULL;
    GPtrArray *all;
    guint i;

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder,
                                  clawt_integration_config_get_name(instance));
    json_builder_set_member_name(builder, "type");
    json_builder_add_string_value(
        builder, clawt_integration_config_get_type_id(instance));

    info = clawt_integration_find(
        clawt_integration_config_get_type_id(instance));

    json_builder_set_member_name(builder, "kind");
    json_builder_add_string_value(
        builder, info != NULL
                 ? clawt_enum_to_nick(CLAWT_TYPE_INTEGRATION_KIND,
                                      (gint)info->kind)
                 : "unknown");

    json_builder_set_member_name(builder, "summary");
    json_builder_add_string_value(builder,
                                  info != NULL ? info->summary : "");

    json_builder_set_member_name(builder, "enabled");
    json_builder_add_boolean_value(
        builder, clawt_integration_config_get_enabled(instance));

    json_builder_set_member_name(builder, "scope");
    json_builder_add_string_value(
        builder,
        clawt_enum_to_nick(CLAWT_TYPE_SCOPE,
                           (gint)clawt_integration_config_get_scope(instance)));

    agents = clawt_integration_config_get_agents(instance);

    json_builder_set_member_name(builder, "agents");
    json_builder_begin_array(builder);

    for (i = 0; agents != NULL && agents[i] != NULL; i++)
        json_builder_add_string_value(builder, agents[i]);

    json_builder_end_array(builder);

    /*
     * Who it actually reaches, worked out here rather than by the client.
     * `scope: all` names nobody in the file, so a client rendering the
     * `agents` list alone would show "all agents" beside an empty box and
     * leave a person guessing whether that meant none.
     */
    json_builder_set_member_name(builder, "effective_agents");
    json_builder_begin_array(builder);

    all = clawt_config_get_agents(config);

    for (i = 0; all != NULL && i < all->len; i++) {
        ClawtAgentConfig *agent = g_ptr_array_index(all, i);

        if (clawt_integration_config_covers_agent(instance, agent))
            json_builder_add_string_value(builder,
                                          clawt_agent_config_get_id(agent));
    }

    json_builder_end_array(builder);

    if (agent_id != NULL) {
        /*
         * Through the agent's own configuration, so a `teams:` entry is
         * judged with the team it needs.  Asked by agent id alone this
         * reported every team-scoped instance as reaching nobody, and
         * both clients drew that.
         */
        json_builder_set_member_name(builder, "covers");
        json_builder_add_boolean_value(
            builder,
            clawt_integration_config_covers_agent(
                instance, clawt_config_get_agent(config, agent_id)));
    }

    if (clawt_integration_config_is_shadow(instance)) {
        json_builder_set_member_name(builder, "shadow_reason");
        json_builder_add_string_value(
            builder, clawt_integration_config_get_shadow_reason(instance));
    }

    add_integration_values(builder, instance, agent_id);

    json_builder_end_object(builder);
}

/*
 * One integration as one agent has it, whether it came from an instance
 * or from the agent's own block.
 */
void
clawt_daemon_add_binding_object(JsonBuilder *builder,
                                ClawtIntegrationBinding *binding)
{
    const ClawtIntegrationInfo *info =
        clawt_integration_binding_get_info(binding);
    g_autoptr(GError) valid = NULL;

    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "name");
    json_builder_add_string_value(builder,
                                  clawt_integration_binding_get_name(binding));
    json_builder_set_member_name(builder, "type");
    json_builder_add_string_value(builder, info->id);
    json_builder_set_member_name(builder, "kind");
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(CLAWT_TYPE_INTEGRATION_KIND,
                                    (gint)info->kind));
    json_builder_set_member_name(builder, "summary");
    json_builder_add_string_value(builder, info->summary);
    json_builder_set_member_name(builder, "shared");
    json_builder_add_boolean_value(
        builder, clawt_integration_binding_is_shared(binding));

    json_builder_set_member_name(builder, "valid");
    json_builder_add_boolean_value(
        builder, clawt_integration_binding_validate(binding, &valid));

    if (valid != NULL) {
        json_builder_set_member_name(builder, "problem");
        json_builder_add_string_value(builder, valid->message);
    }

    json_builder_end_object(builder);
}

/* One secret's reference, or FALSE when it names no such secret or backend. */
static gboolean
apply_integration_secret(ClawtIntegrationConfig *instance,
                         const gchar *agent_id, const gchar *key,
                         const gchar *backend_nick, const gchar *locator,
                         GError **error)
{
    const ClawtSchemaEntry *entry = NULL;
    gint backend = CLAWT_SECRET_BACKEND_FILE;

    if (key != NULL) {
        g_autofree gchar *full = g_strdup_printf("integrations.%s", key);

        entry = clawt_config_schema_lookup(full);
    }

    if (entry == NULL || entry->type != CLAWT_SCHEMA_SECRET) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a secret an integration holds",
                    key != NULL ? key : "");
        return FALSE;
    }

    if (backend_nick != NULL &&
        !clawt_enum_from_nick(CLAWT_TYPE_SECRET_BACKEND, backend_nick,
                              &backend)) {
        g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                    "'%s' is not a secret backend: use file, env or "
                    "command", backend_nick);
        return FALSE;
    }

    clawt_integration_config_set_secret(instance, agent_id, key,
                                        (ClawtSecretBackend)backend,
                                        locator);
    return TRUE;
}

/*
 * One value about to be written.  A misspelt choice was saved, reported as
 * saved, and read as something else: an unknown `events` word silenced the
 * notifier, an unknown `priority` was sent as normal (VENTURE #1023).
 * What is already there may stay, since a form sends every field back.
 */
static gboolean
integration_value_ok(ClawtConfig *config, ClawtIntegrationConfig *instance,
                     const gchar *agent_id, JsonObject *payload,
                     const gchar *leaf, const gchar *value, GError **error)
{
    const gchar *type = clawt_integration_config_get_type_id(instance);
    g_autoptr(GError) why = NULL;
    g_auto(GStrv) words = NULL;
    g_autofree gchar *now = NULL;

    if (g_strcmp0(type, "connector") == 0 && g_str_equal(leaf, "url")) {
        /* The provider in the same request is not written yet. */
        const gchar *provider = clawt_ipc_payload_string(payload,
                                                         "provider");

        if (provider == NULL || *provider == '\0')
            provider = clawt_integration_config_get_string(
                instance, agent_id, "provider");

        if (clawt_connector_check_url(config, provider, value, &why))
            return TRUE;
    } else if (clawt_integration_check_value(type, leaf, value, &why)) {
        return TRUE;
    }

    words = clawt_integration_config_get_string_list(instance, agent_id,
                                                     leaf);
    now = (words != NULL) ? g_strjoinv(",", words) : NULL;

    if (clawt_integration_config_has_key(instance, agent_id, leaf) &&
        (g_strcmp0(value, now) == 0 ||
         g_strcmp0(value, clawt_integration_config_get_string(
                              instance, agent_id, leaf)) == 0))
        return TRUE;

    g_propagate_error(error, g_steal_pointer(&why));

    return FALSE;
}

/*
 * Applies whatever the client sent, ignoring what it did not.
 *
 * Absent and empty are deliberately different: a member that is not
 * there is left alone, and one sent as null is cleared.  Without that a
 * dialog editing one field would have to send every other field back or
 * silently erase them.
 */
gboolean
clawt_daemon_apply_integration_fields(ClawtConfig             *config,
                                      ClawtIntegrationConfig  *instance,
                                      JsonObject              *payload,
                                      GError                 **error)
{
    const gchar *agent_id = clawt_ipc_payload_string(payload, "agent");
    const ClawtSchemaEntry *entries;
    gsize n_entries = 0;
    gsize i;

    if (!clawt_daemon_fields_typed(payload, "integrations.", error))
        return FALSE;

    entries = clawt_config_schema_get(&n_entries);

    for (i = 0; i < n_entries; i++) {
        const gchar *leaf = integration_leaf(&entries[i]);

        if (leaf == NULL || !json_object_has_member(payload, leaf))
            continue;

        switch (entries[i].type) {
        case CLAWT_SCHEMA_SECRET:
            /*
             * Never from a plain member.  A secret is written by naming
             * its reference -- secret_key, secret_backend, secret_locator
             * and `secrets`, below -- so there is no path here that could
             * put a value in the file even if a client sent one.
             */
            break;

        case CLAWT_SCHEMA_INT: {
            JsonNode *node = json_object_get_member(payload, leaf);
            gint64 value = 0;

            /* null takes the key out: the setting is on its default again */
            if (JSON_NODE_HOLDS_NULL(node)) {
                clawt_integration_config_set_string(instance, agent_id, leaf,
                                                    NULL);
                break;
            }

            /*
             * A number, or a string that is one -- clients build payloads
             * from string pairs.  Anything else is refused rather than
             * read as 0: for max_result_bytes, 0 is a real setting (no
             * budget), so a typo would have switched the budget off.
             */
            if (JSON_NODE_HOLDS_VALUE(node) &&
                json_node_get_value_type(node) == G_TYPE_INT64) {
                value = json_node_get_int(node);
            } else if (!JSON_NODE_HOLDS_VALUE(node) ||
                       json_node_get_value_type(node) != G_TYPE_STRING ||
                       !g_ascii_string_to_signed(json_node_get_string(node),
                                                 10, G_MININT64, G_MAXINT64,
                                                 &value, NULL)) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "%s must be a whole number", leaf);
                return FALSE;
            }

            if (g_strcmp0(leaf, "max_result_bytes") == 0 && value < -1) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "max_result_bytes is a number of bytes, 0 for no "
                            "budget, or -1 for the fleet's");
                return FALSE;
            }

            clawt_integration_config_set_int(instance, agent_id, leaf, value);
            break;
        }

        case CLAWT_SCHEMA_BOOLEAN:
            if (clawt_daemon_field_cleared(payload, leaf))
                clawt_integration_config_set_string(instance, agent_id, leaf,
                                                    NULL);
            else
                clawt_integration_config_set_boolean(
                    instance, agent_id, leaf,
                    clawt_ipc_payload_boolean(payload, leaf, TRUE));
            break;

        case CLAWT_SCHEMA_STRING_LIST: {
            g_auto(GStrv) values = clawt_ipc_payload_strv(payload, leaf);
            g_autofree gchar *text = (values != NULL)
                ? g_strjoinv(",", values) : NULL;

            if (!integration_value_ok(config, instance, agent_id, payload,
                                      leaf, text, error))
                return FALSE;

            clawt_integration_config_set_string_list(
                instance, agent_id, leaf, (const gchar *const *)values);
            break;
        }

        case CLAWT_SCHEMA_MAPPING:
            break;

        default: {
            const gchar *text = clawt_ipc_payload_string(payload, leaf);

            if (!integration_value_ok(config, instance, agent_id, payload,
                                      leaf, text, error))
                return FALSE;

            /*
             * Empty is not set, here and not only in the forms: every
             * client has a box for `url` beside the one for `command`,
             * and one left empty is posted like any other.  The key goes,
             * and its default, if it has one, is what is read again.
             */
            clawt_integration_config_set_string(
                instance, agent_id, leaf,
                text != NULL && *text != '\0' ? text : NULL);
            break;
        }
        }
    }

    if (json_object_has_member(payload, "enabled"))
        clawt_integration_config_set_enabled(
            instance, clawt_ipc_payload_boolean(payload, "enabled", TRUE));

    if (json_object_has_member(payload, "scope")) {
        const gchar *nick = clawt_ipc_payload_string(payload, "scope");
        g_auto(GStrv) agents = NULL;
        gint scope = 0;

        if (!clawt_enum_from_nick(CLAWT_TYPE_SCOPE, nick,
                                  &scope)) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "'%s' is not a scope: use all, selected or none",
                        nick != NULL ? nick : "");
            return FALSE;
        }

        if (json_object_has_member(payload, "agents"))
            agents = clawt_ipc_payload_strv(payload, "agents");

        clawt_integration_config_set_scope(
            instance, (ClawtScope)scope,
            (const gchar *const *)agents);
    } else if (json_object_has_member(payload, "agents")) {
        g_auto(GStrv) agents = clawt_ipc_payload_strv(payload, "agents");

        clawt_integration_config_set_string_list(
            instance, NULL, "agents", (const gchar *const *)agents);
    }

    /*
     * A secret arrives as a reference and never as a value.  The client
     * says which backend and what to look up in it; the daemon reads it
     * when it is needed.  A form with several sends the others in
     * `secrets` (clawt_integration_secrets_write()).
     */
    if (json_object_has_member(payload, "secret_key") &&
        !apply_integration_secret(
            instance, agent_id,
            clawt_ipc_payload_string(payload, "secret_key"),
            clawt_ipc_payload_string(payload, "secret_backend"),
            clawt_ipc_payload_string(payload, "secret_locator"), error))
        return FALSE;

    if (json_object_has_member(payload, "secrets")) {
        JsonNode *node = json_object_get_member(payload, "secrets");
        JsonArray *more = JSON_NODE_HOLDS_ARRAY(node)
            ? json_node_get_array(node) : NULL;

        if (more == NULL) {
            g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                        "secrets is a list of key, backend and locator");
            return FALSE;
        }

        for (i = 0; i < json_array_get_length(more); i++) {
            JsonNode *element = json_array_get_element(more, (guint)i);
            JsonObject *one = JSON_NODE_HOLDS_OBJECT(element)
                ? json_node_get_object(element) : NULL;

            if (clawt_ipc_payload_string(one, "locator") == NULL) {
                g_set_error(error, CLAWT_ERROR, CLAWT_ERROR_INVALID_ARGUMENT,
                            "an entry of secrets names no locator: a "
                            "secret's reference is a backend and what to "
                            "look up in it");
                return FALSE;
            }

            if (!apply_integration_secret(
                    instance, agent_id,
                    clawt_ipc_payload_string(one, "key"),
                    clawt_ipc_payload_string(one, "backend"),
                    clawt_ipc_payload_string(one, "locator"), error))
                return FALSE;
        }
    }

    return TRUE;
}

/* ── Health, which has to wait on the network ────────────────────── */

void
clawt_daemon_health_result_free(HealthResult *self)
{
    if (self == NULL)
        return;

    g_free(self->name);
    g_free(self->type_id);
    g_free(self->message);
    g_free(self);
}

static void health_run_step(HealthRun *run);

void
clawt_daemon_health_run_free(HealthRun *run)
{
    if (run == NULL)
        return;

    g_clear_pointer(&run->checks, g_ptr_array_unref);
    g_clear_pointer(&run->results, g_ptr_array_unref);
    g_free(run);
}

static void
health_run_finish(HealthRun *run)
{
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint i;

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "checks");
    json_builder_begin_array(builder);

    for (i = 0; i < run->results->len; i++) {
        HealthResult *result = g_ptr_array_index(run->results, i);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, result->name);
        json_builder_set_member_name(builder, "type");
        json_builder_add_string_value(builder, result->type_id);
        json_builder_set_member_name(builder, "ok");
        json_builder_add_boolean_value(builder, result->ok);

        if (result->message != NULL) {
            json_builder_set_member_name(builder, "error");
            json_builder_add_string_value(builder, result->message);
        }

        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        run->pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(run->pending),
                               json_builder_get_root(builder)));

    clawt_daemon_health_run_free(run);
}

static void
on_health_checked(GObject *source, GAsyncResult *result, gpointer user_data)
{
    HealthRun *run = user_data;
    ClawtIntegrationBinding *binding;
    g_autoptr(GError) error = NULL;
    HealthResult *entry = g_new0(HealthResult, 1);

    /*
     * The binding is taken from the run rather than from the task's
     * source object, which is NULL: a binding is not a #GObject and
     * cannot be one.
     */
    binding = g_ptr_array_index(run->checks, run->next - 1);

    entry->name = g_strdup(clawt_integration_binding_get_name(binding));
    entry->type_id =
        g_strdup(clawt_integration_binding_get_info(binding)->id);
    entry->ok = clawt_integration_health_check_finish(binding, result, &error);

    if (!entry->ok)
        entry->message = g_strdup(error != NULL ? error->message
                                                : "it did not answer");

    /*
     * A live credential is not a healthy VENTURE connector when the
     * server would apply what the agent stages.  The bridge already
     * asked; saying so here is what puts it on the row in every client,
     * rather than in a log line nobody opened.
     */
    if (entry->ok && run->daemon != NULL && run->daemon->venture != NULL &&
        g_strcmp0(entry->type_id, "connector") == 0 &&
        g_strcmp0(clawt_integration_binding_get_string(binding, "provider"),
                  "venture") == 0 &&
        clawt_venture_bridge_get_staging(run->daemon->venture, entry->name)
            == CLAWT_VENTURE_STAGING_ABSENT) {
        entry->ok = FALSE;
        entry->message = g_strdup(
            "this VENTURE server does not stage writes, so what the agent "
            "writes lands at once and confirm_writes reviews nothing; "
            "upgrade the server");
    }

    g_ptr_array_add(run->results, entry);

    health_run_step(run);
}

/*
 * One check at a time.
 *
 * Sequential rather than parallel on purpose: these are almost always a
 * handful of hosts, and a fleet-wide check firing thirty simultaneous
 * connects at one homeserver looks like something it should not.
 */
static void
health_run_step(HealthRun *run)
{
    ClawtIntegrationBinding *binding;

    if (run->next >= run->checks->len) {
        health_run_finish(run);
        return;
    }

    binding = g_ptr_array_index(run->checks, run->next++);

    clawt_integration_health_check_async(binding, run->timeout, NULL,
                                         on_health_checked, run);
}

void
clawt_daemon_health_run_start(HealthRun *run)
{
    health_run_step(run);
}

/* ── Matrix sign-in ──────────────────────────────────────────────── */

void
clawt_daemon_matrix_login_free(MatrixLogin *self)
{
    if (self == NULL)
        return;

    g_free(self->name);
    g_free(self->agent_id);
    g_free(self->homeserver);
    g_free(self);
}

static void
on_password_stored(GObject *source, GAsyncResult *result, gpointer user_data)
{
    MatrixLogin *login = user_data;
    ClawtDaemon *self = login->daemon;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autofree gchar *user_id = NULL;
    g_autofree gchar *device_id = NULL;
    g_autofree gchar *token_path = NULL;
    ClawtDaemonSaving *saving;

    (void)source;

    if (!clawt_daemon_matrix_store_finish(result, &user_id, &device_id,
                                          &token_path, &error)) {
        clawt_ipc_pending_respond(
            login->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(login->pending),
                                error->code, error->message));
        clawt_daemon_matrix_login_free(login);
        return;
    }

    /*
     * Saved and reloaded in a scope of its own (VENTURE #250): this runs
     * when the server answers, outside the request, so nothing else is
     * collecting the save -- and the reload after it would otherwise wait
     * for the writer here, on the main loop.  Answered once both landed.
     * The token file itself was written on the store worker.  This save
     * is the config that names that file, and it is the same saving path
     * password login already used.
     */
    saving = clawt_daemon_saving_begin(self);

    if (!clawt_config_save(self->config, &error)) {
        clawt_daemon_saving_end(self, saving, NULL, NULL, NULL);
        clawt_ipc_pending_respond(
            login->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(login->pending),
                                error->code, error->message));
        clawt_daemon_matrix_login_free(login);
        return;
    }

    clawt_daemon_reload_after_save_emit(self, "integration.changed",
                                        login->name, NULL);

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "user_id");
    json_builder_add_string_value(builder, user_id);
    json_builder_set_member_name(builder, "device_id");
    json_builder_add_string_value(builder, device_id);
    json_builder_set_member_name(builder, "token_file");
    json_builder_add_string_value(builder, token_path);
    json_builder_end_object(builder);

    {
        JsonNode *reply = clawt_ipc_response_new(
            clawt_ipc_pending_get_request(login->pending),
            json_builder_get_root(builder));

        clawt_daemon_saving_end_respond(
            self, saving, g_steal_pointer(&login->pending), reply,
            "signed in, but the configuration was not saved: ");
    }

    clawt_daemon_matrix_login_free(login);
}

void
clawt_daemon_on_matrix_login(GObject *source, GAsyncResult *result,
                             gpointer user_data)
{
    MatrixLogin *login = user_data;
    ClawtDaemon *self = login->daemon;
    g_autoptr(ClawtMatrixLogin) session = NULL;
    g_autoptr(GError) error = NULL;

    (void)source;

    session = clawt_matrix_login_finish(result, &error);

    if (session == NULL) {
        clawt_ipc_pending_respond(
            login->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(login->pending),
                                CLAWT_ERROR_AUTH, error->message));
        clawt_daemon_matrix_login_free(login);
        return;
    }

    /*
     * The token goes to a file and the config gets a reference to it.
     * It is never in the reply. Password login passes no token endpoint,
     * so a refresh token in the login body is not stored: there is no
     * Matrix refresh call for it. The file write is the shared worker.
     * A synchronous failure invokes on_password_stored before this
     * returns, and that frees login.
     */
    clawt_daemon_matrix_store_async(self, login->name, login->agent_id,
                                    login->homeserver, session, NULL, NULL,
                                    NULL, on_password_stored, login);
}

void
clawt_daemon_on_notify_tested(GObject *source, GAsyncResult *result,
                              gpointer user_data)
{
    ClawtIpcPending *pending = user_data;
    g_autofree gchar *note = NULL;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(GError) error = NULL;

    if (!clawt_notifier_test_finish_full(CLAWT_NOTIFIER(source), result,
                                         &note, &error)) {
        clawt_ipc_pending_respond(
            pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(pending),
                                CLAWT_ERROR_NOT_CONNECTED, error->message));
        return;
    }

    builder = json_builder_new();
    json_builder_begin_object(builder);

    if (note != NULL)
        clawt_daemon_add_string_member(builder, "note", note);

    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(pending),
                               json_builder_get_root(builder)));
}

void
clawt_daemon_on_matrix_rooms(GObject *source, GAsyncResult *result,
                             gpointer user_data)
{
    ClawtIpcPending *pending = user_data;
    g_autoptr(GPtrArray) rooms = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    guint i;

    rooms = clawt_matrix_rooms_finish(result, &error);

    if (rooms == NULL) {
        clawt_ipc_pending_respond(
            pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(pending),
                                CLAWT_ERROR_NOT_CONNECTED, error->message));
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "rooms");
    json_builder_begin_array(builder);

    for (i = 0; i < rooms->len; i++) {
        ClawtMatrixRoom *room = g_ptr_array_index(rooms, i);
        g_autofree gchar *label = clawt_matrix_room_describe(room);

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "id");
        json_builder_add_string_value(builder, room->id);
        json_builder_set_member_name(builder, "label");
        json_builder_add_string_value(builder, label);

        if (room->name != NULL) {
            json_builder_set_member_name(builder, "name");
            json_builder_add_string_value(builder, room->name);
        }

        if (room->alias != NULL) {
            json_builder_set_member_name(builder, "alias");
            json_builder_add_string_value(builder, room->alias);
        }

        json_builder_end_object(builder);
    }

    json_builder_end_array(builder);
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(pending),
                               json_builder_get_root(builder)));
}
/*
 * A deferred tool call has finished; answer the frame it came in on.
 *
 * The response is wrapped exactly as the synchronous path wraps it, so a
 * client cannot tell which way its request was served -- which is the
 * point: the protocol did not change, only where the waiting happens.
 */
void
clawt_daemon_on_tool_rpc_finished(GObject *source, GAsyncResult *result,
                                  gpointer user_data)
{
    ClawtIpcPending *pending = user_data;
    g_autoptr(JsonNode) rpc_response = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();

    rpc_response = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source),
                                               result);

    if (rpc_response == NULL) {
        clawt_ipc_pending_respond(
            pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(pending),
                                CLAWT_ERROR_FAILED,
                                "the tool produced no response"));
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "response");
    json_builder_add_value(builder, json_node_ref(rpc_response));
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(pending),
                               json_builder_get_root(builder)));
}


void
clawt_daemon_exec_job_free(ExecJob *job)
{
    if (job == NULL)
        return;

    g_clear_object(&job->computer);
    g_clear_object(&job->daemon);
    g_free(job->agent_id);
    g_free(job->command);
    g_free(job->by);
    g_free(job);
}

void
clawt_daemon_on_ipc_exec_finished(GObject *source, GAsyncResult *result,
                                  gpointer user_data)
{
    ExecJob *job = user_data;
    g_autoptr(ClawtExecResult) exec = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();

    exec = clawt_computer_exec_finish(CLAWT_COMPUTER(source), result, &error);

    /*
     * Every host command is recorded, whoever asked for it, and the
     * record is written here rather than beside the request -- moving the
     * wait off the loop moves the moment the command ended with it.
     * Running something on the machine is the most consequential thing
     * this socket can do, and an audit trail that only covers agents
     * would miss exactly the case a person would want to look up.
     *
     * A command that could not be run at all is recorded too, with an
     * exit of -1: a trail holding only the successes reads as "it did not
     * happen" rather than as "we do not know what it did".
     */
    {
        ClawtEvent *event = clawt_event_new("computer.exec", job->agent_id);

        clawt_event_set_detail(event, "command", job->command);
        clawt_event_set_detail_int(
            event, "exit",
            (exec != NULL) ? clawt_exec_result_get_exit_status(exec) : -1);

        /*
         * Who ran it: a client, not the agent's own turn -- so the
         * provenance ledger puts it in no turn (VENTURE #149).
         */
        clawt_event_set_detail(event, "by", job->by);
        clawt_event_bus_publish(job->daemon->bus, event);
        clawt_event_free(event);
    }

    if (exec == NULL) {
        clawt_ipc_pending_respond(
            job->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(job->pending),
                                error->code, error->message));
        clawt_daemon_exec_job_free(job);
        return;
    }

    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "exit");
    json_builder_add_int_value(builder,
                               clawt_exec_result_get_exit_status(exec));
    json_builder_set_member_name(builder, "stdout");
    json_builder_add_string_value(builder, clawt_exec_result_get_stdout(exec));
    json_builder_set_member_name(builder, "stderr");
    json_builder_add_string_value(builder, clawt_exec_result_get_stderr(exec));

    /*
     * How long this command waited for its machine to be woken, which is
     * not part of its timeout; 0 when it did not.
     */
    json_builder_set_member_name(builder, "wake_ms");
    json_builder_add_int_value(builder,
                               clawt_exec_result_get_wake_usec(exec) / 1000);
    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        job->pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(job->pending),
                               json_builder_get_root(builder)));
    clawt_daemon_exec_job_free(job);
}


void
clawt_daemon_lifecycle_job_free(LifecycleJob *job)
{
    g_clear_object(&job->daemon);
    g_clear_object(&job->computer);
    g_free(job->agent_id);
    g_free(job->owner);
    g_free(job);
}

static const gchar *
lifecycle_name(ClawtComputerLifecycle op)
{
    switch (op) {
    case CLAWT_COMPUTER_LIFECYCLE_START:
        return "start";
    case CLAWT_COMPUTER_LIFECYCLE_STOP:
        return "stop";
    case CLAWT_COMPUTER_LIFECYCLE_FIRST_USE:
        return "first-use start";
    case CLAWT_COMPUTER_LIFECYCLE_TEARDOWN:
        return "teardown";
    case CLAWT_COMPUTER_LIFECYCLE_RESTART:
    default:
        return "restart";
    }
}

void
clawt_daemon_on_ipc_lifecycle_finished(GObject *source, GAsyncResult *result,
                                       gpointer user_data)
{
    LifecycleJob *job = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    gboolean ok;

    ok = clawt_computer_lifecycle_finish(CLAWT_COMPUTER(source), result,
                                         &error);
    clawt_daemon_machine_release(job->daemon, job->owner);
    clawt_daemon_start_the_waiting(job->daemon);

    /*
     * Recorded whichever way it went, and beside the exec trail rather
     * than in a log line: powering an agent's machine off is the second
     * most consequential thing this socket can do, and a trail holding
     * only the successes reads as "it did not happen" rather than as
     * "we do not know what it did".
     */
    {
        ClawtEvent *event = clawt_event_new("computer.power", job->agent_id);

        clawt_event_set_detail(event, "action", lifecycle_name(job->op));
        clawt_event_set_detail(event, "result", ok ? "ok" : "failed");
        clawt_event_bus_publish(job->daemon->bus, event);
        clawt_event_free(event);
    }

    /*
     * The state dot and the computer line both come from the agent, so
     * every client redraws whether or not the verb worked -- a failed
     * stop may still have left the machine somewhere new.
     */
    clawt_event_bus_emit(job->daemon->bus, "agent.changed", job->agent_id);

    if (!ok) {
        clawt_ipc_pending_respond(
            job->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(job->pending),
                                error->code, error->message));
        clawt_daemon_lifecycle_job_free(job);
        return;
    }

    json_builder_begin_object(builder);
    clawt_daemon_add_string_member(builder, "agent", job->agent_id);
    clawt_daemon_add_string_member(builder, "action", lifecycle_name(job->op));
    json_builder_set_member_name(builder, "state");
    json_builder_add_string_value(
        builder, clawt_enum_to_nick(CLAWT_TYPE_COMPUTER_STATE,
                                    clawt_computer_get_state(job->computer)));

    /*
     * Whether this machine survives a stop, not whether one was
     * destroyed just now.  The distinction matters: a fresh computer
     * object knows nothing about a machine it did not start, so
     * reporting an observed removal would mean claiming a destruction
     * that may not have happened -- which the first run of this did,
     * announcing that a container nobody had ever created was gone.
     *
     * As policy it is true either way, and it is the sentence somebody
     * needs: what they had is not coming back.
     */
    json_builder_set_member_name(builder, "removes");
    json_builder_add_boolean_value(
        builder, job->removes && job->op != CLAWT_COMPUTER_LIFECYCLE_START);

    json_builder_end_object(builder);

    clawt_ipc_pending_respond(
        job->pending,
        clawt_ipc_response_new(clawt_ipc_pending_get_request(job->pending),
                               json_builder_get_root(builder)));
    clawt_daemon_lifecycle_job_free(job);
}

/*
 * The client surface, one file per verb family.
 *
 * The order is the order these were in when this was one chain of
 * `if (g_strcmp0(kind, ...))`.  No kind is spelled in two families, so
 * nothing depends on it; it is kept so that a reader can follow this
 * against the chain it came from.
 */
static const ClawtDaemonFamilyFunc family_handlers[] = {
    clawt_daemon_handle_control,
    clawt_daemon_handle_hold,
    clawt_daemon_handle_device,
    clawt_daemon_handle_view,
    clawt_daemon_handle_call,
    clawt_daemon_handle_attachment,
    clawt_daemon_handle_misc,
    clawt_daemon_handle_agent,
    clawt_daemon_handle_memory,
    clawt_daemon_handle_sentinel,
    clawt_daemon_handle_rescue,
    clawt_daemon_handle_steps,
    clawt_daemon_handle_mount,
    clawt_daemon_handle_egress,
    clawt_daemon_handle_broker,
    clawt_daemon_handle_mailserver,
    clawt_daemon_handle_inbox,
    clawt_daemon_handle_image,
    clawt_daemon_handle_team,
    clawt_daemon_handle_project,
    clawt_daemon_handle_revision,
    clawt_daemon_handle_fleet,
    clawt_daemon_handle_room,
    clawt_daemon_handle_session,
    clawt_daemon_handle_notice,
    clawt_daemon_handle_mailbox,
    clawt_daemon_handle_task,
    clawt_daemon_handle_provenance,
    clawt_daemon_handle_computer,
    clawt_daemon_handle_screen,
    clawt_daemon_handle_design,
    clawt_daemon_handle_connector,
    clawt_daemon_handle_integration,
    clawt_daemon_handle_matrix_verify,
    clawt_daemon_handle_routine,
    clawt_daemon_handle_wait,
    clawt_daemon_handle_trigger,
    clawt_daemon_handle_grok,
    clawt_daemon_handle_provider_usage,
    clawt_daemon_handle_ephemeral,
    clawt_daemon_handle_office,
    clawt_daemon_handle_federation,
    clawt_daemon_handle_config,
    clawt_daemon_handle_skill_tests,
    clawt_daemon_handle_rehearsal,
    clawt_daemon_handle_skill,
    clawt_daemon_handle_skill_proposal,
    clawt_daemon_handle_teach,
    clawt_daemon_handle_activity,
    clawt_daemon_handle_browser,
    clawt_daemon_handle_orchestration,
};

static JsonNode *handle_request(ClawtDaemon *self, JsonNode *request);
static JsonNode *handle_request_reading_ahead(ClawtDaemon *self,
                                              JsonNode    *request);

static JsonNode *handle_request_acting(ClawtDaemon *self,
                                       JsonNode    *request);

/*
 * Every request, wherever it came from.
 *
 * A request that queued renders (VENTURE #358) is not answered before
 * they land: its reply would otherwise describe files that do not say it
 * yet.  Over a connection the IPC server's reply gate holds the reply
 * (daemon-render.c); a request with no connection to answer later -- a
 * test, anything in-process -- waits for the worker here, as it already
 * waits for a config save (handle_request_saving()).
 */
JsonNode *
clawt_daemon_handle_request(ClawtDaemon *self, JsonNode *request)
{
    guint64 stamp;
    JsonNode *reply;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    stamp = clawt_daemon_render_stamp(self);
    reply = handle_request_acting(self, request);

    if (reply != NULL &&
        (self->ipc_server == NULL ||
         !clawt_ipc_server_can_defer(self->ipc_server))) {
        reply = clawt_daemon_task_settle_in_process(self, request, reply);
        reply = clawt_daemon_render_settle_in_process(self, stamp, reply);
    }

    return reply;
}

static JsonNode *
handle_request_acting(ClawtDaemon *self, JsonNode *request)
{
    JsonObject *frame;
    const gchar *acting = NULL;
    const gchar *connection_agent;
    JsonNode *reply;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    frame = (request != NULL && JSON_NODE_HOLDS_OBJECT(request))
            ? json_node_get_object(request) : NULL;

    /*
     * Who a save made by this request is attributed to, for the change
     * notes and the revision history.  An owner or device credential is
     * the operator -- unless the CLI was run in an agent's shell, which
     * says so with `acting_agent` (CLAWTILLA_AGENT_ID, set on every
     * agent's process).  That hint names; it never grants: the request
     * is still judged on the credential that sent it, and the note says
     * "via the CLI".  A name that is not one of our agents is ignored.
     * Here rather than at the socket, so every door into the handler
     * attributes the same way.
     */
    /*
     * On an agent's own socket the connection is the agent, and that is
     * who a save is credited to -- the frame's `acting_agent` is not
     * read at all.  It is only a name, but a name that credits work to
     * somebody: an agent's process could otherwise send `acting_agent:
     * beta` and have its change notes and revisions say beta made them.
     * A mismatching one is refused by the agent filter before this runs
     * (daemon-agent-socket.c); this is the other half, so nothing that
     * reaches the handler from an agent socket can be credited elsewhere.
     * No `via`: it is the agent's own credential, not the operator's
     * carried through the CLI.
     */
    connection_agent = (self->ipc_server != NULL)
        ? clawt_ipc_server_get_current_agent(self->ipc_server) : NULL;

    if (connection_agent != NULL) {
        clawt_change_actor_push(connection_agent, NULL);
        reply = handle_request_reading_ahead(self, request);
        clawt_change_actor_pop();

        return reply;
    }

    if (frame != NULL && json_object_has_member(frame, "acting_agent")) {
        JsonNode *node = json_object_get_member(frame, "acting_agent");

        if (JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING)
            acting = json_node_get_string(node);

        if (acting != NULL && (self->agents == NULL ||
            clawt_agent_manager_get(self->agents, acting) == NULL))
            acting = NULL;
    }

    clawt_change_actor_push(acting != NULL ? acting : "user",
                            acting != NULL ? "cli" : NULL);
    reply = handle_request_reading_ahead(self, request);
    clawt_change_actor_pop();

    return reply;
}

/* ── A request's saves (VENTURE #243) ─────────────────────────────── */

/* posts confirmed once on disk, below (VENTURE #361) */
static gchar *post_failure_text(const GError *error);
static JsonNode *ipc_failure_reply(JsonNode *request, gint code,
                                   const gchar *text);

typedef struct {
    ClawtDaemon     *daemon;     /* owned */
    JsonNode        *request;    /* owned */
    JsonNode        *reply;      /* owned */
    ClawtIpcPending *pending;    /* nullable */
    ClawtLink       *link;       /* owned, nullable: a link tool call */
    gchar           *link_id;    /* the link's mcp.request id */
    GPtrArray       *saves;      /* ClawtConfigSave *, owned */
    GPtrArray       *outcomes;   /* SaveOutcome *, owned */
    GError          *late_error; /* an outcome's failure: the answer */
    guint            waiting;

    /*
     * The posts the request made (VENTURE #361), held until they land:
     * waited for with the saves, one count of @waiting between them.
     * @posted once they have; @post_error when the file refused one.
     */
    ClawtMailboxRouterCapture *capture;
    ClawtConfigSaveFunc        posts_func;
    gboolean                   posted;
    GError                    *post_error;

    /* A save scope outside a request (VENTURE #250): told when settled. */
    ClawtDaemonSaveOutcome settled;
    gpointer               settled_data;
    GDestroyNotify         settled_destroy;

    /* An in-process request's saves have all landed (VENTURE #400). */
    gboolean               landed;
} SaveWait;

typedef struct {
    ClawtDaemonSaveOutcome func;
    gpointer               data;
    GDestroyNotify         destroy;
} SaveOutcome;

static void
save_outcome_free(SaveOutcome *outcome)
{
    if (outcome->destroy != NULL)
        outcome->destroy(outcome->data);
    g_free(outcome);
}

void
clawt_daemon_after_save(ClawtDaemon            *self,
                        ClawtDaemonSaveOutcome  func,
                        gpointer                data,
                        GDestroyNotify          destroy)
{
    SaveOutcome *outcome;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(func != NULL);

    /* No request collecting saves: the save is on its way; call it good. */
    if (self->save_outcomes == NULL) {
        func(self, NULL, data);
        if (destroy != NULL)
            destroy(data);
        return;
    }

    outcome = g_new0(SaveOutcome, 1);
    outcome->func = func;
    outcome->data = data;
    outcome->destroy = destroy;
    g_ptr_array_add(self->save_outcomes, outcome);
}

/* ── A reload after the request's saves (VENTURE #249) ─────────────── */

typedef struct {
    ClawtDaemonReloaded    then;
    ClawtDaemonSaveOutcome done;   /* or this: told the failure too */
    gpointer               data;
    GDestroyNotify         destroy;
} ReloadAfter;

static void
reload_after_free(gpointer data)
{
    ReloadAfter *after = data;

    if (after->destroy != NULL)
        after->destroy(after->data);
    g_free(after);
}

static void
reload_outcome(ClawtDaemon *self, const GError *refused, gpointer data)
{
    ReloadAfter *after = data;
    g_autoptr(GError) error = NULL;
    gboolean reloaded;

    /*
     * Refused: the file holds a hand edit and memory holds a change that
     * was never written.  Reloaded from the file as it stands, as the
     * reload did when it ran straight after the save, so the two agree;
     * the request is answered as the refusal and @then is not run.
     */
    if (refused != NULL) {
        if (!clawt_daemon_reload(self, &error))
            g_warning("config: reload after a refused save failed: %s",
                      error->message);
        if (after->done != NULL)
            after->done(self, refused, after->data);
        return;
    }

    /*
     * Landed: from the text it wrote, unless a later request's save is
     * still queued behind it -- then the file, after waiting for it.
     */
    reloaded = clawt_config_has_unapplied_saves(self->config)
        ? clawt_daemon_reload(self, &error)
        : clawt_daemon_reload_from_saved(self, &error);

    if (!reloaded) {
        if (error == NULL)
            g_set_error_literal(&error, CLAWT_ERROR, CLAWT_ERROR_FAILED,
                                "the reload after the save failed");
        if (after->done != NULL)
            after->done(self, error, after->data);
        if (self->settle_error != NULL && *self->settle_error == NULL)
            *self->settle_error = g_steal_pointer(&error);
        else
            g_warning("config: reload after a save failed: %s",
                      error->message);
        return;
    }

    if (after->then != NULL)
        after->then(self, after->data);
    if (after->done != NULL)
        after->done(self, NULL, after->data);
}

void
clawt_daemon_reload_after_save_full(ClawtDaemon            *self,
                                    ClawtDaemonSaveOutcome  done,
                                    gpointer                data,
                                    GDestroyNotify          destroy)
{
    ReloadAfter *after;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(done != NULL);

    /* No request collecting saves: reloaded now, waiting for the writer. */
    if (self->save_outcomes == NULL) {
        g_autoptr(GError) error = NULL;

        clawt_daemon_reload(self, &error);
        done(self, error, data);
        if (destroy != NULL)
            destroy(data);
        return;
    }

    after = g_new0(ReloadAfter, 1);
    after->done = done;
    after->data = data;
    after->destroy = destroy;
    clawt_daemon_after_save(self, reload_outcome, after, reload_after_free);
}

/* ── Changing a held answer as the saves settle (VENTURE #251) ─────── */

gboolean
clawt_daemon_settle_reply(ClawtDaemon *self, JsonNode *reply)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(reply != NULL, FALSE);

    if (self->settle_reply == NULL)
        return FALSE;

    if (*self->settle_reply != NULL)
        json_node_unref(*self->settle_reply);
    *self->settle_reply = reply;
    return TRUE;
}

/*
 * The first tool result's text in @node: a bare MCP response (a link
 * tool call), or one wrapped as an IPC reply's "response" (mcp.call).
 */
static gboolean
replace_tool_text(JsonNode *node, const gchar *text)
{
    JsonObject *object;
    static const gchar *const inner[] = { "result", "response", NULL };
    guint i;

    if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
        return FALSE;

    object = json_node_get_object(node);

    if (json_object_has_member(object, "content")) {
        JsonNode *content = json_object_get_member(object, "content");
        JsonArray *array;
        guint n;

        if (!JSON_NODE_HOLDS_ARRAY(content))
            return FALSE;

        array = json_node_get_array(content);
        for (n = 0; n < json_array_get_length(array); n++) {
            JsonObject *block = json_array_get_object_element(array, n);

            if (block != NULL && json_object_has_member(block, "text")) {
                json_object_set_string_member(block, "text", text);
                return TRUE;
            }
        }
        return FALSE;
    }

    for (i = 0; inner[i] != NULL; i++)
        if (json_object_has_member(object, inner[i]) &&
            replace_tool_text(json_object_get_member(object, inner[i]),
                              text))
            return TRUE;

    return FALSE;
}

gboolean
clawt_daemon_settle_tool_text(ClawtDaemon *self, const gchar *text)
{
    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(text != NULL, FALSE);

    if (self->settle_reply == NULL)
        return FALSE;

    return replace_tool_text(*self->settle_reply, text);
}

gboolean
clawt_daemon_reload_after_save(ClawtDaemon          *self,
                               ClawtDaemonReloaded   then,
                               gpointer              data,
                               GDestroyNotify        destroy,
                               GError              **error)
{
    ReloadAfter *after;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    /* No request collecting saves: reloaded now, waiting for the writer. */
    if (self->save_outcomes == NULL) {
        gboolean reloaded = clawt_daemon_reload(self, error);

        if (reloaded && then != NULL)
            then(self, data);
        if (destroy != NULL)
            destroy(data);
        return reloaded;
    }

    after = g_new0(ReloadAfter, 1);
    after->then = then;
    after->data = data;
    after->destroy = destroy;
    clawt_daemon_after_save(self, reload_outcome, after, reload_after_free);
    return TRUE;
}

typedef struct {
    gchar *kind;
    gchar *id;
} ReloadEvent;

static void
reload_event_free(gpointer data)
{
    ReloadEvent *event = data;

    g_free(event->kind);
    g_free(event->id);
    g_free(event);
}

static void
emit_reloaded(ClawtDaemon *self, gpointer data)
{
    ReloadEvent *event = data;

    clawt_event_bus_emit(self->bus, event->kind, event->id);
}

gboolean
clawt_daemon_reload_after_save_emit(ClawtDaemon  *self,
                                    const gchar  *event_kind,
                                    const gchar  *id,
                                    GError      **error)
{
    ReloadEvent *event;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);
    g_return_val_if_fail(event_kind != NULL, FALSE);

    event = g_new0(ReloadEvent, 1);
    event->kind = g_strdup(event_kind);
    event->id = g_strdup(id);

    return clawt_daemon_reload_after_save(self, emit_reloaded, event,
                                          reload_event_free, error);
}

/*
 * Every save the request made has landed: the reply it gave, or -- when
 * the file had been edited by hand and a save was refused -- that
 * refusal, with each handler's own undo run first.
 */
/*
 * Runs the request's outcomes and says why it failed: a refused save
 * first, else an outcome's own failure (a reload after the save), else
 * %NULL.
 */
static const GError *
settle_outcomes(SaveWait *wait)
{
    const GError *refused = NULL;
    GError **outer = wait->daemon->settle_error;
    JsonNode **outer_reply = wait->daemon->settle_reply;
    guint i;

    for (i = 0; i < wait->saves->len && refused == NULL; i++)
        refused = clawt_config_save_get_error(
            g_ptr_array_index(wait->saves, i));

    wait->daemon->settle_error = &wait->late_error;
    wait->daemon->settle_reply = (wait->reply != NULL) ? &wait->reply : NULL;

    for (i = 0; i < wait->outcomes->len; i++) {
        SaveOutcome *outcome = g_ptr_array_index(wait->outcomes, i);

        outcome->func(wait->daemon, refused, outcome->data);
    }

    wait->daemon->settle_error = outer;
    wait->daemon->settle_reply = outer_reply;

    return refused != NULL ? refused : wait->late_error;
}

/*
 * What a refused save says, with what became of the request's messages
 * (VENTURE #361): a request that posted and saved hears both.
 */
static gchar *
refusal_text(SaveWait *wait, const GError *refused)
{
    g_autofree gchar *posts = NULL;

    if (!wait->posted)
        return g_strdup(refused->message);

    if (wait->post_error == NULL)
        return g_strconcat(refused->message,
                           " (The message it sent was queued.)", NULL);

    posts = post_failure_text(wait->post_error);
    return g_strdup_printf("%s (%s)", refused->message, posts);
}

static JsonNode *
saves_settled(SaveWait *wait)
{
    const GError *refused = settle_outcomes(wait);
    JsonNode *reply;

    if (refused != NULL) {
        g_autofree gchar *text = refusal_text(wait, refused);

        reply = clawt_ipc_error_new(wait->request, refused->code, text);
        g_clear_pointer(&wait->reply, json_node_unref);
        return reply;
    }

    /* the saves landed; a post did not */
    if (wait->post_error != NULL) {
        g_autofree gchar *text = post_failure_text(wait->post_error);

        reply = ipc_failure_reply(wait->request, CLAWT_ERROR_FAILED, text);
        g_clear_pointer(&wait->reply, json_node_unref);
        return reply;
    }

    return g_steal_pointer(&wait->reply);
}

/* A link tool call's answer, sent once its renders have landed. */
typedef struct {
    ClawtLink *link;
    gchar     *id;
    JsonNode  *reply;
} LinkAnswer;

static void
link_answer_free(gpointer data)
{
    LinkAnswer *answer = data;

    /* Sent as it stands if the daemon stopped first. */
    if (answer->reply != NULL)
        clawt_link_answer_mcp(answer->link, answer->id, answer->reply);
    g_clear_pointer(&answer->reply, json_node_unref);
    g_object_unref(answer->link);
    g_free(answer->id);
    g_free(answer);
}

static void
on_link_answer_ready(ClawtDaemon *self, gpointer data)
{
    LinkAnswer *answer = data;

    (void)self;

    clawt_link_answer_mcp(answer->link, answer->id, answer->reply);
    g_clear_pointer(&answer->reply, json_node_unref);
}

/*
 * A link tool call's saves have landed (VENTURE #248): its answer, or a
 * refused save as the tool's own error, sent down the link now.
 */
static void
link_settled(SaveWait *wait)
{
    const GError *refused = settle_outcomes(wait);
    g_autoptr(JsonNode) reply = NULL;

    if (refused != NULL) {
        g_autofree gchar *text = refusal_text(wait, refused);

        reply = clawt_mcp_tools_refusal(wait->request, text);
    } else if (wait->post_error != NULL) {
        g_autofree gchar *text = post_failure_text(wait->post_error);

        reply = clawt_mcp_tools_refusal(wait->request, text);
    } else {
        reply = g_steal_pointer(&wait->reply);
    }

    if (reply == NULL)
        return;

    /*
     * After whatever the call queued has landed -- its renders, and an
     * agent start it reports (VENTURE #358) -- as an operator's reply
     * waits through the IPC server's reply gate.  At once when nothing
     * is outstanding.
     */
    {
        LinkAnswer *answer = g_new0(LinkAnswer, 1);

        answer->link = g_object_ref(wait->link);
        answer->id = g_strdup(wait->link_id);
        answer->reply = g_steal_pointer(&reply);
        clawt_daemon_render_after(wait->daemon,
                                  clawt_daemon_render_stamp(wait->daemon),
                                  on_link_answer_ready, answer,
                                  link_answer_free);
    }
}

static void
save_wait_free(SaveWait *wait)
{
    if (wait->settled_destroy != NULL)
        wait->settled_destroy(wait->settled_data);
    g_object_unref(wait->daemon);
    g_clear_pointer(&wait->request, json_node_unref);
    g_clear_pointer(&wait->reply, json_node_unref);
    g_clear_object(&wait->link);
    g_free(wait->link_id);
    g_clear_error(&wait->late_error);
    g_clear_error(&wait->post_error);
    clawt_mailbox_router_capture_free(wait->capture);
    g_ptr_array_unref(wait->saves);
    g_ptr_array_unref(wait->outcomes);
    g_free(wait);
}

static void
on_save_landed(ClawtConfigSave *save, gpointer data)
{
    SaveWait *wait = data;

    (void)save;

    if (--wait->waiting > 0)
        return;

    if (wait->settled != NULL)
        wait->settled(wait->daemon, settle_outcomes(wait),
                      wait->settled_data);
    else if (wait->link != NULL)
        link_settled(wait);
    else
        clawt_ipc_pending_respond(g_steal_pointer(&wait->pending),
                                  saves_settled(wait));
    save_wait_free(wait);
}

/*
 * One in-process request's saves have all landed (VENTURE #400).  Only
 * says so: the caller below is turning the loop, and it frees @wait.
 */
static void
on_save_landed_in_process(ClawtConfigSave *save, gpointer data)
{
    SaveWait *wait = data;

    (void)save;

    if (--wait->waiting > 0)
        return;

    wait->landed = TRUE;
}

/*
 * An in-process request's answer once its saves are on disk: a test, or
 * an embedder calling clawt_daemon_handle_request() with no connection
 * to answer later (the daemon's own dispatch always has one, and defers
 * instead).
 *
 * It used to block in clawt_config_save_wait() -- a g_cond_wait() on the
 * writer thread's file write, fsync and rename -- and when that caller
 * was on the daemon's context, nothing else was dispatched until the
 * disk answered (VENTURE #400).  Now a caller that can own the daemon's
 * context waits by turning it, as clawt_daemon_render_flush() waits for
 * the render worker: the save's own completion arrives as a source on
 * that context, and every other source is dispatched meanwhile.  Only a
 * caller on another thread, which holds no loop the daemon needs, still
 * blocks on the writer.  Either way the reply is the same one the
 * deferred path gives, refusal and all.  Takes @wait.
 */
static void wait_for_each_save(SaveWait *wait, ClawtConfigSaveFunc func);

static JsonNode *
saves_wait_in_process(ClawtDaemon *self, SaveWait *wait)
{
    GMainContext *context = self->main_context != NULL
        ? self->main_context : g_main_context_default();
    JsonNode *reply;
    guint i;

    if (g_main_context_acquire(context)) {
        /*
         * Pushed as well as iterated, as the context is when the daemon
         * runs it: iterating does not push, and libsoup attaches the
         * sources of a request already in flight to the thread-default
         * from inside its own callbacks -- an in-process broker.serve
         * started a tailscaled request before its save, and with the
         * wait unpushed that request's answer went to a context nobody
         * runs and the serve state stayed pending for ever.
         */
        g_main_context_push_thread_default(context);
        wait_for_each_save(wait, on_save_landed_in_process);

        while (!wait->landed)
            g_main_context_iteration(context, TRUE);

        g_main_context_pop_thread_default(context);
        g_main_context_release(context);
    } else {
        for (i = 0; i < wait->saves->len; i++)
            clawt_config_save_wait(g_ptr_array_index(wait->saves, i));
    }

    reply = saves_settled(wait);
    save_wait_free(wait);

    return reply;
}

/*
 * The request, with its reply held until the configuration it changed is
 * on disk (VENTURE #243): written on the config's own thread meanwhile,
 * the request deferred, and a refused save answered as the refusal.  An
 * in-process request waits for the writer instead.
 */
/* A deferring handler's saves: only the undo waits for them. */
static void
on_save_landed_quietly(ClawtConfigSave *save, gpointer data)
{
    SaveWait *wait = data;

    (void)save;

    if (--wait->waiting > 0)
        return;

    {
        JsonNode *refusal = saves_settled(wait);

        if (refusal != NULL)
            json_node_unref(refusal);
    }

    save_wait_free(wait);
}

/*
 * @func for every save @wait holds, once each has landed.  One count more
 * than there are saves is held across the loop and given back after it:
 * a save already applied calls back at once, and the last callback frees
 * @wait, which the loop must not then read.
 */
/* The request's posts have landed: one more of @wait's counts. */
static void
on_save_wait_posts_landed(const GError *error, gpointer data)
{
    SaveWait *wait = data;

    wait->posted = TRUE;
    if (error != NULL)
        wait->post_error = g_error_copy(error);
    wait->posts_func(NULL, wait);
}

static void
wait_for_each_save(SaveWait *wait, ClawtConfigSaveFunc func)
{
    guint n = wait->saves->len;
    guint i;

    wait->waiting = n + 1;

    /*
     * The posts count as one more save: their news comes from an idle,
     * so never before the count held across this loop is given back.
     */
    if (wait->capture != NULL) {
        wait->waiting++;
        wait->posts_func = func;
        clawt_mailbox_router_capture_wait(wait->daemon->router,
                                          g_steal_pointer(&wait->capture),
                                          on_save_wait_posts_landed, wait,
                                          NULL);
    }

    for (i = 0; i < n; i++)
        clawt_config_save_when_done(g_ptr_array_index(wait->saves, i), func,
                                    wait);

    func(NULL, wait);
}

/* ── Saves made outside a request (VENTURE #250) ─────────────────── */

struct _ClawtDaemonSaving {
    ClawtConfig *config;          /* owned: collecting, else NULL */
    GPtrArray   *outer_outcomes;  /* borrowed: put back at the end */
};

ClawtDaemonSaving *
clawt_daemon_saving_begin(ClawtDaemon *self)
{
    ClawtDaemonSaving *scope;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);

    scope = g_new0(ClawtDaemonSaving, 1);
    scope->outer_outcomes = self->save_outcomes;

    /*
     * Collecting only when nothing else is: inside a request the saves
     * are already the request's, and with no writer they are written
     * before clawt_config_save() returns.
     */
    if (self->config != NULL &&
        !clawt_config_is_capturing_saves(self->config) &&
        clawt_config_capture_saves(self->config)) {
        scope->config = g_object_ref(self->config);
        self->save_outcomes = g_ptr_array_new_with_free_func(
            (GDestroyNotify)save_outcome_free);
    }

    return scope;
}

typedef struct {
    ClawtDaemonSaveOutcome settled;
    gpointer               data;
    GDestroyNotify         destroy;
} SettledInRequest;

static void
settled_in_request_free(gpointer data)
{
    SettledInRequest *in = data;

    if (in->destroy != NULL)
        in->destroy(in->data);
    g_free(in);
}

/*
 * A scope that ended inside a request: settled with the request's saves,
 * and told of a reload that failed after them as well as of a refusal --
 * it runs after the outcomes registered before it.
 */
static void
settled_in_request(ClawtDaemon *self, const GError *refused, gpointer data)
{
    SettledInRequest *in = data;
    const GError *error = refused;

    if (error == NULL && self->settle_error != NULL)
        error = *self->settle_error;

    in->settled(self, error, in->data);
}

void
clawt_daemon_saving_end(ClawtDaemon            *self,
                        ClawtDaemonSaving      *scope,
                        ClawtDaemonSaveOutcome  settled,
                        gpointer                data,
                        GDestroyNotify          destroy)
{
    SaveWait *wait;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(scope != NULL);

    /*
     * Not collecting.  Inside a request, the callback goes with its
     * saves; with no writer, everything has already happened.
     */
    if (scope->config == NULL) {
        g_free(scope);

        if (settled == NULL) {
            if (destroy != NULL)
                destroy(data);
            return;
        }

        if (self->save_outcomes != NULL) {
            SettledInRequest *in = g_new0(SettledInRequest, 1);

            in->settled = settled;
            in->data = data;
            in->destroy = destroy;
            clawt_daemon_after_save(self, settled_in_request, in,
                                    settled_in_request_free);
            return;
        }

        settled(self, NULL, data);
        if (destroy != NULL)
            destroy(data);
        return;
    }

    wait = g_new0(SaveWait, 1);
    wait->daemon = g_object_ref(self);
    wait->saves = clawt_config_take_captured_saves(scope->config);
    wait->outcomes = g_steal_pointer(&self->save_outcomes);
    wait->settled = settled;
    wait->settled_data = data;
    wait->settled_destroy = destroy;
    self->save_outcomes = scope->outer_outcomes;
    g_object_unref(scope->config);
    g_free(scope);

    if (wait->saves == NULL)
        wait->saves = g_ptr_array_new();

    /* Nothing saved: the outcomes, and @settled, now. */
    if (wait->saves->len == 0) {
        const GError *error = settle_outcomes(wait);

        if (wait->settled != NULL)
            wait->settled(self, error, wait->settled_data);
        save_wait_free(wait);
        return;
    }

    wait_for_each_save(wait, on_save_landed);
}

typedef struct {
    ClawtIpcPending *pending;
    JsonNode        *reply;
    gchar           *error_prefix;
} SettledReply;

static void
settled_reply_free(gpointer data)
{
    SettledReply *answer = data;

    /* Never answered (the daemon went away first): said so now. */
    if (answer->pending != NULL)
        clawt_ipc_pending_respond(answer->pending,
            clawt_ipc_error_new(clawt_ipc_pending_get_request(answer->pending),
                                CLAWT_ERROR_FAILED,
                                "the request ended before its save did"));
    g_clear_pointer(&answer->reply, json_node_unref);
    g_free(answer->error_prefix);
    g_free(answer);
}

static void
settled_respond(ClawtDaemon *self, const GError *error, gpointer data)
{
    SettledReply *answer = data;
    JsonNode *request = clawt_ipc_pending_get_request(answer->pending);

    (void)self;

    if (error != NULL) {
        g_autofree gchar *message = g_strconcat(
            answer->error_prefix != NULL ? answer->error_prefix : "",
            error->message, NULL);

        clawt_ipc_pending_respond(g_steal_pointer(&answer->pending),
                                  clawt_ipc_error_new(request, error->code,
                                                      message));
        return;
    }

    clawt_ipc_pending_respond(g_steal_pointer(&answer->pending),
                              g_steal_pointer(&answer->reply));
}

void
clawt_daemon_saving_end_respond(ClawtDaemon       *self,
                                ClawtDaemonSaving *scope,
                                ClawtIpcPending   *pending,
                                JsonNode          *reply,
                                const gchar       *error_prefix)
{
    SettledReply *answer;

    g_return_if_fail(CLAWT_IS_DAEMON(self));
    g_return_if_fail(pending != NULL);

    answer = g_new0(SettledReply, 1);
    answer->pending = pending;
    answer->reply = reply;
    answer->error_prefix = g_strdup(error_prefix);
    clawt_daemon_saving_end(self, scope, settled_respond, answer,
                            settled_reply_free);
}

/* ── Posts confirmed once on disk (VENTURE #361) ───────────────────── */

/*
 * A request that queued a message answers only once the message is in
 * its recipient's mailbox file.
 *
 * The mailbox writes its in-memory copy first and the file after, on the
 * store writer, so the main context never waits on the disk.  For a
 * lease or an acknowledgement that is fine: a crash in between costs a
 * redelivery.  For a post it is not: the sender was told "queued", and a
 * queued message survives a crash.  So every post a request makes is
 * captured by the router and held -- no lease takes it -- and the reply
 * is deferred until the writer has committed each one to its file.  If
 * the file refuses one, the post is withdrawn from the copy (it was
 * never delivered, being held) and the sender is told it failed instead.
 *
 * A request that also saves the configuration waits for both in one
 * SaveWait (wait_for_each_save()), and its answer carries both outcomes:
 * a refused save is still the answer, saying whether the messages were
 * queued, and a refused post is the answer otherwise.
 *
 * Only when the reply can be deferred: an in-process call (a test, the
 * daemon talking to itself) has nobody to answer later, and is answered
 * as it always was, its posts plain.
 */

/* The capture for one request, if its answer can wait for its posts. */
static ClawtMailboxRouterCapture *
posts_capture_begin(ClawtDaemon *self, gboolean can_answer_later)
{
	if (self->router == NULL || !can_answer_later)
		return NULL;

	return clawt_mailbox_router_capture_begin(self->router);
}

static ClawtMailboxRouterCapture *
posts_capture_end(ClawtDaemon *self, ClawtMailboxRouterCapture *capture)
{
	if (capture == NULL)
		return NULL;

	return clawt_mailbox_router_capture_end(self->router, capture);
}

/* Whether a request on the daemon's own socket can be answered later. */
static gboolean
ipc_can_defer(ClawtDaemon *self)
{
	return self->ipc_server != NULL &&
	       clawt_ipc_server_can_defer(self->ipc_server);
}

/* What the sender is told when a post did not reach the disk. */
static gchar *
post_failure_text(const GError *error)
{
	return g_strdup_printf("The message was not queued: %s. Nothing was "
	                       "delivered; it is safe to send it again.",
	                       error->message);
}

/* The tool call a tool.rpc frame carries, if it is one. */
static JsonNode *
tool_rpc_of(JsonNode *request)
{
	JsonObject *payload;

	if (g_strcmp0(clawt_ipc_frame_get_kind(request), "tool.rpc") != 0)
		return NULL;

	payload = clawt_ipc_frame_get_payload(request);
	if (payload == NULL || !json_object_has_member(payload, "request"))
		return NULL;

	return json_object_get_member(payload, "request");
}

/*
 * The IPC answer to @request when @text is a failure: for a tool.rpc, a
 * tool result with isError -- as every refusal a tool makes, so the model
 * reads the reason and does not take it for a broken tool -- and an IPC
 * error for anything else.
 */
static JsonNode *
ipc_failure_reply(JsonNode *request, gint code, const gchar *text)
{
	JsonNode *rpc = tool_rpc_of(request);
	g_autoptr(JsonBuilder) builder = NULL;

	if (rpc == NULL)
		return clawt_ipc_error_new(request, code, text);

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "response");
	json_builder_add_value(builder, clawt_mcp_tools_refusal(rpc, text));
	json_builder_end_object(builder);

	return clawt_ipc_response_new(request, json_builder_get_root(builder));
}

/* One request's answer, held until its posts land. */
typedef struct {
	ClawtIpcPending *pending;    /* the IPC request, or NULL */
	ClawtLink       *link;       /* or the link's tool call, owned */
	gchar           *link_id;
	JsonNode        *rpc;        /* the link's JSON-RPC request */
	JsonNode        *reply;      /* what the handler answered */
} PostedReply;

static void
posted_reply_free(gpointer data)
{
	PostedReply *posted = data;

	/* answered in on_posts_landed(); anything left is a bug, said so */
	if (posted->pending != NULL) {
		ClawtIpcPending *pending = g_steal_pointer(&posted->pending);

		clawt_ipc_pending_respond(pending,
			clawt_ipc_error_new(clawt_ipc_pending_get_request(pending),
				CLAWT_ERROR_FAILED,
				"the request ended before its message was written"));
	}
	g_clear_object(&posted->link);
	g_free(posted->link_id);
	g_clear_pointer(&posted->rpc, json_node_unref);
	g_clear_pointer(&posted->reply, json_node_unref);
	g_free(posted);
}

/* Every post the request made is on disk, or one was refused. */
static void
on_posts_landed(const GError *error, gpointer data)
{
	PostedReply *posted = data;
	g_autofree gchar *text = NULL;

	if (error != NULL)
		text = post_failure_text(error);

	/* a tool call over the agent's link */
	if (posted->link != NULL) {
		g_autoptr(JsonNode) answer = (error == NULL)
			? g_steal_pointer(&posted->reply)
			: clawt_mcp_tools_refusal(posted->rpc, text);

		if (answer != NULL)
			clawt_link_answer_mcp(posted->link, posted->link_id, answer);
		return;
	}

	if (posted->pending == NULL)
		return;

	{
		ClawtIpcPending *pending = g_steal_pointer(&posted->pending);
		JsonNode *answer = (error == NULL)
			? g_steal_pointer(&posted->reply)
			: ipc_failure_reply(clawt_ipc_pending_get_request(pending),
			                    CLAWT_ERROR_FAILED, text);

		clawt_ipc_pending_respond(pending, answer);
	}
}

/*
 * @reply to @request, sent once @capture's posts land.  %NULL when the
 * answer is deferred; @reply itself when there is nothing to wait for or
 * the request cannot be deferred (its posts are still held until they
 * land, so none is delivered before it is on disk).
 */
static JsonNode *
posts_answer_ipc(ClawtDaemon *self, JsonNode *request, JsonNode *reply,
                 ClawtMailboxRouterCapture *capture)
{
	PostedReply *posted;
	ClawtIpcPending *pending;

	if (capture == NULL)
		return reply;

	/* a handler that deferred its own answer answers when it is ready */
	pending = (reply != NULL)
		? clawt_ipc_server_defer(self->ipc_server, request) : NULL;

	if (pending == NULL) {
		clawt_mailbox_router_capture_wait(self->router, capture, NULL, NULL,
		                                  NULL);
		return reply;
	}

	posted = g_new0(PostedReply, 1);
	posted->pending = pending;
	posted->reply = reply;
	clawt_mailbox_router_capture_wait(self->router, capture, on_posts_landed,
	                                  posted, posted_reply_free);
	return NULL;
}

/* posts_answer_ipc() for a tool call over an agent's link. */
static JsonNode *
posts_answer_link(ClawtDaemon *self, ClawtLink *link, const gchar *id,
                  JsonNode *request, JsonNode *reply,
                  ClawtMailboxRouterCapture *capture)
{
	PostedReply *posted;

	if (capture == NULL)
		return reply;

	if (reply == NULL) {
		clawt_mailbox_router_capture_wait(self->router, capture, NULL, NULL,
		                                  NULL);
		return NULL;
	}

	posted = g_new0(PostedReply, 1);
	posted->reply = reply;
	posted->rpc = json_node_ref(request);
	posted->link = g_object_ref(link);
	posted->link_id = g_strdup(id);
	clawt_mailbox_router_capture_wait(self->router, capture, on_posts_landed,
	                                  posted, posted_reply_free);
	return NULL;
}

/*
 * A tool's work that runs after its request returned -- one an action
 * rule held, a delegation once its checkout exists: its posts captured.
 */
static gpointer
deferred_tool_capture_begin(gpointer user_data)
{
	return posts_capture_begin(CLAWT_DAEMON(user_data), TRUE);
}

/* ...closed straight after, its posts added to what the answer waits on */
static gpointer
deferred_tool_capture_end(gpointer capture, gpointer held, gpointer user_data)
{
	ClawtMailboxRouterCapture *ended =
		posts_capture_end(CLAWT_DAEMON(user_data), capture);

	return clawt_mailbox_router_capture_merge(held, ended);
}

typedef struct {
	GTask    *outer;      /* owned */
	JsonNode *request;    /* owned */
	JsonNode *response;   /* owned */
} DeferredToolAnswer;

static void
deferred_tool_answer_free(gpointer data)
{
	DeferredToolAnswer *answer = data;

	/* never answered: said so rather than leaving the call hanging */
	if (answer->outer != NULL) {
		g_task_return_pointer(answer->outer,
			clawt_mcp_tools_refusal(answer->request,
				"The tool ended before its message was written."),
			(GDestroyNotify)json_node_unref);
		g_clear_object(&answer->outer);
	}
	g_clear_pointer(&answer->request, json_node_unref);
	g_clear_pointer(&answer->response, json_node_unref);
	g_free(answer);
}

static void
on_deferred_tool_posts_landed(const GError *error, gpointer data)
{
	DeferredToolAnswer *answer = data;
	JsonNode *response;

	if (answer->outer == NULL)
		return;

	if (error != NULL) {
		g_autofree gchar *text = post_failure_text(error);

		response = clawt_mcp_tools_refusal(answer->request, text);
	} else {
		response = g_steal_pointer(&answer->response);
	}

	g_task_return_pointer(answer->outer, response,
	                      (GDestroyNotify)json_node_unref);
	g_clear_object(&answer->outer);
}

/* ...and its answer, returned once every post it held is on disk. */
static void
deferred_tool_capture_finish(gpointer held, JsonNode *request,
                             JsonNode *response, GTask *outer,
                             gpointer user_data)
{
	ClawtDaemon *self = CLAWT_DAEMON(user_data);
	DeferredToolAnswer *answer;

	if (held == NULL || self->router == NULL) {
		clawt_mailbox_router_capture_free(held);
		if (outer != NULL) {
			g_task_return_pointer(outer, response,
			                      (GDestroyNotify)json_node_unref);
			g_object_unref(outer);
		} else if (response != NULL) {
			json_node_unref(response);
		}
		return;
	}

	answer = g_new0(DeferredToolAnswer, 1);
	answer->outer = outer;
	answer->request = (request != NULL) ? json_node_ref(request) : NULL;
	answer->response = response;
	clawt_mailbox_router_capture_wait(self->router, held,
	                                  on_deferred_tool_posts_landed, answer,
	                                  deferred_tool_answer_free);
}

static JsonNode *
handle_request_saving(ClawtDaemon *self, JsonNode *request)
{
    g_autoptr(ClawtConfig) config = (self->config != NULL)
        ? g_object_ref(self->config) : NULL;
    GPtrArray *outer_outcomes = self->save_outcomes;
    ClawtMailboxRouterCapture *capture;
    SaveWait *wait;
    gboolean collecting;

    collecting = config != NULL && clawt_config_capture_saves(config);

    if (!collecting) {
        JsonNode *reply;

        capture = posts_capture_begin(self, ipc_can_defer(self));
        reply = handle_request(self, request);
        capture = posts_capture_end(self, capture);
        return posts_answer_ipc(self, request, reply, capture);
    }

    self->save_outcomes = g_ptr_array_new_with_free_func(
        (GDestroyNotify)save_outcome_free);

    wait = g_new0(SaveWait, 1);
    wait->daemon = g_object_ref(self);
    wait->request = json_node_ref(request);
    capture = posts_capture_begin(self, ipc_can_defer(self));
    wait->reply = handle_request(self, request);
    capture = posts_capture_end(self, capture);
    wait->saves = clawt_config_take_captured_saves(config);
    wait->outcomes = g_steal_pointer(&self->save_outcomes);
    self->save_outcomes = outer_outcomes;

    if (wait->saves == NULL)
        wait->saves = g_ptr_array_new();

    /* Nothing saved: answered as it always was, once its posts land. */
    if (wait->saves->len == 0) {
        JsonNode *reply = saves_settled(wait);

        save_wait_free(wait);
        return posts_answer_ipc(self, request, reply, capture);
    }

    /*
     * A handler that deferred its own answer answers when it is ready;
     * its undo still runs if the save is refused, and its posts are held
     * until they land.
     */
    if (wait->reply == NULL) {
        wait->pending = NULL;
        wait_for_each_save(wait, on_save_landed_quietly);
        posts_answer_ipc(self, request, NULL, capture);
        return NULL;
    }

    if (ipc_can_defer(self))
        wait->pending = clawt_ipc_server_defer(self->ipc_server, request);

    /* the saves and the posts, one answer when both have landed */
    if (wait->pending != NULL) {
        wait->capture = capture;
        wait_for_each_save(wait, on_save_landed);
        return NULL;
    }

    /* could not defer after all: the posts land on their own */
    posts_answer_ipc(self, request, NULL, capture);

    /* In-process: nobody to answer later, so the writer is waited for. */
    return saves_wait_in_process(self, wait);
}

/* A waiting tool called over a link: answered when it finishes. */
typedef struct {
    ClawtLink *link;  /* owned */
    gchar     *id;
} LinkToolCall;

static void
on_link_tool_finished(GObject *source, GAsyncResult *result,
                      gpointer user_data)
{
    LinkToolCall *call = user_data;
    g_autoptr(JsonNode) response = NULL;

    response = clawt_mcp_tools_call_finish(CLAWT_MCP_TOOLS(source), result);

    if (response != NULL)
        clawt_link_answer_mcp(call->link, call->id, response);

    g_object_unref(call->link);
    g_free(call->id);
    g_free(call);
}

/*
 * The room a link call says its turn is in, or %NULL.  `room` beside the
 * JSON-RPC members, as `tool.rpc` has it.  Whatever holds the link wrote
 * it, so it is believed under the rule a typing frame is: never another
 * agent's room.  One it may not name counts as none, which is judged by
 * the strictest turn running rather than by a room it chose.
 */
static const gchar *
link_call_room(ClawtDaemon *self, const gchar *agent_id, JsonNode *request)
{
    const gchar *room = clawt_ipc_payload_string(
        json_node_get_object(request), "room");

    if (room == NULL || *room == '\0')
        return NULL;

    if (clawt_daemon_agent_may_type_in_room(self, agent_id, room))
        return room;

    g_info("agent %s: its link named a room that is not its own for a tool "
           "call; the call is taken as naming none", agent_id);
    return NULL;
}

/*
 * One tool call from an agent's link, dispatched as handle_request_saving()
 * dispatches an IPC request: its saves and posts captured, and the answer
 * held until they land (VENTURE #248, #361).  %NULL when the answer is
 * sent later with clawt_link_answer_mcp().
 */
static JsonNode *
link_call_saving(ClawtDaemon *self, ClawtLink *link, JsonNode *request)
{
    g_autoptr(ClawtConfig) config = (self->config != NULL)
        ? g_object_ref(self->config) : NULL;
    GPtrArray *outer_outcomes = self->save_outcomes;
    const gchar *agent_id = clawt_link_get_agent_id(link);
    const gchar *id = clawt_link_get_mcp_request_id(link);
    const gchar *room = link_call_room(self, agent_id, request);
    ClawtMailboxRouterCapture *capture = NULL;
    JsonNode *reply = NULL;
    SaveWait *wait;
    gboolean collecting;

    collecting = config != NULL && clawt_config_capture_saves(config);

    if (collecting)
        self->save_outcomes = g_ptr_array_new_with_free_func(
            (GDestroyNotify)save_outcome_free);

    /* The call itself: on a worker when it waits, here when it does not. */
    if (clawt_mcp_tools_call_defers_in_room(self->mcp_tools, agent_id, room,
                                            request)) {
        LinkToolCall *call = g_new0(LinkToolCall, 1);

        call->link = g_object_ref(link);
        call->id = g_strdup(id);
        clawt_mcp_tools_call_async(self->mcp_tools, agent_id, room, request,
                                   on_link_tool_finished, call);
    } else {
        /* a link call is always answered later, with clawt_link_answer_mcp() */
        capture = posts_capture_begin(self, TRUE);
        reply = clawt_mcp_tools_call(self->mcp_tools, agent_id, room,
                                     request);
        capture = posts_capture_end(self, capture);
    }

    if (!collecting)
        return posts_answer_link(self, link, id, request, reply, capture);

    wait = g_new0(SaveWait, 1);
    wait->daemon = g_object_ref(self);
    wait->request = json_node_ref(request);
    wait->reply = reply;
    wait->saves = clawt_config_take_captured_saves(config);
    wait->outcomes = g_steal_pointer(&self->save_outcomes);
    self->save_outcomes = outer_outcomes;

    if (wait->saves == NULL)
        wait->saves = g_ptr_array_new();

    /* Nothing saved: answered as it always was, once its posts land. */
    if (wait->saves->len == 0) {
        settle_outcomes(wait);
        reply = g_steal_pointer(&wait->reply);
        save_wait_free(wait);
        return posts_answer_link(self, link, id, request, reply, capture);
    }

    /* A waiting tool answers itself; only its undo waits for the saves. */
    if (wait->reply == NULL) {
        wait_for_each_save(wait, on_save_landed_quietly);
        posts_answer_link(self, link, id, request, NULL, capture);
        return NULL;
    }

    wait->link = g_object_ref(link);
    wait->link_id = g_strdup(id);
    wait->capture = capture;
    wait_for_each_save(wait, on_save_landed);
    return NULL;
}

static JsonNode *
redispatch(ClawtDaemon *self, JsonNode *request, gpointer data)
{
    (void)data;

    return handle_request_saving(self, request);
}

/*
 * The request, once anything it names that is not in memory has been
 * read on the task store's thread (VENTURE #242): an old task, its notes,
 * a page of history.  The handlers themselves only ever ask memory.
 */
static JsonNode *
handle_request_reading_ahead(ClawtDaemon *self, JsonNode *request)
{
    ClawtDaemonReadAhead *ra;

    ra = (self->running && self->read_ahead == NULL)
        ? clawt_daemon_read_ahead_plan(self,
                                       clawt_ipc_frame_get_kind(request),
                                       clawt_ipc_frame_get_payload(request))
        : NULL;

    if (ra == NULL)
        return handle_request_saving(self, request);

    return clawt_daemon_read_ahead_run(ra, request, redispatch, NULL, NULL);
}

static JsonNode *
handle_request(ClawtDaemon *self, JsonNode *request)
{
    JsonObject *payload;
    const gchar *kind;
    gsize i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), NULL);
    g_return_val_if_fail(request != NULL, NULL);

    kind = clawt_ipc_frame_get_kind(request);
    payload = clawt_ipc_frame_get_payload(request);

    if (!self->running)
        return clawt_ipc_error_new(request, CLAWT_ERROR_AGENT_STATE,
                                   "the daemon is not running");

    /*
     * A frame with no payload, or one that is not an object, is asked as
     * an empty one: every handler looks for its members, and the ones
     * that did it with json-glib directly handed it a NULL object.  Put
     * on the frame, so it lives as long as a request kept to be answered
     * later does.
     */
    if (payload == NULL) {
        JsonNode *empty = json_node_new(JSON_NODE_OBJECT);

        json_node_take_object(empty, json_object_new());
        clawt_ipc_frame_set_payload(request, empty);
        payload = clawt_ipc_frame_get_payload(request);
    }

    for (i = 0; i < G_N_ELEMENTS(family_handlers); i++) {
        gboolean handled = FALSE;
        JsonNode *reply = family_handlers[i](self, kind, request, payload,
                                             &handled);

        if (handled)
            return reply;
    }

    /*
     * An unknown kind names itself in the reply.  A client from a newer
     * build asking for something this daemon does not have should learn
     * that, not merely that "something went wrong".
     */
    {
        g_autofree gchar *message = g_strdup_printf(
            "this daemon does not understand '%s'",
            kind != NULL ? kind : "(none)");

        return clawt_ipc_error_new(request, CLAWT_ERROR_NOT_SUPPORTED,
                                   message);
    }
}

static void
bind_spec_free(gpointer data)
{
    BindSpec *spec = data;

    g_free(spec->host);
    g_free(spec);
}

gboolean
clawt_daemon_set_bind_addresses(ClawtDaemon        *self,
                                const gchar *const *addresses,
                                GError            **error)
{
    gsize i;

    g_return_val_if_fail(CLAWT_IS_DAEMON(self), FALSE);

    g_clear_pointer(&self->bind_specs, g_ptr_array_unref);
    self->bind_specs = g_ptr_array_new_with_free_func(bind_spec_free);

    /*
     * The call itself is the override, not the contents.  Passing NULL or
     * an empty list means "listen on no network address at all", which is
     * what --no-bind asks for; not calling this at all leaves the
     * configuration in charge.
     */
    self->bind_override = TRUE;

    for (i = 0; addresses != NULL && addresses[i] != NULL; i++) {
        BindSpec *spec = g_new0(BindSpec, 1);

        if (!clawt_ipc_parse_listen_address(addresses[i],
                                            CLAWT_DEFAULT_TCP_PORT,
                                            &spec->host, &spec->port,
                                            error)) {
            g_free(spec);

            /*
             * Rolled back rather than left half applied.  A daemon that
             * kept the addresses it managed to parse would listen on some
             * of what was asked for and report an error about the rest,
             * which is the worst of both.
             */
            g_clear_pointer(&self->bind_specs, g_ptr_array_unref);
            self->bind_override = FALSE;
            return FALSE;
        }

        g_ptr_array_add(self->bind_specs, spec);
    }

    return TRUE;
}

static void
clawt_daemon_dispose(GObject *object)
{
    ClawtDaemon *self = CLAWT_DAEMON(object);

    clawt_daemon_stop(self);
    release_components(self);

    /*
     * Releasing the components ends a running rehearsal and its copies,
     * which queues their purge on the store writer -- a job that reads
     * this daemon.  Stop flushed the writer before that, so the purge
     * ran after finalize on a loaded machine and crashed in g_object_ref()
     * (rehearsal /sec/9-checkout-no-hardlinks, two runs in three).  The
     * writer cannot wait for itself, and nothing on it drops a daemon.
     */
    if (!clawt_store_writer_is_current())
        clawt_store_writer_flush_removals();

    G_OBJECT_CLASS(clawt_daemon_parent_class)->dispose(object);
}

static void
clawt_daemon_finalize(GObject *object)
{
    ClawtDaemon *self = CLAWT_DAEMON(object);

    g_clear_pointer(&self->login_sync, clawt_login_sync_free);
    g_clear_pointer(&self->drafts, g_hash_table_unref);
    g_clear_pointer(&self->avatar_known, g_hash_table_unref);
    g_clear_pointer(&self->stop_requeued, g_hash_table_unref);
    g_clear_pointer(&self->degraded_said, g_hash_table_unref);
    g_clear_pointer(&self->gone_for_good, g_hash_table_unref);
    clawt_daemon_missing_stop(self);
    g_clear_pointer(&self->importing, g_hash_table_unref);
    g_clear_pointer(&self->renaming, g_hash_table_unref);
    g_clear_pointer(&self->renames_unfinished, g_ptr_array_unref);
    g_clear_pointer(&self->stopping, g_hash_table_unref);
    g_clear_pointer(&self->stop_runs, g_hash_table_unref);
    g_clear_pointer(&self->relaunches, g_hash_table_unref);
    g_clear_pointer(&self->start_jobs, g_ptr_array_unref);
    g_clear_pointer(&self->removing, g_hash_table_unref);
    g_clear_pointer(&self->machines_busy, g_hash_table_unref);
    g_clear_pointer(&self->starts_waiting, g_hash_table_unref);
    g_clear_pointer(&self->agent_socket_binds, g_hash_table_unref);
    g_clear_pointer(&self->reply_failures, g_hash_table_unref);
    g_clear_pointer(&self->checkout_busy, g_hash_table_unref);
    g_clear_pointer(&self->checkout_kept, g_hash_table_unref);
    g_clear_pointer(&self->computer_disk, g_hash_table_unref);
    /*
     * Stop freed these, but agents and links that end during dispose
     * still signal the daemon, and both tables are made on first use, so
     * each shutdown remade them and leaked them (and a held-wake source
     * with them).  Finalize is the last word.
     */
    g_clear_pointer(&self->activity_seen, g_hash_table_unref);
    g_clear_pointer(&self->held_wakes, g_hash_table_unref);
    g_clear_pointer(&self->held_accounts, g_hash_table_unref);
    g_clear_object(&self->notifier);
    g_clear_object(&self->secrets);
    g_clear_object(&self->routines);
    g_clear_object(&self->updates);
    g_clear_object(&self->hold);
    g_clear_object(&self->automation);
    g_clear_object(&self->skills);
    g_clear_pointer(&self->model_cache, g_hash_table_unref);
    clawt_daemon_matrix_shutdown(self);
    g_clear_pointer(&self->connector_flows, g_hash_table_unref);
    g_clear_pointer(&self->connector_sign_in_wanted, g_hash_table_unref);
    g_clear_pointer(&self->connector_renewals, g_hash_table_unref);
    g_clear_pointer(&self->connector_catalog, g_ptr_array_unref);
    g_clear_pointer(&self->bind_specs, g_ptr_array_unref);
    g_free(self->config_path);
    g_free(self->libreclaw_binary);
    g_free(self->state_dir);
    g_free(self->link_socket);
    g_free(self->fleet_id);
    /*
     * Idle by now: every session job holds a reference on the daemon
     * until its answer has run on the loop (daemon-fresh.c).
     */
    if (self->session_io != NULL)
        g_thread_pool_free(self->session_io, FALSE, TRUE);
    /* Anything rendered after stop (a late reload), drained the same way. */
    clawt_daemon_render_teardown(self);
    g_clear_pointer(&self->main_context, g_main_context_unref);

    G_OBJECT_CLASS(clawt_daemon_parent_class)->finalize(object);
}

static void
clawt_daemon_class_init(ClawtDaemonClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = clawt_daemon_dispose;
    object_class->finalize = clawt_daemon_finalize;

    signals[SIGNAL_STARTED] =
        g_signal_new("started", CLAWT_TYPE_DAEMON, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 0);

    signals[SIGNAL_STOPPED] =
        g_signal_new("stopped", CLAWT_TYPE_DAEMON, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 0);

    signals[SIGNAL_RELOADED] =
        g_signal_new("reloaded", CLAWT_TYPE_DAEMON, G_SIGNAL_RUN_LAST, 0,
                     NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
clawt_daemon_init(ClawtDaemon *self)
{
    /* 0 is a valid descriptor, so "no lock" has to be -1. */
    self->state_lock_fd = -1;

    self->drafts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                          g_object_unref);
    self->model_cache = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free,
                                               (GDestroyNotify)g_strfreev);
    self->connector_flows =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                              (GDestroyNotify)connector_flow_free);
    self->connector_renewals =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    self->connector_sign_in_wanted =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    self->running = FALSE;
}
