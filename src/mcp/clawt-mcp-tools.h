/*
 * clawt-mcp-tools.h - The tools agents use to work together
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Served to each agent over its own link as an MCP endpoint.  This is how a
 * chief-of-staff actually delegates: it calls clawtilla_delegate the way it
 * would call any other tool, and the daemon does the routing.
 *
 * Every call comes back through the daemon on purpose.  Recursion depth,
 * rate limits, budgets and tool permissions are then enforced in exactly
 * one place, rather than in each agent's own idea of what is reasonable.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"
#include "clawt-types.h"
#include "agent/clawt-agent-manager.h"
#include "chat/clawt-loop-guard.h"
#include "chat/clawt-room.h"
#include "core/clawt-event-bus.h"
#include "memory/clawt-transcript-index.h"
#include "task/clawt-handoff-store.h"
#include "task/clawt-incident.h"
#include "task/clawt-task-manager.h"
#include "browser/clawt-browser.h"

#include <ai-glib.h>

G_BEGIN_DECLS

#define CLAWT_TYPE_MCP_TOOLS (clawt_mcp_tools_get_type())

G_DECLARE_FINAL_TYPE(ClawtMcpTools, clawt_mcp_tools,
                     CLAWT, MCP_TOOLS, GObject)

/**
 * ClawtMcpDeliverFunc:
 * @from_agent: who is sending
 * @target: an agent id or a room id
 * @body: the message
 * @task_id: (nullable): the task it belongs to
 * @depth: how far this message is from the original request
 * @priority: the delivery band, %CLAWT_PRIORITY_NORMAL unless the agent
 *   named one
 * @user_data: data passed when the callback was installed
 * @error: (out) (optional): return location for a #GError
 *
 * Routes a message.  Installed by the daemon, which owns the mailboxes.
 *
 * @priority is on the hook rather than only in the tool that reads it
 * because this is the only route from an agent's tool call to a
 * mailbox.  Without it `clawtilla_message_agent` parsed the band an
 * agent asked for, refused a wrong one, and then dropped a right one on
 * the floor -- so the tool description's promise that urgent jumps the
 * queue was true of nothing.
 *
 * Returns: %TRUE if the message was accepted for delivery
 */
typedef gboolean (*ClawtMcpDeliverFunc)(const gchar   *from_agent,
                                        const gchar   *target,
                                        const gchar   *body,
                                        const gchar   *task_id,
                                        gint           depth,
                                        ClawtPriority  priority,
                                        gpointer       user_data,
                                        GError       **error);

ClawtMcpTools *clawt_mcp_tools_new(ClawtAgentManager *agents,
                                   ClawtTaskManager  *tasks,
                                   ClawtLoopGuard    *guard);

/**
 * clawt_mcp_tools_set_deliver_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): how to route a message
 * @user_data: data for @func
 * @destroy: (nullable): called when @func is replaced
 */
void clawt_mcp_tools_set_deliver_func(ClawtMcpTools       *self,
                                      ClawtMcpDeliverFunc  func,
                                      gpointer             user_data,
                                      GDestroyNotify       destroy);

/**
 * ClawtMcpDeliverTurnFunc:
 * @from_agent: who is sending
 * @target: an agent id or a room id
 * @body: the message
 * @task_id: (nullable): the task it belongs to
 * @depth: how far the message is from the original request
 * @priority: the delivery band
 * @turn_room: (nullable): the caller's conversation
 * @user_data: data passed when the callback was installed
 * @error: (out) (optional): return location for a #GError
 *
 * Delivers with the calling conversation available for reply correlation.
 * The older #ClawtMcpDeliverFunc remains supported for existing embedders.
 *
 * Returns: %TRUE if accepted for delivery
 */
typedef gboolean (*ClawtMcpDeliverTurnFunc)(const gchar *from_agent,
	const gchar *target, const gchar *body, const gchar *task_id,
	gint depth, ClawtPriority priority, const gchar *turn_room,
	gpointer user_data, GError **error);

/**
 * clawt_mcp_tools_set_deliver_turn_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): delivery with the calling conversation
 * @user_data: data for @func
 * @destroy: (nullable): called when the callback is replaced
 *
 * Replaces either delivery callback. Installing the older callback with
 * clawt_mcp_tools_set_deliver_func() likewise replaces this one.
 */
void clawt_mcp_tools_set_deliver_turn_func(ClawtMcpTools *self,
	ClawtMcpDeliverTurnFunc func, gpointer user_data, GDestroyNotify destroy);

/**
 * ClawtMcpDeliverFlags:
 * @CLAWT_MCP_DELIVER_NONE: an ordinary message
 * @CLAWT_MCP_DELIVER_ONE_WAY: the sender asked for no answer
 *   (`reply: none`)
 * @CLAWT_MCP_DELIVER_CONSULT: a consultation (`consult: true` on
 *   clawtilla_ask_agent): the turn it starts is offered no tool that
 *   acts.  A task's consultation is read off the task instead.
 * @CLAWT_MCP_DELIVER_HELD: not sent now but kept by the daemon and sent
 *   on (clawt_message_set_hand_over()); never set for a tool call
 * @CLAWT_MCP_DELIVER_GUESSED: the task id was not named by the caller but
 *   is its only open one with that agent, so the message may be about
 *   something else: an answer to what the agent asked is that first
 *
 * How a message an agent sends is to be answered.
 */
typedef enum {
	CLAWT_MCP_DELIVER_NONE    = 0,
	CLAWT_MCP_DELIVER_ONE_WAY = 1 << 0,
	CLAWT_MCP_DELIVER_CONSULT = 1 << 1,
	CLAWT_MCP_DELIVER_HELD    = 1 << 2,
	CLAWT_MCP_DELIVER_GUESSED = 1 << 3
} ClawtMcpDeliverFlags;

/**
 * ClawtMcpDeliverReplyFunc:
 * @from_agent: who is sending
 * @target: an agent id or a room id
 * @body: the message
 * @task_id: (nullable): the task it belongs to
 * @depth: how far the message is from the original request
 * @priority: the delivery band
 * @turn_room: (nullable): the caller's conversation
 * @flags: a mask of #ClawtMcpDeliverFlags: whether the sender asked for
 *   no answer, whether it asked a consultation
 * @user_data: data passed when the callback was installed
 * @error: (out) (optional): return location for a #GError
 *
 * #ClawtMcpDeliverTurnFunc plus how the message is to be answered.
 * The daemon installs this one.  An embedder that installs either older
 * callback still delivers every ordinary message, and a call with any
 * flag set is refused there rather than silently sent as an ordinary
 * one -- a `reply: none` that invites an answer, or a consultation
 * whose turn may act, is the opposite of what the caller asked for.
 *
 * @flags was a #gboolean named `one_way` before 0.22.0;
 * %CLAWT_MCP_DELIVER_ONE_WAY is 1, so a callback written against that
 * reads the same bit.
 *
 * Returns: %TRUE if accepted for delivery
 */
typedef gboolean (*ClawtMcpDeliverReplyFunc)(const gchar *from_agent,
	const gchar *target, const gchar *body, const gchar *task_id,
	gint depth, ClawtPriority priority, const gchar *turn_room,
	guint flags, gpointer user_data, GError **error);

/**
 * clawt_mcp_tools_set_deliver_reply_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): delivery with the calling
 *   conversation and the reply mode
 * @user_data: data for @func
 * @destroy: (nullable): called when the callback is replaced
 *
 * Replaces any delivery callback, as the other two setters do.
 */
void clawt_mcp_tools_set_deliver_reply_func(ClawtMcpTools *self,
	ClawtMcpDeliverReplyFunc func, gpointer user_data,
	GDestroyNotify destroy);

/**
 * ClawtMcpCreateRoomFunc:
 * @room_id: the id for the new room
 * @name: (nullable): its display name
 * @members: comma-separated agent ids
 * @user_data: as supplied
 * @error: return location for a #GError
 *
 * Creates a room on behalf of an agent that asked.
 *
 * A hook rather than a call into the room manager, for the reason the
 * tools take one for creating an agent: making a room is not only
 * making the object.  It is also writing the `rooms:` entry that lets
 * it survive a restart and publishing the event both clients redraw
 * on -- and #ClawtMcpTools holds no #ClawtConfig, so a tool that
 * reached the manager directly made a room that vanished on the next
 * restart with its transcript orphaned on disk.
 *
 * Returns: %TRUE if the room was created
 */
typedef gboolean (*ClawtMcpCreateRoomFunc)(const gchar  *room_id,
                                           const gchar  *name,
                                           const gchar  *members,
                                           gpointer      user_data,
                                           GError      **error);

/**
 * ClawtMcpReactFunc:
 * @agent_id: the agent reacting
 * @room_id: the room the message is in
 * @message_id: the message
 * @emoji: the reaction, as the agent gave it (an emoji or a :shortcode:)
 * @add: %FALSE to take it back
 * @user_data: what the hook was registered with
 * @error: (out) (optional): why it was refused
 *
 * Puts an agent's reaction on a message, or takes it back: the daemon's
 * clawt_daemon_react().  Since: 0.83.0
 *
 * Returns: %FALSE with @error when it was refused
 */
typedef gboolean (*ClawtMcpReactFunc)(const gchar  *agent_id,
                                      const gchar  *room_id,
                                      const gchar  *message_id,
                                      const gchar  *emoji,
                                      gboolean      add,
                                      gpointer      user_data,
                                      GError      **error);

/**
 * ClawtMcpCreateAgentFunc:
 * @agent_id: the id for the new agent
 * @purpose: (nullable): the persona, in prose, for the new agent's
 *   `SOUL.org`
 * @settings: (element-type utf8 utf8): configuration keys and values,
 *   keyed exactly as they appear in the schema
 * @start: whether to start it once it exists
 * @user_data: as supplied
 * @error: return location for a #GError
 *
 * Creates an agent on behalf of one that asked.
 *
 * A hook rather than a call into the daemon, for the same reason
 * delivering a message is: the tools belong to the library and the
 * daemon owns the fleet.  Whatever supplies this must put the request
 * through the same validation a person's would go through -- an agent
 * asking is not a reason to trust the answer more.
 *
 * @purpose is separate from @settings because it is not a configuration
 * key and never was.  Passing it through the same hash meant it was
 * written to the config file under a name nothing reads, and an operator
 * who wrote a whole persona got an agent that had never seen it.
 *
 * Returns: (transfer full) (nullable): what to tell the agent, or %NULL
 */
typedef gchar *(*ClawtMcpCreateAgentFunc)(const gchar  *agent_id,
                                          const gchar  *purpose,
                                          GHashTable   *settings,
                                          gboolean      start,
                                          gpointer      user_data,
                                          GError      **error);

/**
 * ClawtMcpAskDecisionFunc:
 * @agent_id: who is asking
 * @decision: (transfer none): the question, its options and its default
 * @user_data: as supplied
 * @error: return location for a #GError
 *
 * Files a decision on behalf of an agent.
 *
 * A hook for the same reason creating an agent is one: the tools belong
 * to the library and the daemon owns the inbox.  It is also what makes
 * the tool safe to offer to every agent -- filing a question is not a
 * fleet operation, so there is nothing here to gate, and an agent that
 * files trivia wastes an operator's attention rather than their
 * machine.
 *
 * Returns: (transfer full) (nullable): what to tell the agent
 */
typedef gchar *(*ClawtMcpAskDecisionFunc)(const gchar    *agent_id,
                                          ClawtDecision  *decision,
                                          gpointer        user_data,
                                          GError        **error);

/**
 * ClawtMcpAnswerDecisionFunc:
 * @agent_id: who is answering
 * @decision_id: which decision
 * @answer: the answer
 * @user_data: as supplied
 * @error: return location for a #GError
 *
 * Answers a decision that was routed to @agent_id because it delegated
 * the work that raised it (clawtilla_decision_answer).  Whatever
 * supplies this checks that the decision is open and is routed to the
 * answering agent, since being its delegator is the whole of the
 * permission.
 *
 * Returns: (transfer full) (nullable): what to tell the agent
 */
typedef gchar *(*ClawtMcpAnswerDecisionFunc)(const gchar  *agent_id,
                                             const gchar  *decision_id,
                                             const gchar  *answer,
                                             gpointer      user_data,
                                             GError      **error);

/**
 * clawt_mcp_tools_set_answer_decision_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Unset, clawtilla_decision_answer is not offered.
 */
void clawt_mcp_tools_set_answer_decision_func(ClawtMcpTools              *self,
                                              ClawtMcpAnswerDecisionFunc  func,
                                              gpointer                    user_data,
                                              GDestroyNotify              destroy);

/**
 * clawt_mcp_tools_set_ask_decision_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Unset, the tool is not offered.  A library embedded without a daemon
 * has no inbox to file into, and a tool that is listed and then fails
 * teaches an agent to keep trying.
 */
void clawt_mcp_tools_set_ask_decision_func(ClawtMcpTools           *self,
                                           ClawtMcpAskDecisionFunc  func,
                                           gpointer                 user_data,
                                           GDestroyNotify           destroy);

/**
 * ClawtMcpRequestRebuildFunc:
 * @agent_id: who is asking
 * @reason: why, in the agent's own words
 * @user_data: as supplied
 * @error: return location for a #GError
 *
 * Files an agent's request to have its computer rebuilt, as a decision
 * for its operator.  A hook because the tools belong to the library and
 * the daemon owns the inbox, the computer and the rebuild; it files and
 * returns, and never rebuilds anything itself.
 *
 * Returns: (transfer full) (nullable): what to tell the agent
 */
typedef gchar *(*ClawtMcpRequestRebuildFunc)(const gchar  *agent_id,
                                             const gchar  *reason,
                                             gpointer      user_data,
                                             GError      **error);

/**
 * clawt_mcp_tools_set_request_rebuild_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Unset, `clawtilla_request_rebuild` is not offered.
 */
void clawt_mcp_tools_set_request_rebuild_func(ClawtMcpTools              *self,
                                              ClawtMcpRequestRebuildFunc  func,
                                              gpointer                    user_data,
                                              GDestroyNotify              destroy);

/**
 * ClawtMcpSkillProposeFunc:
 * @agent_id: who is proposing
 * @name: the skill's name; for an update, the skill that exists
 * @description: when an agent should reach for it
 * @body: the markdown
 * @is_update: %TRUE to change an existing skill, %FALSE for a new one
 * @reason: (nullable): why, in the agent's words
 * @user_data: as supplied
 * @error: return location for a #GError
 *
 * Writes a skill proposal's draft and raises the decision for it.
 *
 * A hook because the library of skills, the proposal store and the
 * decision inbox all belong to the daemon.  Unset -- a library embedded
 * without a daemon -- the tool is not offered.
 *
 * Returns: (transfer full) (nullable): what to tell the agent, or %NULL
 *   with @error set
 */
typedef gchar *(*ClawtMcpSkillProposeFunc)(const gchar  *agent_id,
                                           const gchar  *name,
                                           const gchar  *description,
                                           const gchar  *body,
                                           gboolean      is_update,
                                           const gchar  *reason,
                                           gpointer      user_data,
                                           GError      **error);

/**
 * clawt_mcp_tools_set_skill_propose_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Unset, `clawtilla_skill_propose` is not offered.
 */
void clawt_mcp_tools_set_skill_propose_func(ClawtMcpTools            *self,
                                            ClawtMcpSkillProposeFunc  func,
                                            gpointer                  user_data,
                                            GDestroyNotify            destroy);

/**
 * ClawtMcpHandoffFunc:
 * @from_agent: who is giving the task up
 * @task_id: the task whose ownership is moving
 * @to_agent: who is taking it on
 * @reason: (nullable): why
 * @out_queued: (out) (optional): how many handoffs this agent now has queued
 * @user_data: as supplied
 * @error: return location for a #GError
 *
 * Queues an ownership transfer against the turn that asked for it.
 *
 * A hook for the same reason delivering a message is one: the tools
 * belong to the library and the daemon owns the queue, the store and the
 * turn boundary this runs on.  It **queues** and returns; it does not
 * wait for the recipient, because the recipient may be mid-turn and a
 * turn is minutes.
 *
 * Whatever supplies this enforces orchestration.handoff_max_per_turn,
 * since only it can see the queue.  Everything that can be judged from
 * the caller -- the task exists, the target exists, the team allows it,
 * the chain is not too deep -- is judged before this is reached, so a
 * refusal names the reason nearest the agent.
 *
 * Returns: %TRUE if it was queued
 */
typedef gboolean (*ClawtMcpHandoffFunc)(const gchar  *from_agent,
                                        const gchar  *task_id,
                                        const gchar  *to_agent,
                                        const gchar  *reason,
                                        guint        *out_queued,
                                        gpointer      user_data,
                                        GError      **error);

/**
 * clawt_mcp_tools_set_handoff_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Unset, `clawtilla_handoff` is not offered.  A library embedded
 * without a daemon has no turn boundary to run a handoff on and no
 * store to leave a receipt in, and a tool that is listed and then fails
 * teaches an agent to keep trying.
 */
void clawt_mcp_tools_set_handoff_func(ClawtMcpTools       *self,
                                      ClawtMcpHandoffFunc  func,
                                      gpointer             user_data,
                                      GDestroyNotify       destroy);

/**
 * ClawtMcpSearchFunc:
 * @agent_id: the agent asking
 * @user_data: what was registered with the hook
 * @error: why the agent has no search server, when it has none
 *
 * The libresearch server an agent's integration names, as a client.
 *
 * Returns: (transfer full) (nullable): the client, or %NULL when the
 *   agent has no `libresearch` integration
 */
typedef AiLibresearchSearch *(*ClawtMcpSearchFunc)(const gchar  *agent_id,
                                                   gpointer      user_data,
                                                   GError      **error);

/**
 * ClawtMcpSearchReply:
 * @client: (nullable): the client, or %NULL when there is none to use
 * @error: (nullable): why there is none
 * @reply_data: as handed to the hook
 *
 * How a request for the agent's search client is answered, exactly once.
 *
 * Since: 0.106.0
 */
typedef void (*ClawtMcpSearchReply)(AiLibresearchSearch *client,
                                    const GError        *error,
                                    gpointer             reply_data);

/**
 * ClawtMcpSearchHooks:
 * @available: whether the agent's integrations name a server: asked by
 *   the gate and by nothing else, so it must not wait for anything
 * @client: finds the agent's client and answers through the reply, at
 *   once or when the token its server wants has been read
 *
 * What the daemon supplies so agents can search.  In place of
 * clawt_mcp_tools_set_search_func(), whose one function had to answer on
 * the spot and so ran a `command:` token's program on the loop, for the
 * tool list as well as for a call.
 *
 * Since: 0.106.0
 */
typedef struct {
    gboolean (*available)(const gchar *agent_id, gpointer user_data);
    void     (*client)(const gchar         *agent_id,
                       ClawtMcpSearchReply  reply,
                       gpointer             reply_data,
                       gpointer             user_data);
} ClawtMcpSearchHooks;

/**
 * ClawtMcpRoutineFunc:
 * @verb: "add", "update" or "remove"
 * @id: the routine
 * @payload: (nullable): its fields, keyed as in `routines.*`, for add and
 *   update
 * @user_data: as supplied
 * @error: return location for a #GError
 *
 * Saves an agent's change to its own routines.
 *
 * A hook for the reason creating a room is one: the tools hold no
 * #ClawtConfig of their own to save, and a routine has to be written to
 * clawtilla.yaml and handed to the scheduler, or it vanishes on restart
 * and never fires before it.  Every rule about what an agent may change
 * -- only its own, never a locked one, how many, how often -- is applied
 * by the tools before this is called; this only persists.
 *
 * Returns: %TRUE if it was saved
 */
typedef gboolean (*ClawtMcpRoutineFunc)(const gchar  *verb,
                                        const gchar  *id,
                                        JsonObject   *payload,
                                        gpointer      user_data,
                                        GError      **error);

/**
 * clawt_mcp_tools_set_routine_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Unset, an agent is not offered clawtilla_routine_add, _update or
 * _remove: there would be nowhere to save what it wrote.
 */
void clawt_mcp_tools_set_routine_func(ClawtMcpTools       *self,
                                      ClawtMcpRoutineFunc  func,
                                      gpointer             user_data,
                                      GDestroyNotify       destroy);

/**
 * clawt_mcp_tools_set_routine_runner:
 * @self: a #ClawtMcpTools
 * @runner: (nullable) (transfer none): the daemon's routine runner
 *
 * Where clawtilla_routine_test and clawtilla_routine_history evaluate
 * and read. Not referenced: the runner outlives the tools, and is
 * cleared here before the runner is released. Unset, those two tools
 * are offered to nobody.
 */
void clawt_mcp_tools_set_routine_runner(ClawtMcpTools      *self,
                                        ClawtRoutineRunner *runner);

/**
 * clawt_mcp_tools_set_browsers:
 * @self: a #ClawtMcpTools
 * @browsers: (nullable): the daemon's browser sessions
 *
 * Unset, the `clawtilla_browser_*` tools are offered to nobody.  Set,
 * they are offered to an agent whose `browser.mode` is not `none`, and
 * `clawtilla_browser_eval` only where `browser.allow_scripts` is true.
 */
void clawt_mcp_tools_set_browsers(ClawtMcpTools       *self,
                                  ClawtBrowserManager *browsers);

/**
 * clawt_mcp_tools_forget_secret_refs:
 * @self: a #ClawtMcpTools
 * @agent_id: an agent
 *
 * Drops every unspent `clawtilla_secret_ref` reference given to the
 * agent.  A stopped agent's references have no turn left to be used in,
 * and one that outlived its agent is one more thing to leak.
 */
void clawt_mcp_tools_forget_secret_refs(ClawtMcpTools *self, const gchar *agent_id);

/**
 * ClawtMcpGrokReply:
 * @text: what the agent is told -- the job id on success, or why not
 * @is_error: whether it was refused
 * @reply_data: as handed to the dispatch hook
 *
 * How a Grok dispatch is answered, exactly once.
 */
typedef void (*ClawtMcpGrokReply)(const gchar *text,
                                  gboolean     is_error,
                                  gpointer     reply_data);

/**
 * ClawtMcpGrokHooks:
 * @bots: the bots an agent may reach, as a #JsonArray of
 *   `{name, description}` objects (transfer full), or %NULL for none
 * @dispatch: sends one job and answers through the reply exactly once;
 *   the turn's room, parent task and hop depth are worked out by the
 *   tools and handed over
 * @jobs: lists the agent's jobs, as text for the model, through the
 *   reply exactly once -- asynchronously, since the listing is read from
 *   the Grok store off the daemon's loop (changed in VENTURE #374; it
 *   used to return the text)
 *
 * What the daemon supplies so an agent can use Grok bots.  Unset, the
 * `clawtilla_grok_*` tools are offered to nobody.
 */
typedef struct {
    JsonArray *(*bots)(const gchar *agent_id, gpointer user_data);
    void       (*dispatch)(const gchar       *agent_id,
                           const gchar       *turn_room,
                           const gchar       *task_id,
                           gint               depth,
                           JsonObject        *arguments,
                           ClawtMcpGrokReply  reply,
                           gpointer           reply_data,
                           gpointer           user_data);
    void       (*jobs)(const gchar       *agent_id,
                       ClawtMcpGrokReply  reply,
                       gpointer           reply_data,
                       gpointer           user_data);
} ClawtMcpGrokHooks;

/**
 * clawt_mcp_tools_set_grok_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 */
void clawt_mcp_tools_set_grok_hooks(ClawtMcpTools           *self,
                                    const ClawtMcpGrokHooks *hooks,
                                    gpointer                 user_data,
                                    GDestroyNotify           destroy);

/**
 * ClawtMcpProvenanceHooks:
 * @record: one clawtilla tool call as it arrives, before the permission
 *   check, with the room it belongs to (nullable) and its arguments
 *   (nullable, transfer none): for the provenance ledger
 * @why: answers clawtilla_why exactly once through @reply, with text for
 *   the model; @room is the turn's (nullable)
 *
 * What the daemon supplies for provenance (VENTURE #149).  Unset,
 * nothing is recorded and clawtilla_why says provenance is not kept.
 *
 * Since: 0.82.0
 */
typedef struct {
    void (*record)(const gchar *agent_id,
                   const gchar *room,
                   const gchar *tool,
                   JsonObject  *arguments,
                   gpointer     user_data);
    void (*why)(const gchar       *agent_id,
                const gchar       *room,
                JsonObject        *arguments,
                ClawtMcpGrokReply  reply,
                gpointer           reply_data,
                gpointer           user_data);
} ClawtMcpProvenanceHooks;

/**
 * clawt_mcp_tools_set_provenance_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 *
 * Since: 0.82.0
 */
void clawt_mcp_tools_set_provenance_hooks(ClawtMcpTools                 *self,
                                          const ClawtMcpProvenanceHooks *hooks,
                                          gpointer                       user_data,
                                          GDestroyNotify                 destroy);

/**
 * ClawtMcpMediaReply:
 * @text: what the agent is told
 * @image: (nullable): a small picture to show it inline, or %NULL
 * @is_error: whether it was refused or failed
 * @reply_data: as handed to the call hook
 *
 * How a media tool is answered, exactly once.
 */
typedef void (*ClawtMcpMediaReply)(const gchar *text,
                                   GBytes      *image,
                                   gboolean     is_error,
                                   gpointer     reply_data);

/**
 * ClawtMcpMediaHooks:
 * @available: whether the agent has the service (`meshy`, `pixellab`)
 *   bound: asked by the gate and by nothing else, so a tool offered is a
 *   tool that works
 * @call: runs one `clawtilla_meshy_*` or `clawtilla_pixellab_*` call and
 *   answers through the reply exactly once
 *
 * What the daemon supplies so agents can use the paid media services
 * (since 0.75.0).  Unset, those tools are offered to nobody.
 */
typedef struct {
    gboolean (*available)(const gchar *agent_id, const gchar *service,
                          gpointer user_data);
    void     (*call)(const gchar        *agent_id,
                     const gchar        *tool,
                     JsonObject         *arguments,
                     ClawtMcpMediaReply  reply,
                     gpointer            reply_data,
                     gpointer            user_data);
} ClawtMcpMediaHooks;

/**
 * clawt_mcp_tools_set_media_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 */
void clawt_mcp_tools_set_media_hooks(ClawtMcpTools            *self,
                                     const ClawtMcpMediaHooks *hooks,
                                     gpointer                  user_data,
                                     GDestroyNotify            destroy);

/**
 * ClawtMcpInboxHooks:
 * @available: whether the agent has at least one inbox (an `agentmail`
 *   or `stalwart` integration): asked by the gate and by nothing else,
 *   so a tool offered is a tool that works
 * @call: runs one `clawtilla_inbox_*` call and answers through the reply
 *   exactly once (the image is always %NULL)
 *
 * What the daemon supplies so agents can read and send their own email
 * (since 0.79.0).  Unset, those tools are offered to nobody.
 */
typedef struct {
    gboolean (*available)(const gchar *agent_id, gpointer user_data);
    void     (*call)(const gchar        *agent_id,
                     const gchar        *tool,
                     JsonObject         *arguments,
                     ClawtMcpMediaReply  reply,
                     gpointer            reply_data,
                     gpointer            user_data);
} ClawtMcpInboxHooks;

/**
 * clawt_mcp_tools_set_inbox_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 */
void clawt_mcp_tools_set_inbox_hooks(ClawtMcpTools            *self,
                                     const ClawtMcpInboxHooks *hooks,
                                     gpointer                  user_data,
                                     GDestroyNotify            destroy);

/**
 * ClawtMcpMatrixHooks:
 * @available: whether the agent may use the `clawtilla_matrix_*` tools:
 *   its Matrix integration is on the matrix-glib backend with
 *   `tools_enabled` on, and its link listed "matrix_tools".  Asked by
 *   the gate; the call asks again, so a toggle turned off refuses at once
 * @call: runs one `clawtilla_matrix_*` call and answers through the
 *   reply exactly once (the image is always %NULL), possibly much later:
 *   the agent's libreclaw does the work
 *
 * What the daemon supplies so an agent can act in Matrix on its own
 * account (VENTURE #735, since 0.95.0).  Unset, those tools are offered
 * to nobody.
 */
typedef struct {
    gboolean (*available)(const gchar *agent_id, gpointer user_data);
    void     (*call)(const gchar        *agent_id,
                     const gchar        *tool,
                     JsonObject         *arguments,
                     ClawtMcpMediaReply  reply,
                     gpointer            reply_data,
                     gpointer            user_data);
} ClawtMcpMatrixHooks;

/**
 * clawt_mcp_tools_set_matrix_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 *
 * Since: 0.95.0
 */
void clawt_mcp_tools_set_matrix_hooks(ClawtMcpTools             *self,
                                      const ClawtMcpMatrixHooks *hooks,
                                      gpointer                   user_data,
                                      GDestroyNotify             destroy);

/**
 * ClawtMcpCallHooks:
 * @available: whether the agent may be called at all, which its settings
 *   say and no call does: a tool list that changed with every call would
 *   be read anew by every session
 * @look: asks for what the caller is showing at this moment, `camera`,
 *   `screen` or %NULL for either, and answers through the reply exactly
 *   once, with the picture; refused unless @room is a call of the agent's
 *   that a turn is running in
 * @show: puts the agent's screen on the call that @room is, or takes it
 *   off, and answers what to tell the agent (transfer full), with
 *   @is_error set on a refusal.  Since 0.109.0
 * @may_ring: whether the agent may call the operator, by its settings.
 *   Since 0.110.0
 * @ring: rings the operator with a @reason, the first words to @say and
 *   what to know on the call, and answers through the reply exactly once:
 *   what became of it, or why it was refused.  Since 0.110.0
 *
 * What the daemon supplies so an agent can look, and be looked at, while
 * it is on a call, and make one.  Unset, the `clawtilla_call_*` tools are offered to
 * nobody.
 *
 * Since: 0.108.0
 */
typedef struct {
    gboolean (*available)(const gchar *agent_id, gpointer user_data);
    void     (*look)(const gchar        *agent_id,
                     const gchar        *room,
                     const gchar        *source,
                     ClawtMcpMediaReply  reply,
                     gpointer            reply_data,
                     gpointer            user_data);
    gchar *  (*show)(const gchar        *agent_id,
                     const gchar        *room,
                     gboolean            on,
                     gboolean           *is_error,
                     gpointer            user_data);
    gboolean (*may_ring)(const gchar *agent_id, gpointer user_data);
    void     (*ring)(const gchar        *agent_id,
                     const gchar        *reason,
                     const gchar        *say,
                     const gchar        *notes,
                     ClawtMcpMediaReply  reply,
                     gpointer            reply_data,
                     gpointer            user_data);
} ClawtMcpCallHooks;

/**
 * clawt_mcp_tools_set_call_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 *
 * Since: 0.108.0
 */
void clawt_mcp_tools_set_call_hooks(ClawtMcpTools           *self,
                                    const ClawtMcpCallHooks *hooks,
                                    gpointer                 user_data);

/**
 * ClawtMcpEphemeralHooks:
 * @spawn: makes a helper for the agent and answers what to tell it, with
 *   @is_error set on a refusal (transfer full)
 * @list: the agent's helpers, as text for the model (transfer full)
 * @reap: ends one of the agent's helpers, answering as @spawn does
 * @has_children: whether the agent has any helpers
 *
 * What the daemon supplies for ephemeral agents (since 0.55.0).  Unset,
 * the `clawtilla_ephemeral_*` tools are offered to nobody.
 */
typedef struct {
    gchar   *(*spawn)(const gchar *agent_id, JsonObject *arguments,
                      gboolean *is_error, gpointer user_data);
    gchar   *(*list)(const gchar *agent_id, gpointer user_data);
    gchar   *(*reap)(const gchar *agent_id, JsonObject *arguments,
                     gboolean *is_error, gpointer user_data);
    gboolean (*has_children)(const gchar *agent_id, gpointer user_data);
} ClawtMcpEphemeralHooks;

/**
 * ClawtMcpOfficeHooks:
 * @call: answers one `clawtilla_office_*` tool for the agent, with
 *   @is_error set on a refusal (transfer full)
 *
 * What the daemon supplies for the office tools (since 0.58.0): one
 * dispatcher, because every one of them is a question about the
 * daemon's own state (its world packs, its config, its fleet).  Unset,
 * the tools are offered to nobody; set, to agents with `tools.office`.
 */
typedef struct {
    gchar *(*call)(const gchar *agent_id, const gchar *tool,
                   JsonObject *arguments, gboolean *is_error,
                   gpointer user_data);
} ClawtMcpOfficeHooks;

/**
 * clawt_mcp_tools_set_office_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 */
void clawt_mcp_tools_set_office_hooks(ClawtMcpTools             *self,
                                      const ClawtMcpOfficeHooks *hooks,
                                      gpointer                   user_data,
                                      GDestroyNotify             destroy);

/**
 * ClawtMcpOfficeAsyncFunc:
 * @agent_id: the calling agent
 * @tool: the office tool, today `clawtilla_office_asset_import`
 * @arguments: (nullable): the call's arguments
 * @reply: answers the call, exactly once, on the tools' main context
 * @reply_data: passed to @reply
 * @user_data: as handed to clawt_mcp_tools_set_office_hooks()
 *
 * An office tool whose work is file work, answered later rather than on
 * the calling context (VENTURE #906).
 */
typedef void (*ClawtMcpOfficeAsyncFunc)(const gchar        *agent_id,
                                        const gchar        *tool,
                                        JsonObject         *arguments,
                                        ClawtMcpMediaReply  reply,
                                        gpointer            reply_data,
                                        gpointer            user_data);

/**
 * clawt_mcp_tools_set_office_async:
 * @self: a #ClawtMcpTools
 * @call_async: (nullable) (scope forever): runs
 *   `clawtilla_office_asset_import` off the calling context; %NULL leaves
 *   it to the synchronous #ClawtMcpOfficeHooks.call
 *
 * The asset import reads up to a pack's largest asset from the agent's
 * workspace, stages a durable copy and imports it: on the daemon's loop
 * that held every other client and agent for the length of the copy
 * (VENTURE #906).  With this set the call defers
 * (clawt_mcp_tools_call_defers()) and is answered from @call_async,
 * which receives the office hooks' user data.
 *
 * Since: 0.96.2
 */
void clawt_mcp_tools_set_office_async(ClawtMcpTools           *self,
                                      ClawtMcpOfficeAsyncFunc  call_async);

/**
 * clawt_mcp_tools_set_ephemeral_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 */
void clawt_mcp_tools_set_ephemeral_hooks(ClawtMcpTools                *self,
                                         const ClawtMcpEphemeralHooks *hooks,
                                         gpointer                      user_data,
                                         GDestroyNotify                destroy);

/**
 * ClawtMcpFederationHooks:
 * @send: writes @body to the linked fleet's agent @ref (`AGENT@ALIAS`) as
 *   @agent_id, answering what to tell the agent, with @is_error set on a
 *   refusal (transfer full)
 * @list: the other fleets' agents @agent_id can see, as text, or %NULL
 *   for none (transfer full)
 * @peers: the linked fleets, as text (transfer full)
 * @delegate: hands @work to @ref as a task there, answering what to tell
 *   the agent (transfer full), with @is_error set on a refusal (0.69.0)
 * @cap: the most a linked fleet's grant lets an agent do when the turn
 *   works for that fleet; %CLAWT_POLICY_ALLOW when it does not (0.69.0)
 * @admin: runs one of the `clawtilla_federation_*` admin tools (invite,
 *   set_tier, tag, revoke) as @agent_id, answering what to tell it
 *   (transfer full) (0.72.0)
 * @member: another fleet's agent @ref as a team member here, the
 *   object `team.list` carries under `remote_members` (ref, fleet,
 *   state, stale, stale_reason ...) (transfer full) (VENTURE #232)
 *
 * What the daemon supplies for federation (since 0.68.0).  Unset, no
 * agent is offered another fleet; set, only an agent with
 * `tools.federation` is.
 */
typedef struct {
    gchar *(*send)(const gchar *agent_id, const gchar *ref, const gchar *body,
                   gboolean *is_error, gpointer user_data);
    gchar *(*list)(const gchar *agent_id, gpointer user_data);
    gchar *(*peers)(const gchar *agent_id, gpointer user_data);
    gchar *(*delegate)(const gchar *agent_id, const gchar *ref, const gchar *work,
                       const gchar *title, const gchar *reason, const gchar *turn_room,
                       gboolean *is_error, gpointer user_data);
    ClawtPolicyMode (*cap)(const gchar *agent_id, const gchar *room_id, const gchar *tool,
                           ClawtActionClass action, gpointer user_data);
    gchar *(*admin)(const gchar *agent_id, const gchar *tool, JsonObject *arguments,
                    gboolean *is_error, gpointer user_data);
    JsonObject *(*member)(const gchar *ref, gpointer user_data);
} ClawtMcpFederationHooks;

/**
 * clawt_mcp_tools_set_federation_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 */
void clawt_mcp_tools_set_federation_hooks(ClawtMcpTools                 *self,
                                          const ClawtMcpFederationHooks *hooks,
                                          gpointer                       user_data,
                                          GDestroyNotify                 destroy);

/**
 * clawt_mcp_tools_grok_bot_tools:
 *
 * The tools a Grok bot is offered on `/mcp/grok`, as a `tools/list`
 * result -- declared in the same table as every agent tool and offered
 * to no agent.
 *
 * Returns: (transfer full): `{"tools": [...]}`
 */
JsonNode *clawt_mcp_tools_grok_bot_tools(void);

/**
 * clawt_mcp_tools_set_search_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Unset, or answering %NULL for an agent, the `clawtilla_web_*` tools are
 * not offered to it: a search tool that can only be refused is one an
 * agent will keep calling.
 */
void clawt_mcp_tools_set_search_func(ClawtMcpTools      *self,
                                     ClawtMcpSearchFunc  func,
                                     gpointer            user_data,
                                     GDestroyNotify      destroy);


/**
 * clawt_mcp_tools_set_search_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 *
 * Asked before clawt_mcp_tools_set_search_func()'s function when set.
 *
 * Since: 0.106.0
 */
void clawt_mcp_tools_set_search_hooks(ClawtMcpTools             *self,
                                      const ClawtMcpSearchHooks *hooks,
                                      gpointer                   user_data);

/**
 * ClawtPolicyReplyFunc:
 * @allowed: whether the call may run
 * @refusal: (nullable): why not, in words for the agent
 * @data: the data given with the request
 *
 * How a policy request is answered, once.
 */
typedef void (*ClawtPolicyReplyFunc)(gboolean     allowed,
                                     const gchar *refusal,
                                     gpointer     data);

/**
 * ClawtMcpPolicyFunc:
 * @agent_id: who is calling
 * @tool: the tool
 * @action: what kind of thing it does
 * @mode: %CLAWT_POLICY_REVIEW, %CLAWT_POLICY_ASK or %CLAWT_POLICY_HAND_BACK
 * @rule: the rule that decided
 * @summary: the call, for the person who is asked
 * @reply: (scope async): answered once, possibly much later
 * @reply_data: data for @reply
 * @user_data: what was registered with the hook
 *
 * Resolves a call an action rule does not simply allow or deny: by a
 * person's answer, a decision model's, or by handing it back.
 */
typedef void (*ClawtMcpPolicyFunc)(const gchar          *agent_id,
                                   const gchar          *tool,
                                   ClawtActionClass      action,
                                   ClawtPolicyMode       mode,
                                   const gchar          *rule,
                                   const gchar          *summary,
                                   ClawtPolicyReplyFunc  reply,
                                   gpointer              reply_data,
                                   gpointer              user_data);

/**
 * clawt_mcp_tools_set_policy_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Unset, a rule that would need a person or a model is a refusal: a
 * library with no inbox to ask in must not quietly allow what a fleet
 * said to ask about.
 */
void clawt_mcp_tools_set_policy_func(ClawtMcpTools      *self,
                                     ClawtMcpPolicyFunc  func,
                                     gpointer            user_data,
                                     GDestroyNotify      destroy);

/**
 * clawt_mcp_tools_get_policy_plain:
 * @self: a #ClawtMcpTools
 *
 * The @summary a #ClawtMcpPolicyFunc has just been handed, with nothing
 * masked, for as long as that call of it lasts.  It holds a credential:
 * see clawt_policy_describe_call_full().
 *
 * Returns: (transfer none) (nullable): the text, or %NULL when nothing in
 *   the summary is masked, and outside the hook
 */
const gchar *clawt_mcp_tools_get_policy_plain(ClawtMcpTools *self);

/**
 * clawt_mcp_tools_outward_label:
 * @tool: a tool name, clawtilla's or a plugin's
 * @computer: the calling agent's computer type
 *
 * Whether a successful call to @tool reaches outside the fleet, which is
 * what decides whether a restart may rerun the turn that made it.
 *
 * Outward: `clawtilla_message_user` (a person, and the notifier),
 * `clawtilla_computer_exec` on anything but a container or a VM, and
 * every tool whose class is external, desktop input or exec -- a third
 * party's tool, a click or keystroke, a script in a page.  Inward:
 * messages to peers, tasks, rooms, routines, memories and every read.
 *
 * Returns: (transfer full) (nullable): a short label for the turn's
 *   record, or %NULL for an inward call
 */
gchar *clawt_mcp_tools_outward_label(const gchar       *tool,
                                     ClawtComputerType  computer);

/**
 * clawt_mcp_tools_relay_outward_label:
 * @tool: the tool as the agent's CLI named it
 * @action: the class the relay or the native table gave it
 *
 * As clawt_mcp_tools_outward_label(), for a call a relay or the policy
 * hook let through: a connector's tool is outward unless its name opens
 * with a reading verb (`get_`, `list_`, `search_` ...), desktop input is
 * outward, and the CLI's own tools are not judged at all.
 *
 * Returns: (transfer full) (nullable): a label, or %NULL
 */
gchar *clawt_mcp_tools_relay_outward_label(const gchar      *tool,
                                           ClawtActionClass  action);

/**
 * clawt_mcp_tools_rehearsal_disposition:
 * @tool: a tool name, clawtilla's or a plugin's
 * @computer: the calling copy's computer type
 * @out_label: (out) (optional) (transfer full) (nullable): for a stub,
 *   what the call would have done
 *
 * What a rehearsal (VENTURE #148) does with a call to @tool, before the
 * agent's action rules have their say.
 *
 * %CLAWT_REHEARSAL_STUB exactly when clawt_mcp_tools_outward_label()
 * says the call is outward: one predicate, read by the outward mark and
 * by the stub, so the two cannot drift.  Otherwise the tools that name
 * another agent are %CLAWT_REHEARSAL_ROUTE, an allowlist of reads and
 * of writes to the copy's own state is %CLAWT_REHEARSAL_RUN, and every
 * other registered tool -- one added later included -- is
 * %CLAWT_REHEARSAL_CONTAINED.  A name with no definition (a plugin's
 * tool) is outward to the classifier, and so a stub.
 *
 * Returns: the disposition
 *
 * Since: 0.82.0
 */
ClawtRehearsalDisposition clawt_mcp_tools_rehearsal_disposition(
    const gchar       *tool,
    ClawtComputerType  computer,
    gchar            **out_label);

/**
 * clawt_mcp_tools_tool_count:
 *
 * Returns: how many tools clawtilla defines
 *
 * Since: 0.82.0
 */
guint clawt_mcp_tools_tool_count(void);

/**
 * clawt_mcp_tools_tool_nth:
 * @n: an index below clawt_mcp_tools_tool_count()
 *
 * For a test that walks every registered tool.
 *
 * Returns: (transfer none) (nullable): the @n-th tool's name
 *
 * Since: 0.82.0
 */
const gchar *clawt_mcp_tools_tool_nth(guint n);

/**
 * ClawtMcpRehearsalReady:
 * @data: what was handed to #ClawtMcpRehearsalHooks.make_copies
 *
 * The copies a call needs are made, or refused.
 *
 * Since: 0.87.0
 */
typedef void (*ClawtMcpRehearsalReady)(gpointer data);

/**
 * ClawtMcpRehearseDone:
 * @text: the text for the model
 * @is_error: whether the rehearsal was refused
 * @data: what was handed to #ClawtMcpRehearsalHooks.rehearse_async
 *
 * clawtilla_rehearse's answer, once the first copy is made.
 *
 * Since: 0.87.0
 */
typedef void (*ClawtMcpRehearseDone)(const gchar *text,
                                     gboolean     is_error,
                                     gpointer     data);

/**
 * ClawtMcpRehearsalHooks:
 * @of_agent: the rehearsal @agent_id is a copy for, or %NULL for a live
 *   agent; the string is the daemon's
 * @record: one call a copy made, with what the rehearsal did with it, a
 *   label (nullable) and its arguments (nullable, transfer none)
 * @resolve: the copy that stands for @target in @agent_id's rehearsal,
 *   made the first time it is named; %NULL with @why set when the
 *   rehearsal may not reach @target
 * @rehearse: starts a rehearsal for clawtilla_rehearse; returns the text
 *   for the model, setting @is_error on a refusal
 * @wants_copy: (nullable): whether naming @target from @agent_id would
 *   clone a copy -- a live agent not yet copied in that rehearsal and
 *   allowed to be.  Such a call takes the deferred route (Since: 0.87.0)
 * @make_copies: (nullable): clones the copies @targets need on a thread
 *   and calls @done on the daemon's context once each is made or
 *   refused; @resolve then answers from what became of them, without
 *   cloning (Since: 0.87.0)
 * @rehearse_async: (nullable): @rehearse with the first copy cloned on
 *   a thread; @done gets the same text and error flag @rehearse returns.
 *   Set, clawtilla_rehearse takes the deferred route (Since: 0.87.0)
 *
 * What the daemon supplies for rehearsals (VENTURE #148).  Unset, no
 * agent is anybody's copy and clawtilla_rehearse says rehearsals are not
 * run.  A copy is a clone of the live workspace, its memories and its
 * login -- seconds of disk -- so a route that can wait makes it with
 * @make_copies and @rehearse_async rather than on the calling context
 * (VENTURE #416).
 *
 * Since: 0.82.0
 */
typedef struct {
    const gchar *(*of_agent)(const gchar *agent_id,
                             gpointer     user_data);
    void (*record)(const gchar               *agent_id,
                   const gchar               *room,
                   const gchar               *tool,
                   ClawtRehearsalDisposition  disposition,
                   const gchar               *label,
                   JsonObject                *arguments,
                   gpointer                   user_data);
    gchar *(*resolve)(const gchar  *agent_id,
                      const gchar  *target,
                      gchar       **why,
                      gpointer      user_data);
    gchar *(*rehearse)(const gchar *agent_id,
                       const gchar *room,
                       JsonObject  *arguments,
                       gboolean    *is_error,
                       gpointer     user_data);
    gboolean (*wants_copy)(const gchar *agent_id,
                           const gchar *target,
                           gpointer     user_data);
    void (*make_copies)(const gchar            *agent_id,
                        const gchar * const    *targets,
                        ClawtMcpRehearsalReady  done,
                        gpointer                done_data,
                        gpointer                user_data);
    void (*rehearse_async)(const gchar            *agent_id,
                           const gchar            *room,
                           JsonObject             *arguments,
                           ClawtMcpRehearseDone    done,
                           gpointer                done_data,
                           gpointer                user_data);
} ClawtMcpRehearsalHooks;

/**
 * clawt_mcp_tools_set_rehearsal_hooks:
 * @self: a #ClawtMcpTools
 * @hooks: (nullable): the hooks, copied
 * @user_data: passed to each hook
 * @destroy: frees @user_data
 *
 * Since: 0.82.0
 */
void clawt_mcp_tools_set_rehearsal_hooks(ClawtMcpTools                *self,
                                         const ClawtMcpRehearsalHooks *hooks,
                                         gpointer                      user_data,
                                         GDestroyNotify                destroy);

/**
 * clawt_mcp_tools_rehearsal_of:
 * @self: a #ClawtMcpTools
 * @agent_id: (nullable): an agent
 *
 * Returns: (transfer none) (nullable): the rehearsal @agent_id is a copy
 *   for, or %NULL for a live agent
 *
 * Since: 0.82.0
 */
const gchar *clawt_mcp_tools_rehearsal_of(ClawtMcpTools *self,
                                          const gchar   *agent_id);

/**
 * clawt_mcp_tools_action_class:
 * @tool: a clawtilla tool name
 * @out_action: (out): its class
 *
 * Returns: %TRUE when @tool is one of clawtilla's tools
 */
gboolean clawt_mcp_tools_action_class(const gchar      *tool,
                                      ClawtActionClass *out_action);

/**
 * clawt_mcp_tools_set_room_read_only:
 * @self: a #ClawtMcpTools
 * @room_id: a room
 * @read_only: whether turns in it may only read
 *
 * Marks the room a read-only routine runs in. Every turn there is offered
 * only tools whose class is `read`, and any other call is refused, whatever
 * the agent's action rules say.
 */
void clawt_mcp_tools_set_room_read_only(ClawtMcpTools *self,
                                        const gchar   *room_id,
                                        gboolean       read_only);

/**
 * clawt_mcp_tools_note_routine_room:
 * @self: a #ClawtMcpTools
 * @room_id: a routine's room, `routine:<id>`
 * @read_only: whether the routine is read-only now
 *
 * Records what the configuration says of a routine's room, so a turn
 * delivered there before the routine next fires -- one redelivered
 * after a daemon restart -- is held to it (VENTURE #115).  Only ever
 * stricter: %TRUE always marks the room read-only, %FALSE is recorded
 * only for a room with no decision yet, so a turn already running
 * read-only stays so.  The daemon calls this for every configured
 * routine at start and on reload; clawt_mcp_tools_set_room_read_only()
 * is what a routine firing calls.
 */
void clawt_mcp_tools_note_routine_room(ClawtMcpTools *self,
                                       const gchar   *room_id,
                                       gboolean       read_only);

/**
 * CLAWT_CONSULT_RULE:
 *
 * The rule a consultation's refusals name, from one place: the tools'
 * own refusal and the CLI's permission hook say the same sentence.
 */
#define CLAWT_CONSULT_RULE "this turn is a consultation; answer from what you know " \
                           "or can read, and act on nothing"

/**
 * clawt_mcp_tools_turn_is_consult:
 * @self: a #ClawtMcpTools
 * @agent_id: the agent
 * @room_id: (nullable): the turn's room, or %NULL for any running turn
 *
 * Whether the agent's turn in @room_id is a consultation
 * (clawt_agent_get_turn_consult_in()).  Such a turn is offered only the
 * tools clawt_mcp_tools_consult_withholds() lets through, and any other
 * call -- one of clawtilla's, a connector's or the CLI's own -- is
 * refused.
 *
 * Returns: %TRUE for a consultation
 */
gboolean clawt_mcp_tools_turn_is_consult(ClawtMcpTools *self,
                                         const gchar   *agent_id,
                                         const gchar   *room_id);

/**
 * clawt_mcp_tools_consult_withholds:
 * @tool: a tool name
 * @action: its class, for a tool that is not clawtilla's
 *
 * Whether a consultation withholds @tool: everything that is not
 * `read` -- delegation, messaging, connector writes, commands, files --
 * except clawtilla_task_complete, which is how a consulted assignee
 * reports the answer it was asked for.  One rule, read by the tool
 * list, the call and the CLI's own permission hook alike.
 *
 * Returns: %TRUE when a consultation may not use @tool
 */
gboolean clawt_mcp_tools_consult_withholds(const gchar      *tool,
                                           ClawtActionClass  action);

/**
 * clawt_mcp_tools_room_is_read_only:
 * @self: a #ClawtMcpTools
 * @room_id: (nullable): a room
 *
 * A room marked read-only is; one marked writable is not.  A routine's
 * room (`routine:<id>`) with no decision at all is read-only: the
 * daemon decides every configured routine's room at start, so such a
 * room is a routine that is no longer configured, and a turn whose
 * read-only status cannot be known is held to reads (VENTURE #115).
 *
 * Returns: %TRUE for a room that is read-only
 */
gboolean clawt_mcp_tools_room_is_read_only(ClawtMcpTools *self,
                                           const gchar   *room_id);

/**
 * clawt_mcp_tools_turn_is_read_only:
 * @self: a #ClawtMcpTools
 * @agent_id: (nullable): the agent making the call
 * @room_id: (nullable): the room the call says it belongs to
 *
 * Whether a call from @agent_id that names @room_id is held to a
 * read-only run.  %TRUE for a read-only room.  Otherwise, when @room_id
 * is %NULL or has no turn of @agent_id's running in it, %TRUE if any
 * turn @agent_id has running is in a read-only room: a call that cannot
 * be pinned to one turn is judged by the strictest (VENTURE #75).  A
 * room with a writable turn running in it is that turn's, and %FALSE.
 *
 * Returns: %TRUE when only reads may be made
 */
gboolean clawt_mcp_tools_turn_is_read_only(ClawtMcpTools *self,
                                           const gchar   *agent_id,
                                           const gchar   *room_id);

/**
 * clawt_mcp_tools_list_in_room:
 * @self: a #ClawtMcpTools
 * @agent_id: the agent
 * @room_id: (nullable): the room the listing is for
 *
 * clawt_mcp_tools_list() for one of the agent's conversations: in a
 * read-only room only the read tools are listed.
 *
 * Returns: (transfer full): the listing
 */
JsonNode *clawt_mcp_tools_list_in_room(ClawtMcpTools *self,
                                       const gchar   *agent_id,
                                       const gchar   *room_id);

/**
 * clawt_mcp_tools_set_handoff_store:
 * @self: a #ClawtMcpTools
 * @store: (nullable): where handoff receipts are kept
 *
 * So `clawtilla_task_status` can answer about a task the in-memory
 * #ClawtTaskManager has forgotten.
 *
 * Separate from the hook, because reading a receipt and queueing a
 * handoff are different permissions: an agent that may not hand work
 * over may still ask what became of work handed to *it*.
 */
void clawt_mcp_tools_set_handoff_store(ClawtMcpTools     *self,
                                       ClawtHandoffStore *store);

/**
 * clawt_mcp_tools_describe_for_agent:
 * @self: a #ClawtMcpTools
 * @agent_id: whose tools to describe
 *
 * The tools this agent is being offered *right now*, as org text for
 * its `TOOLS.org`.
 *
 * From the same gate that answers `tools/list`, so the file and the
 * live list cannot disagree -- which they did, for as long as the file
 * carried a table written when the workspace was scaffolded.
 *
 * Returns: (transfer full): org text
 */
gchar *clawt_mcp_tools_describe_for_agent(ClawtMcpTools *self,
                                          const gchar   *agent_id);

/**
 * clawt_mcp_tools_set_create_agent_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Without this the fleet tools are not offered at all, whatever an
 * agent's permissions say: a tool that is listed and then fails teaches
 * an agent to keep trying.
 */
void clawt_mcp_tools_set_create_agent_func(ClawtMcpTools           *self,
                                           ClawtMcpCreateAgentFunc  func,
                                           gpointer                 user_data,
                                           GDestroyNotify           destroy);

/**
 * clawt_mcp_tools_set_create_room_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Without this clawtilla_create_room refuses rather than making a room
 * that only exists until the daemon restarts.
 */
void clawt_mcp_tools_set_create_room_func(ClawtMcpTools          *self,
                                          ClawtMcpCreateRoomFunc  func,
                                          gpointer                user_data,
                                          GDestroyNotify          destroy);

/**
 * clawt_mcp_tools_set_react_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): the hook
 * @user_data: passed to @func
 * @destroy: frees @user_data
 *
 * Without this clawtilla_react and clawtilla_unreact refuse.
 *
 * Since: 0.83.0
 */
void clawt_mcp_tools_set_react_func(ClawtMcpTools     *self,
                                    ClawtMcpReactFunc  func,
                                    gpointer           user_data,
                                    GDestroyNotify     destroy);

/**
 * clawt_mcp_tools_set_image_store:
 * @self: a #ClawtMcpTools
 * @store: (nullable): the disk images that have been fetched
 *
 * So an agent creating a VM agent can be told which images exist rather
 * than inventing a path.  The designer could not name one and had to be
 * stopped from choosing `vm` at all; this is the other answer to the
 * same problem.
 */
void clawt_mcp_tools_set_image_store(ClawtMcpTools     *self,
                                     ClawtVmImageStore *store);

/**
 * clawt_mcp_tools_set_skill_library:
 * @self: a #ClawtMcpTools
 * @library: (nullable): the fleet's skills, or %NULL when there are none
 *
 * So an agent can list and read the procedures it has been given.
 *
 * Unowned, and re-set on every reload: `skills.dir` is in the file a
 * reload rereads, so a library kept by reference here would go on
 * answering correctly about a directory nobody has configured any more.
 * %NULL withdraws both skill tools rather than leaving them to fail.
 */
void clawt_mcp_tools_set_skill_library(ClawtMcpTools     *self,
                                       ClawtSkillLibrary *library);

/**
 * clawt_mcp_tools_set_attachment_dir:
 * @self: a #ClawtMcpTools
 * @dir: (nullable): where files sent to an operator are kept
 *
 * Gives agents a way to send a file rather than only text.
 *
 * The bytes are copied here at send time.  Passing the path through
 * would work for a client on the same host and show nothing for a remote
 * one -- a failure that looks like a broken image rather than an
 * unsupported configuration.  Without a directory the `attachments`
 * argument is refused with a reason instead of silently ignored.
 */
void clawt_mcp_tools_set_attachment_dir(ClawtMcpTools *self,
                                        const gchar   *dir);

/**
 * clawt_mcp_tools_set_event_bus:
 * @self: a #ClawtMcpTools
 * @bus: (transfer none) (nullable): where to publish what agents do
 *
 * Puts an agent's own tool calls on the audit trail.
 *
 * `clawtilla_computer_exec` run by a *person* through a client has been
 * published as `computer.exec` since the daemon was written, because
 * running something on the machine is the most consequential thing that
 * socket can do.  The same command run by the agent itself reached no
 * bus at all -- there was no route from here to one -- so
 * `docs/security.org` asserted both were audited while the half a
 * reader would most want to look up was the missing one.
 *
 * Unowned.  The bus outlives the tools, which the daemon builds and
 * drops with the rest of its components.
 */
/**
 * clawt_mcp_tools_set_takeover:
 * @self: a #ClawtMcpTools
 * @takeover: (transfer none) (nullable): who is holding which screen
 *
 * Gives the tools the lease, so an agent can ask for a person.
 *
 * Unowned, like the other hooks here: the daemon owns it and outlives
 * this. Without it `clawtilla_request_hands` refuses rather than
 * pretending -- a library embedded without a daemon has nobody to ask.
 */
void clawt_mcp_tools_set_takeover(ClawtMcpTools *self,
                                  ClawtTakeover *takeover);

void clawt_mcp_tools_set_event_bus(ClawtMcpTools *self,
                                   ClawtEventBus *bus);

/**
 * ClawtMcpToolObserverFunc:
 * @agent_id: which agent made the call
 * @tool: the tool it called
 * @args: (nullable): its arguments, serialised
 * @user_data: what was passed to clawt_mcp_tools_set_observer()
 *
 * One tool call, before it is dispatched.
 */
typedef void (*ClawtMcpToolObserverFunc)(const gchar *agent_id,
                                         const gchar *tool,
                                         const gchar *args,
                                         gpointer     user_data);

/**
 * clawt_mcp_tools_set_observer:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified) (closure user_data): what to tell about
 *   each call, or %NULL for nothing
 * @user_data: passed to @func
 * @notify: (nullable): frees @user_data
 *
 * Tells the daemon about every tool call as it arrives, which is what
 * feeds the repeat counter and the turn watchdog's idea of activity.
 *
 * Told **before** dispatch and before the permission check, because a
 * refused call is still a call: an agent that has been told twenty times
 * it may not use a tool is looping exactly as hard as one that is being
 * served, and counting only the successes would hide the case that
 * matters most.
 */
void clawt_mcp_tools_set_observer(ClawtMcpTools            *self,
                                  ClawtMcpToolObserverFunc  func,
                                  gpointer                  user_data,
                                  GDestroyNotify            notify);

/**
 * ClawtMcpProjectFunc:
 * @task: the task just made, its checkout if any already on it
 * @named: (nullable): the project the delegation asked for
 * @review_given: whether the delegation named its own reviewer
 * @user_data: what the setter was given
 * @error: (out) (optional): return location for a #GError
 *
 * Places the task in its project: which one, what its assignee is told,
 * the project's reviewer, and whether the project may take new work.
 *
 * Returns: %FALSE with @error set when the work is refused
 */
typedef gboolean (*ClawtMcpProjectFunc)(ClawtTask    *task,
                                        const gchar  *named,
                                        gboolean      review_given,
                                        gpointer      user_data,
                                        GError      **error);

/**
 * clawt_mcp_tools_set_project_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): what clawtilla_delegate calls
 * @user_data: passed to @func
 */
void clawt_mcp_tools_set_project_func(ClawtMcpTools       *self,
                                      ClawtMcpProjectFunc  func,
                                      gpointer             user_data);

/**
 * ClawtMcpReviewFunc:
 * @reviewer: the agent giving the verdict
 * @task_id: the task in review
 * @accept: whether it accepts the result
 * @notes: (nullable): what to change
 * @user_data: what the setter was given
 * @error: (out) (optional): return location for a #GError
 *
 * Records a review verdict and does what follows from it -- telling the
 * assignee what to change, or whoever is waiting that it is done.
 *
 * Returns: (transfer full) (nullable): what to tell @reviewer, or %NULL
 *   with @error set when refused
 */
typedef gchar *(*ClawtMcpReviewFunc)(const gchar  *reviewer,
                                     const gchar  *task_id,
                                     gboolean      accept,
                                     const gchar  *notes,
                                     gpointer      user_data,
                                     GError      **error);

/**
 * clawt_mcp_tools_set_review_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): what clawtilla_task_review calls
 * @user_data: passed to @func
 */
void clawt_mcp_tools_set_review_func(ClawtMcpTools      *self,
                                     ClawtMcpReviewFunc  func,
                                     gpointer            user_data);

/**
 * ClawtMcpRankFunc:
 * @who: the reviewer, or "user" for the operator
 * @group_id: the best-of group
 * @pick: a candidate id, "accept" or "reject"
 * @ranking: (nullable): candidate ids, best first
 * @reasons: (nullable): why, as text or a JSON object
 * @merge_suggestion: (nullable): what to keep from the others
 * @user_data: what the setter was given
 * @error: (out) (optional): return location for a #GError
 *
 * The one verdict for a best-of, whichever door it came through.
 *
 * Returns: (transfer full) (nullable): what to tell @who, or %NULL
 *   with @error set when refused
 */
typedef gchar *(*ClawtMcpRankFunc)(const gchar  *who,
                                   const gchar  *group_id,
                                   const gchar  *pick,
                                   const gchar  *ranking,
                                   const gchar  *reasons,
                                   const gchar  *merge_suggestion,
                                   gpointer      user_data,
                                   GError      **error);

/**
 * clawt_mcp_tools_set_rank_func:
 * @self: a #ClawtMcpTools
 * @func: (nullable) (scope notified): what clawtilla_rank_candidates calls
 * @user_data: passed to @func
 */
void clawt_mcp_tools_set_rank_func(ClawtMcpTools    *self,
                                   ClawtMcpRankFunc  func,
                                   gpointer          user_data);

/**
 * clawt_mcp_tools_deliver_held:
 * @self: a #ClawtMcpTools
 * @from_agent: who delegated it
 * @target: the assignee, or the task's own room
 * @body: the work with its contract, as delegation built it
 * @task_id: the task it carries
 * @depth: the hop depth it was delegated at
 * @priority: its priority
 * @turn_room: (nullable): the conversation it was delegated from
 * @error: (out) (optional): return location for a #GError
 *
 * Hands over a delegation that was held for its blockers, through the
 * same delivery path clawtilla_delegate uses, so it arrives exactly as
 * it would have: from the delegator, at its hop depth, into the same
 * conversation, with the task contract on it.
 *
 * Returns: %TRUE when delivered
 */
gboolean clawt_mcp_tools_deliver_held(ClawtMcpTools *self,
                                      const gchar   *from_agent,
                                      const gchar   *target,
                                      const gchar   *body,
                                      const gchar   *task_id,
                                      gint           depth,
                                      ClawtPriority  priority,
                                      const gchar   *turn_room,
                                      GError       **error);

/**
 * clawt_mcp_tools_set_incident_desk:
 * @self: a #ClawtMcpTools
 * @desk: (nullable): where broken runs are filed and retried
 *
 * Unset, `clawtilla_task_retry` is not offered.  Borrowed: whoever owns
 * @desk keeps it alive for as long as the tools are in use.
 */
void clawt_mcp_tools_set_incident_desk(ClawtMcpTools     *self,
                                       ClawtIncidentDesk *desk);

/**
 * clawt_mcp_tools_set_room_manager:
 * @self: a #ClawtMcpTools
 * @rooms: (transfer none) (nullable): the fleet's rooms
 *
 * Lets the room tools look up and create rooms.  Without it
 * clawtilla_create_room and clawtilla_room_history are listed but
 * cannot work.
 */
void clawt_mcp_tools_set_room_manager(ClawtMcpTools    *self,
                                      ClawtRoomManager *rooms);

/**
 * clawt_mcp_tools_set_transcript_index:
 * @self: a #ClawtMcpTools
 * @index: (transfer none) (nullable): the fleet's searchable transcript
 *
 * Lets clawtilla_recall search past conversations.
 *
 * Without it the tool is not offered at all rather than offered and
 * failing -- a library embedded without a daemon has no index, and an
 * agent that can see a tool will try it.
 */
void clawt_mcp_tools_set_transcript_index(ClawtMcpTools        *self,
                                          ClawtTranscriptIndex *index);

/**
 * clawt_mcp_tools_list:
 * @self: a #ClawtMcpTools
 * @agent_id: the agent asking
 *
 * The MCP tools/list reply for one agent, with tools it may not use
 * omitted entirely.
 *
 * Omitted rather than listed-and-refused: an agent that can see a tool will
 * try it, and a refusal costs a turn to discover something it could have
 * been told up front.
 *
 * Returns: (transfer full): the tool list
 */
/**
 * clawt_mcp_tools_set_tool_providers:
 * @self: a #ClawtMcpTools
 * @providers: (transfer none) (nullable) (element-type GObject): objects
 *   implementing #ClawtToolProvider
 *
 * Adds plugin-provided tools to what agents are offered.
 *
 * Listed alongside the built-in tools rather than in a separate namespace,
 * because from the agent's side there is no difference: a tool is a tool.
 * Plugin tools are still subject to the same per-agent allow and deny
 * lists.
 */
void clawt_mcp_tools_set_tool_providers(ClawtMcpTools *self,
                                        GPtrArray     *providers);

JsonNode *clawt_mcp_tools_list(ClawtMcpTools *self, const gchar *agent_id);

/**
 * clawt_mcp_tools_call:
 * @self: a #ClawtMcpTools
 * @agent_id: the agent calling
 * @room_id: (nullable): which of the agent's conversations this call
 *   belongs to, or %NULL when the caller cannot say
 * @request: (transfer none): an MCP JSON-RPC request
 *
 * Handles one tool call.
 *
 * Returns: (transfer full): the JSON-RPC response
 */
JsonNode *clawt_mcp_tools_call(ClawtMcpTools *self,
                               const gchar   *agent_id,
                               const gchar   *room_id,
                               JsonNode      *request);

/**
 * clawt_mcp_tools_set_memory_delay:
 * @milliseconds: how long, 0 for none
 *
 * A test hook: how long a clawtilla_memory_* tool's store work sleeps
 * first, on whichever thread does it -- a slow disk, so a test can show
 * the calling context keeps running while a memory is read or written
 * (VENTURE #416).
 *
 * Since: 0.87.0
 */
void clawt_mcp_tools_set_memory_delay(guint milliseconds);

/**
 * clawt_mcp_tools_call_defers: (skip)
 * @self: a #ClawtMcpTools
 * @agent_id: the agent calling
 * @request: (transfer none): an MCP JSON-RPC request
 *
 * Whether this call must be answered later rather than from the caller's
 * context.
 *
 * True for a tool whose work waits: computer_exec, a routine test, recall
 * (its search is queued behind the index writes on the store writer), web,
 * inbox, Matrix, browser, display, media, grok dispatch, why, and a
 * clawtilla_delegate that names a repository -- its checkout is git, and
 * answering it inline stalls every other client for as long as that
 * takes.  A delegate with no repository answers from memory and stays
 * synchronous, unless an action rule says somebody must look first.
 *
 * A caller that gets %TRUE must use clawt_mcp_tools_call_async().
 * A tool the agent may not use answers %FALSE, so the refusal is the
 * synchronous one, in the same words.
 *
 * Returns: %TRUE if the call blocks
 */
/**
 * clawt_mcp_tools_refusal: (skip)
 * @request: (nullable): the request being refused
 * @text: what to tell the agent
 *
 * A tool-call response carrying @text as an error, correlated to
 * @request.
 *
 * For a caller that has to refuse a call it cannot dispatch -- the
 * daemon's bridge-link handler refuses the one tool that waits on a
 * command, because it runs on the main context and returns its answer
 * synchronously.  Built here so the refusal is the same shape as a
 * tool's own error rather than a second spelling of one.
 *
 * Returns: (transfer full): the response
 */
JsonNode *clawt_mcp_tools_refusal(JsonNode *request, const gchar *text);

gboolean clawt_mcp_tools_call_defers(ClawtMcpTools *self,
                                     const gchar   *agent_id,
                                     JsonNode      *request);

/**
 * clawt_mcp_tools_call_defers_in_room: (skip)
 * @self: a #ClawtMcpTools
 * @agent_id: the agent calling
 * @room_id: (nullable): the room the call came from, as passed to
 *   clawt_mcp_tools_call() or clawt_mcp_tools_call_async()
 * @request: (transfer none): an MCP JSON-RPC request
 *
 * clawt_mcp_tools_call_defers(), for a caller that knows the room.  Some
 * rules are about the conversation -- a linked fleet's cap, a
 * consultation -- so a caller with a room in hand must pass it, or a call
 * that has to ask a person is answered "this route cannot wait".
 *
 * Returns: %TRUE if the call blocks
 */
gboolean clawt_mcp_tools_call_defers_in_room(ClawtMcpTools *self,
                                             const gchar   *agent_id,
                                             const gchar   *room_id,
                                             JsonNode      *request);

/**
 * clawt_mcp_tools_call_async: (skip)
 * @self: a #ClawtMcpTools
 * @agent_id: the agent calling
 * @request: (transfer none): an MCP JSON-RPC request
 * @callback: called on the context this was dispatched from
 * @user_data: data for @callback
 *
 * Handles one tool call, waiting on a worker thread.
 *
 * The lookup and the audit trail stay on the calling context; only the
 * command itself runs on the thread. A refusal is still delivered
 * through @callback, so a caller that has already deferred its reply
 * always has something to answer with.
 */
void clawt_mcp_tools_call_async(ClawtMcpTools       *self,
                                const gchar         *agent_id,
                                const gchar         *room_id,
                                JsonNode            *request,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data);

/**
 * clawt_mcp_tools_call_finish: (skip)
 * @self: a #ClawtMcpTools
 * @result: the #GAsyncResult
 *
 * Returns: (transfer full): the JSON-RPC response
 */
JsonNode *clawt_mcp_tools_call_finish(ClawtMcpTools *self,
                                      GAsyncResult  *result);

/**
 * clawt_mcp_tools_set_main_context:
 * @self: a #ClawtMcpTools
 * @context: (nullable): the context an asynchronous answer must arrive on
 *
 * Names the context clawt_mcp_tools_call_async() completes on.
 *
 * Without it a task takes whatever is thread-default when the call comes
 * in, which is the process default unless a caller pushed one --
 * dispatching a source pushes nothing. An answer would then be queued on
 * a loop the daemon does not run, and the request would never be
 * answered at all.
 *
 * %NULL means the ambient context, which is right for a caller that has
 * only one.
 */
void clawt_mcp_tools_set_main_context(ClawtMcpTools *self,
                                      GMainContext  *context);

/**
 * clawt_mcp_tools_config_offers:
 * @config: an agent's settings
 * @tool_name: a built-in tool
 *
 * The part of clawt_mcp_tools_is_permitted() that the settings alone
 * decide: the assigning role for a tool that assigns, then tools.deny
 * and tools.allow.  For text written where there is no running agent to
 * ask; it says nothing about capabilities.
 *
 * Returns: %TRUE if the settings offer the tool
 *
 * Since: 0.110.11
 */
gboolean clawt_mcp_tools_config_offers(ClawtAgentConfig *config,
                                       const gchar      *tool_name);

/**
 * clawt_mcp_tools_is_permitted:
 * @self: a #ClawtMcpTools
 * @agent_id: an agent
 * @tool_name: a tool
 *
 * Whether @agent_id may call @tool_name, applying its allow and deny lists
 * and the capabilities it actually has.
 *
 * Returns: %TRUE if the call is permitted
 */
gboolean clawt_mcp_tools_is_permitted(ClawtMcpTools *self,
                                      const gchar   *agent_id,
                                      const gchar   *tool_name);

G_END_DECLS
