/*
 * clawt-link.h - One live connection to one agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon end of the connection an agent's clawtilla channel dials in
 * on.  Carries three kinds of traffic over one socket:
 *
 *   control.*  handshake and keepalives
 *   chat.*     messages to and from the agent
 *   mcp.*      the agent calling the orchestration tools
 *
 * Framing is one JSON envelope per line, using libreclaw's bridge protocol
 * codec.  Sharing the codec rather than inventing a second one means a
 * change to the envelope is made once.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "clawt-types.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_LINK (clawt_link_get_type())

G_DECLARE_FINAL_TYPE(ClawtLink, clawt_link, CLAWT, LINK, GObject)

/**
 * ClawtLinkMcpHandler:
 * @link: the #ClawtLink the request arrived on
 * @request: (transfer none): the MCP JSON-RPC request
 * @user_data: data passed when the handler was installed
 *
 * Called when an agent invokes an orchestration tool.
 *
 * Returns: (transfer full) (nullable): the JSON-RPC response, or %NULL to
 *   send no reply now -- the handler may answer later with
 *   clawt_link_answer_mcp()
 */
typedef JsonNode *(*ClawtLinkMcpHandler)(ClawtLink *link,
                                         JsonNode  *request,
                                         gpointer   user_data);

/**
 * clawt_link_new:
 * @connection: (transfer none): the accepted connection
 *
 * Wraps an accepted connection.  The link starts unidentified: it belongs
 * to no agent until a hello frame arrives and is accepted.
 *
 * Returns: (transfer full): a new #ClawtLink
 */
ClawtLink *clawt_link_new(GSocketConnection *connection);

/**
 * clawt_link_start:
 * @self: a #ClawtLink
 *
 * Begins reading.  Call once, after connecting to the signals -- frames
 * that arrived before a handler was attached would otherwise be dropped.
 */
void clawt_link_start(ClawtLink *self);

/**
 * clawt_link_close:
 * @self: a #ClawtLink
 * @reason: (nullable): why, sent to the agent before closing
 *
 * Closes the link, telling the agent first so it can distinguish a
 * deliberate close from the daemon crashing.
 */
void clawt_link_close(ClawtLink   *self,
                      const gchar *reason);

/**
 * clawt_link_get_agent_id:
 * @self: a #ClawtLink
 *
 * Returns: (transfer none) (nullable): the agent this link belongs to, or
 *   %NULL before the handshake
 */
const gchar *clawt_link_get_agent_id(ClawtLink *self);

/**
 * clawt_link_get_reply_failure:
 * @self: a #ClawtLink
 *
 * While #ClawtLink::message is emitted for a reply whose turn failed --
 * a chat.message_out carrying `failed: true` (libreclaw 0.32.1) -- why
 * it failed; %NULL for an ordinary reply and outside the emission.
 *
 * Returns: (transfer none) (nullable): the failure, or %NULL
 */
const gchar *clawt_link_get_reply_failure(ClawtLink *self);

/**
 * CLAWT_LINK_ENDED_STOP_HOOK_CAPPED:
 *
 * The turn ended because a Stop hook refused every draft of its answer
 * and the CLI gave up, so no reply follows (`model.refused_drafts: drop`).
 *
 * Since: 0.101.0
 */
#define CLAWT_LINK_ENDED_STOP_HOOK_CAPPED "stop_hook_capped"

/**
 * clawt_link_get_turn_ended:
 * @self: a #ClawtLink
 *
 * While #ClawtLink::typing is emitted for the end of a turn, why the
 * turn ended without a reply, when the agent said so: the `ended` of a
 * chat.typing frame carrying `typing: false` (libreclaw 0.46.2).  %NULL
 * for an ordinary end, for an agent that does not send it, while a turn
 * is running and outside the emission.  A word this daemon does not know
 * is returned as it came, for the caller to ignore.
 *
 * Returns: (transfer none) (nullable): the reason, such as
 *   %CLAWT_LINK_ENDED_STOP_HOOK_CAPPED, or %NULL
 *
 * Since: 0.101.0
 */
const gchar *clawt_link_get_turn_ended(ClawtLink *self);

/**
 * clawt_link_get_agent_name:
 * @self: a #ClawtLink
 *
 * Returns: (transfer none) (nullable): the agent's display name
 */
const gchar *clawt_link_get_agent_name(ClawtLink *self);

/**
 * clawt_link_is_open:
 * @self: a #ClawtLink
 *
 * Returns: %TRUE while the connection is usable
 */
gboolean clawt_link_is_open(ClawtLink *self);

/**
 * clawt_link_deliver:
 * @self: a #ClawtLink
 * @room_id: (nullable): the room the message is in
 * @sender_id: who sent it
 * @sender_name: (nullable): their display name
 * @body: the message
 * @thread_id: (nullable): thread to reply into
 * @session_peer: (nullable): the counterparty whose conversation this
 *   message belongs to, when that is not @sender_id
 * @error: (out) (optional): return location for a #GError
 *
 * Delivers a message to the agent.
 *
 * @session_peer rides the frame for libreclaw's router, which keys
 * sessions on (room, sender): a system notice sent as "clawtilla" into
 * a direct room matched no existing session and allocated a fresh one
 * holding nothing but the notice.  With the peer named, the notice
 * resumes the conversation it is about.  The sender is untouched --
 * transcripts and guards still see who wrote it.
 *
 * Returns: %TRUE if it reached the socket
 */
gboolean clawt_link_deliver(ClawtLink    *self,
                            const gchar  *room_id,
                            const gchar  *sender_id,
                            const gchar  *sender_name,
                            const gchar  *body,
                            const gchar  *thread_id,
                            const gchar  *session_peer,
                            GError      **error);

/**
 * clawt_link_deliver_full:
 * @self: a #ClawtLink
 * @room_id: (nullable): the room the message is in
 * @sender_id: who sent it
 * @sender_name: (nullable): their display name
 * @body: the message
 * @thread_id: (nullable): thread to reply into
 * @session_peer: (nullable): as for clawt_link_deliver()
 * @model: (nullable): a model for the turn this message starts, or %NULL
 *   for the agent's own
 * @overrides_allowed: whether a `$OVERRIDE(...)` in @body may take
 *   effect; %FALSE for text another agent wrote
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_link_deliver() with the two members libreclaw 0.28.0 reads.
 * @model is applied when the turn starts and taken back when it ends.
 * @overrides_allowed is %FALSE for a peer's message: libreclaw honoured
 * `$OVERRIDE(model=...)` from any sender, so one agent's sentence could
 * choose another agent's model, voice and effort.
 *
 * Returns: %TRUE if it reached the socket
 */
gboolean clawt_link_deliver_full(ClawtLink    *self,
                                 const gchar  *room_id,
                                 const gchar  *sender_id,
                                 const gchar  *sender_name,
                                 const gchar  *body,
                                 const gchar  *thread_id,
                                 const gchar  *session_peer,
                                 const gchar  *model,
                                 gboolean      overrides_allowed,
                                 GError      **error);

/**
 * clawt_link_deliver_steer:
 * @self: a #ClawtLink
 * @room_id: (nullable): the room the message is in
 * @sender_id: who sent it
 * @sender_name: (nullable): their display name
 * @body: the message
 * @thread_id: (nullable): thread to reply into
 * @session_peer: (nullable): as for clawt_link_deliver()
 * @model: (nullable): as for clawt_link_deliver_full()
 * @overrides_allowed: as for clawt_link_deliver_full()
 * @message_id: (nullable): the daemon's id for the message, which
 *   `chat.steered` names when the agent answers
 * @steer: ask the agent to hand the message to the turn already running
 *   in its session instead of queueing it
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_link_deliver_full() with the two members libreclaw 0.30.0 reads.
 * @steer is sent only with a @message_id and only to an agent that said
 * it answers steer requests (clawt_link_get_can_steer()); otherwise the
 * message goes as an ordinary one, which is what the agent would have
 * done with it anyway.
 *
 * Returns: %TRUE if it reached the socket
 *
 * Since: 0.28.0
 */
gboolean clawt_link_deliver_steer(ClawtLink    *self,
                                  const gchar  *room_id,
                                  const gchar  *sender_id,
                                  const gchar  *sender_name,
                                  const gchar  *body,
                                  const gchar  *thread_id,
                                  const gchar  *session_peer,
                                  const gchar  *model,
                                  gboolean      overrides_allowed,
                                  const gchar  *message_id,
                                  gboolean      steer,
                                  GError      **error);

/**
 * clawt_link_deliver_task:
 * @self: a #ClawtLink
 * @room_id: (nullable): the room the message is in
 * @sender_id: who sent it
 * @sender_name: (nullable): their display name
 * @body: the message
 * @thread_id: (nullable): thread to reply into
 * @session_peer: (nullable): as for clawt_link_deliver()
 * @model: (nullable): as for clawt_link_deliver_full()
 * @overrides_allowed: as for clawt_link_deliver_full()
 * @message_id: (nullable): as for clawt_link_deliver_steer()
 * @steer: as for clawt_link_deliver_steer()
 * @task_id: (nullable): the task whose turn this message starts, or
 *   %NULL for a turn that belongs to no task
 * @task_cgroup: (nullable): with @task_id, the cgroup directory the
 *   turn's AI CLI is to start in
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_link_deliver_steer() with the two members libreclaw 0.32.3 reads:
 * the agent runs the turn's CLI with `CLAWTILLA_TASK_ID` set to @task_id,
 * and starts it in @task_cgroup, so that it and everything it starts end
 * when the task does.  @task_cgroup is sent only with a @task_id and only
 * to an agent whose hello listed "task_scope"
 * (clawt_link_get_can_task_scope()).
 *
 * Returns: %TRUE if it reached the socket
 *
 * Since: 0.84.0
 */
gboolean clawt_link_deliver_task(ClawtLink    *self,
                                 const gchar  *room_id,
                                 const gchar  *sender_id,
                                 const gchar  *sender_name,
                                 const gchar  *body,
                                 const gchar  *thread_id,
                                 const gchar  *session_peer,
                                 const gchar  *model,
                                 gboolean      overrides_allowed,
                                 const gchar  *message_id,
                                 gboolean      steer,
                                 const gchar  *task_id,
                                 const gchar  *task_cgroup,
                                 GError      **error);

/**
 * ClawtTurnShape:
 * @deltas: send the reply as it is written (#ClawtLink::delta)
 * @keep_process: another message follows soon; keep the CLI for it
 * @steer: ask for the running turn to take the words, whatever
 *   `agents.steer` says
 * @model: (nullable): a model for this turn alone
 * @effort: (nullable): an effort for this turn alone
 * @images: (nullable): pictures: `{path, mime, name}` objects
 *
 * How one turn is to be run, beyond what it is about: what a live call
 * asks of its turns.  An agent whose libreclaw does not know a member
 * passes over it.
 *
 * Since: 0.107.0
 */
typedef struct _ClawtTurnShape ClawtTurnShape;

struct _ClawtTurnShape {
    gboolean   deltas;
    gboolean   keep_process;
    gboolean   steer;
    gchar     *model;
    gchar     *effort;
    JsonArray *images;
};

#define CLAWT_TYPE_TURN_SHAPE (clawt_turn_shape_get_type())
GType clawt_turn_shape_get_type(void) G_GNUC_CONST;

/**
 * clawt_turn_shape_new:
 *
 * Returns: (transfer full): a shape that asks for nothing
 *
 * Since: 0.107.0
 */
ClawtTurnShape *clawt_turn_shape_new(void);

/**
 * clawt_turn_shape_copy:
 * @self: a #ClawtTurnShape
 *
 * Returns: (transfer full): a copy
 *
 * Since: 0.107.0
 */
ClawtTurnShape *clawt_turn_shape_copy(const ClawtTurnShape *self);

/**
 * clawt_turn_shape_free:
 * @self: (nullable) (transfer full): a #ClawtTurnShape
 *
 * Since: 0.107.0
 */
void clawt_turn_shape_free(ClawtTurnShape *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ClawtTurnShape, clawt_turn_shape_free)

/**
 * clawt_link_get_can_deltas:
 * @self: a #ClawtLink
 *
 * Returns: whether the agent sends a reply as it is written when asked
 *   (`reply_deltas`, libreclaw 0.49.0)
 *
 * Since: 0.107.0
 */
gboolean clawt_link_get_can_deltas(ClawtLink *self);

/**
 * clawt_link_get_can_cancel_turn:
 * @self: a #ClawtLink
 *
 * Returns: whether the agent answers clawt_link_cancel_turn()
 *   (`turn_cancel`, libreclaw 0.49.0)
 *
 * Since: 0.107.0
 */
gboolean clawt_link_get_can_cancel_turn(ClawtLink *self);

/**
 * clawt_link_cancel_turn:
 * @self: a #ClawtLink
 * @room_id: the room whose turn to end
 * @message_id: (nullable): the message it answers, or %NULL for whichever
 *   is running
 * @id: (nullable): what #ClawtLink::cancelled is to name
 * @error: (out) (optional): return location for a #GError
 *
 * Ends one room's turn and leaves the agent's others alone.
 *
 * Returns: %FALSE when the agent cannot be asked
 *
 * Since: 0.107.0
 */
gboolean clawt_link_cancel_turn(ClawtLink    *self,
                                const gchar  *room_id,
                                const gchar  *message_id,
                                const gchar  *id,
                                GError      **error);

/**
 * clawt_link_deliver_turn:
 * @self: a #ClawtLink
 * @room_id: (nullable): the room the message is in
 * @sender_id: who sent it
 * @sender_name: (nullable): their display name
 * @body: the message
 * @thread_id: (nullable): thread to reply into
 * @session_peer: (nullable): as for clawt_link_deliver()
 * @model: (nullable): as for clawt_link_deliver_full()
 * @overrides_allowed: as for clawt_link_deliver_full()
 * @message_id: (nullable): as for clawt_link_deliver_steer()
 * @steer: as for clawt_link_deliver_steer()
 * @task_id: (nullable): as for clawt_link_deliver_task()
 * @task_cgroup: (nullable): as for clawt_link_deliver_task()
 * @session_dir: (nullable): the directory of @room_id's own, made for
 *   this conversation alone (VENTURE #213), or %NULL for none
 * @shape: (nullable): how the turn is to be run (since 0.107.0)
 * @error: (out) (optional): return location for a #GError
 *
 * clawt_link_deliver_task() with `session_dir`, which libreclaw exports
 * to the turn's CLI as `CLAWT_SESSION_DIR`.  It is sent to every agent:
 * a libreclaw that does not know the member passes over it, and the turn
 * runs without the variable.
 *
 * Returns: %TRUE if it reached the socket
 *
 * Since: 0.86.0
 */
gboolean clawt_link_deliver_turn(ClawtLink    *self,
                                 const gchar  *room_id,
                                 const gchar  *sender_id,
                                 const gchar  *sender_name,
                                 const gchar  *body,
                                 const gchar  *thread_id,
                                 const gchar  *session_peer,
                                 const gchar  *model,
                                 gboolean      overrides_allowed,
                                 const gchar  *message_id,
                                 gboolean      steer,
                                 const gchar  *task_id,
                                 const gchar  *task_cgroup,
                                 const gchar  *session_dir,
                                 const ClawtTurnShape *shape,
                                 GError      **error);

/**
 * clawt_link_get_can_steer:
 * @self: a #ClawtLink
 *
 * Whether the agent on this link answers steer requests: its hello
 * listed "steer" in `features` (libreclaw 0.30.0 and later).  An agent
 * that did not would take a steer as an ordinary message and never say
 * so, leaving the daemon holding that message's turn description for an
 * answer that never comes.
 *
 * Returns: %TRUE if a steer may be asked of this agent
 *
 * Since: 0.28.0
 */
gboolean clawt_link_get_can_steer(ClawtLink *self);

/**
 * clawt_link_set_can_steer:
 * @self: a #ClawtLink
 * @can_steer: what the agent said
 *
 * For tests standing in for an agent's hello.
 *
 * Since: 0.28.0
 */
void clawt_link_set_can_steer(ClawtLink *self, gboolean can_steer);

/**
 * clawt_link_get_can_inject:
 * @self: a #ClawtLink
 *
 * Whether the agent on this link runs a message in another channel's
 * conversation when asked: its hello listed "inject" in `features`
 * (libreclaw 0.30.4 and later).
 *
 * Returns: %TRUE if clawt_link_deliver_channel() may be used
 *
 * Since: 0.34.2
 */
gboolean clawt_link_get_can_inject(ClawtLink *self);

/**
 * clawt_link_set_can_inject:
 * @self: a #ClawtLink
 * @can_inject: what the agent said
 *
 * For tests standing in for an agent's hello.
 *
 * Since: 0.34.2
 */
void clawt_link_set_can_inject(ClawtLink *self, gboolean can_inject);

/**
 * clawt_link_get_can_session_key:
 * @self: a #ClawtLink
 *
 * Whether deliveries into a session room may carry session_key: the
 * hello listed "session_key" in features (libreclaw 0.30.18).
 *
 * Returns: %TRUE if the member may be sent
 *
 * Since: 0.82.0
 */
gboolean clawt_link_get_can_session_key(ClawtLink *self);

/**
 * clawt_link_set_can_session_key:
 * @self: a #ClawtLink
 * @can_session_key: what the agent said
 *
 * For tests standing in for an agent's hello.
 *
 * Since: 0.82.0
 */
void clawt_link_set_can_session_key(ClawtLink *self,
                                    gboolean   can_session_key);

/**
 * clawt_link_get_can_session_drop:
 * @self: a #ClawtLink
 *
 * Whether chat.session_drop may be sent: the hello listed
 * "session_drop" in features (libreclaw 0.30.18).
 *
 * Returns: %TRUE if clawt_link_session_drop() may be used
 *
 * Since: 0.82.0
 */
gboolean clawt_link_get_can_session_drop(ClawtLink *self);

/**
 * clawt_link_set_can_session_drop:
 * @self: a #ClawtLink
 * @can_session_drop: what the agent said
 *
 * For tests standing in for an agent's hello.
 *
 * Since: 0.82.0
 */
void clawt_link_set_can_session_drop(ClawtLink *self,
                                     gboolean   can_session_drop);

/**
 * clawt_link_session_drop:
 * @self: a #ClawtLink
 * @session_key: the key chat.session_drop names
 * @id: (nullable): the envelope id the answer echoes
 * @error: (out) (optional): return location for a #GError
 *
 * Asks the agent to forget one libreclaw conversation.  Refused, with
 * "the agent's libreclaw is too old", when the hello did not list
 * session_drop.
 *
 * Returns: %TRUE if the frame reached the socket
 *
 * Since: 0.82.0
 */
gboolean clawt_link_session_drop(ClawtLink    *self,
                                 const gchar  *session_key,
                                 const gchar  *id,
                                 GError      **error);

/**
 * clawt_link_get_can_matrix_verify:
 * @self: a #ClawtLink
 *
 * Whether matrix.verify may be sent: the hello listed "matrix_verify"
 * in features (libreclaw 0.42.0, an agent with an encrypted Matrix
 * channel).
 *
 * Returns: %TRUE if clawt_link_matrix_verify() may be used
 *
 * Since: 0.94.0
 */
gboolean clawt_link_get_can_matrix_verify(ClawtLink *self);

/**
 * clawt_link_set_can_matrix_verify:
 * @self: a #ClawtLink
 * @can_matrix_verify: what the agent said
 *
 * For tests standing in for an agent's hello.
 *
 * Since: 0.94.0
 */
void clawt_link_set_can_matrix_verify(ClawtLink *self,
                                      gboolean   can_matrix_verify);

/**
 * clawt_link_matrix_verify:
 * @self: a #ClawtLink
 * @id: the envelope id the matrix.verify_result echoes
 * @payload: the request: `action` and its members (docs/bridge.org in
 *   libreclaw)
 * @secret: whether @payload holds a secret (a bootstrap's password): the
 *   serialised line is then wiped once written
 * @error: (out) (optional): return location for a #GError
 *
 * Sends one matrix.verify.  Refused when the hello did not list
 * "matrix_verify": such an agent would never answer.  With @secret the
 * caller still owns, and wipes, the copy inside @payload.
 *
 * Returns: %TRUE if the frame reached the socket
 *
 * Since: 0.94.0
 */
gboolean clawt_link_matrix_verify(ClawtLink    *self,
                                  const gchar  *id,
                                  JsonObject   *payload,
                                  gboolean      secret,
                                  GError      **error);

/**
 * ClawtLinkMediaHandler:
 * @link: a connection that has not said who it is, and now never will
 * @payload: what its `call.media` frame said
 * @connection: the connection
 * @answer: the line to write before any media, without its newline
 * @user_data: the handler's data
 * @error: (out) (optional): why it is refused
 *
 * Takes a connection that carries a call's media from here on.  A handler
 * that returns %TRUE owns it and writes @answer; one that returns %FALSE
 * sets @error.
 *
 * Returns: %TRUE when the connection was taken
 *
 * Since: 0.109.0
 */
typedef gboolean (*ClawtLinkMediaHandler)(ClawtLink         *link,
                                          JsonObject        *payload,
                                          GSocketConnection *connection,
                                          const gchar       *answer,
                                          gpointer           user_data,
                                          GError           **error);

/**
 * clawt_link_set_media_handler:
 * @self: a #ClawtLink
 * @handler: (nullable) (scope forever): takes a `call.media` connection
 * @user_data: for @handler
 *
 * What a connection is offered to when its first frame is `call.media`
 * and not a hello.  With none, such a frame is refused.
 *
 * Since: 0.109.0
 */
void clawt_link_set_media_handler(ClawtLink             *self,
                                  ClawtLinkMediaHandler  handler,
                                  gpointer               user_data);

/**
 * clawt_link_tell_hello_turns:
 * @self: a #ClawtLink
 *
 * Emits #ClawtLink::channel-turn or #ClawtLink::channel-waiting for each
 * turn and message the agent's hello named in `turns` (libreclaw
 * 0.51.8), once: what runs or waits on its other channels as it
 * connects.  The agent sends them again as frames of their own, but a
 * session that is too old is dropped before those are read.  For the
 * owner of the link to call once the agent can be told of them, and
 * before anything is delivered to it.
 *
 * Since: 0.110.11
 */
void clawt_link_tell_hello_turns(ClawtLink *self);

/**
 * clawt_link_get_can_calls:
 * @self: a #ClawtLink
 *
 * Whether the agent can carry a Matrix call: its hello listed "calls"
 * (libreclaw 0.50.0, a Matrix channel on matrix-glib).
 *
 * Returns: %TRUE if clawt_link_call() may be used
 *
 * Since: 0.109.0
 */
gboolean clawt_link_get_can_calls(ClawtLink *self);

/**
 * clawt_link_set_can_calls:
 * @self: a #ClawtLink
 * @can_calls: what the agent said
 *
 * For tests standing in for an agent's hello.
 *
 * Since: 0.109.0
 */
void clawt_link_set_can_calls(ClawtLink *self, gboolean can_calls);

/**
 * clawt_link_call:
 * @self: a #ClawtLink
 * @verb: `join`, `refuse`, `place` or `leave`
 * @payload: the frame's members (libreclaw's docs/bridge.org, "Calls")
 * @error: (out) (optional): return location for a #GError
 *
 * Tells the agent what to do about a call.  What comes of it arrives as
 * #ClawtLink::call.
 *
 * Returns: %TRUE if the frame reached the socket
 *
 * Since: 0.109.0
 */
gboolean clawt_link_call(ClawtLink    *self,
                         const gchar  *verb,
                         JsonObject   *payload,
                         GError      **error);

/**
 * clawt_link_get_can_matrix_tools:
 * @self: a #ClawtLink
 *
 * Whether matrix.tool may be sent: the hello listed "matrix_tools" in
 * features (libreclaw 0.44.0, an agent whose Matrix channel is
 * matrix-glib).
 *
 * Returns: %TRUE if clawt_link_matrix_tool() may be used
 *
 * Since: 0.95.0
 */
gboolean clawt_link_get_can_matrix_tools(ClawtLink *self);

/**
 * clawt_link_set_can_matrix_tools:
 * @self: a #ClawtLink
 * @can_matrix_tools: what the agent said
 *
 * For tests standing in for an agent's hello.
 *
 * Since: 0.95.0
 */
void clawt_link_set_can_matrix_tools(ClawtLink *self,
                                     gboolean   can_matrix_tools);

/**
 * clawt_link_matrix_tool:
 * @self: a #ClawtLink
 * @id: the envelope id the matrix.tool_result echoes
 * @payload: the request: `action` and its members (libreclaw's
 *   docs/bridge.org, "Matrix tools")
 * @error: (out) (optional): return location for a #GError
 *
 * Sends one matrix.tool.  Refused when the hello did not list
 * "matrix_tools": such an agent would never answer.  What may be asked
 * is the caller's to decide; this only carries it.
 *
 * Returns: %TRUE if the frame reached the socket
 *
 * Since: 0.95.0
 */
gboolean clawt_link_matrix_tool(ClawtLink    *self,
                                const gchar  *id,
                                JsonObject   *payload,
                                GError      **error);

/**
 * clawt_link_get_can_reactions:
 * @self: a #ClawtLink
 *
 * Whether the agent's hello listed "reactions" (libreclaw 0.32.0): it
 * reads `reactions` on chat.message_in and sends and takes chat.reaction.
 *
 * Returns: %TRUE when it does
 *
 * Since: 0.83.0
 */
gboolean clawt_link_get_can_reactions(ClawtLink *self);

/**
 * clawt_link_get_can_task_scope:
 * @self: a #ClawtLink
 *
 * Whether the agent's hello listed "task_scope" (libreclaw 0.32.3): it
 * starts a task's turn in the cgroup a chat.message_in names in
 * `task_cgroup`.  An agent that did not would start the CLI where it is,
 * so the daemon makes no cgroup for it.
 *
 * Returns: %TRUE when it does
 *
 * Since: 0.84.0
 */
gboolean clawt_link_get_can_task_scope(ClawtLink *self);

/**
 * clawt_link_set_can_reactions:
 * @self: a #ClawtLink
 * @can_reactions: what the hello said
 *
 * For tests.  Since: 0.83.0
 */
void clawt_link_set_can_reactions(ClawtLink *self, gboolean can_reactions);

/**
 * clawt_link_set_reactions_enabled:
 * @self: a #ClawtLink
 * @enabled: the agent's orchestration.reactions
 *
 * Whether a human-facing delivery tells the agent its reply may be a
 * reaction (`reactions: true` on chat.message_in).  Set by the daemon
 * from the agent's config when the link is added and when the config
 * changes.  Off by default.
 *
 * Since: 0.83.0
 */
void clawt_link_set_reactions_enabled(ClawtLink *self, gboolean enabled);

/**
 * clawt_link_send_reaction:
 * @self: a #ClawtLink
 * @room_id: (nullable): the room
 * @message_id: the message, by the daemon's id
 * @key: the emoji
 * @added: %FALSE when the reaction was taken back
 * @sender_id: (nullable): who reacted
 * @sender_name: (nullable): how to show them
 * @own: the message is the agent's own
 * @excerpt: (nullable): the start of the message
 * @error: (out) (optional): return location for a #GError
 *
 * Tells the agent about a reaction (chat.reaction).  A no-op returning
 * %TRUE for an agent that did not list "reactions".  Information only:
 * a wake is delivered as a message.
 *
 * Returns: %FALSE when the frame could not be written
 *
 * Since: 0.83.0
 */
gboolean clawt_link_send_reaction(ClawtLink    *self,
                                  const gchar  *room_id,
                                  const gchar  *message_id,
                                  const gchar  *key,
                                  gboolean      added,
                                  const gchar  *sender_id,
                                  const gchar  *sender_name,
                                  gboolean      own,
                                  const gchar  *excerpt,
                                  GError      **error);

/**
 * clawt_link_get_can_session_fork:
 * @self: a #ClawtLink
 *
 * Whether chat.session_fork may be sent: the hello listed
 * "session_fork" in features (libreclaw 0.31.0).
 *
 * Returns: %TRUE if clawt_link_session_fork() may be used
 *
 * Since: 0.82.0
 */
gboolean clawt_link_get_can_session_fork(ClawtLink *self);

/**
 * clawt_link_set_can_session_fork:
 * @self: a #ClawtLink
 * @can_session_fork: what the agent said
 *
 * For tests standing in for an agent's hello.
 *
 * Since: 0.82.0
 */
void clawt_link_set_can_session_fork(ClawtLink *self,
                                     gboolean   can_session_fork);

/**
 * clawt_link_session_fork:
 * @self: a #ClawtLink
 * @from_key: the session to fork
 * @at_message: the message_id of the delivery whose turn the fork
 *   starts after -- the id the link sent, not the room message's
 * @new_key: the new session's key
 * @id: (nullable): the envelope id the answer echoes
 * @error: (out) (optional): return location for a #GError
 *
 * Asks the agent to start @new_key as a copy of @from_key as it stood
 * after @at_message's turn, with the CLI's own fork.  Refused when the
 * hello did not list session_fork.  The answer is
 * #ClawtLink::session-forked.
 *
 * Returns: %TRUE if the frame reached the socket
 *
 * Since: 0.82.0
 */
gboolean clawt_link_session_fork(ClawtLink    *self,
                                 const gchar  *from_key,
                                 const gchar  *at_message,
                                 const gchar  *new_key,
                                 const gchar  *id,
                                 GError      **error);

/**
 * clawt_link_deliver_channel:
 * @self: a #ClawtLink
 * @channel: the agent's channel the conversation is on, e.g. "matrix"
 * @room_id: the room on that channel
 * @session_peer: (nullable): who the conversation is with, as the agent's
 *   runtime keyed its session
 * @body: what to hand the agent
 * @error: (nullable): return location for a #GError
 *
 * Starts a turn in a conversation the agent is having on *another*
 * channel -- a Matrix room -- as the daemon, so the turn has that
 * conversation behind it and its reply is posted there.  Used to hand
 * back the answer to something the agent asked a teammate from that
 * conversation.  Nothing of the turn comes back over the link: the
 * daemon sees a Matrix turn no more than it ever did.
 *
 * Returns: %TRUE if the frame was written; %FALSE with
 *   #CLAWT_ERROR_NOT_SUPPORTED when the agent cannot do this
 *
 * Since: 0.34.2
 */
gboolean clawt_link_deliver_channel(ClawtLink    *self,
                                    const gchar  *channel,
                                    const gchar  *room_id,
                                    const gchar  *session_peer,
                                    const gchar  *body,
                                    GError      **error);

/**
 * clawt_link_send_welcome:
 * @self: a #ClawtLink
 * @error: (out) (optional): return location for a #GError
 *
 * Accepts the handshake.  Until this is sent the agent does not know
 * whether it was recognised.
 *
 * Returns: %TRUE if it reached the socket
 */
gboolean clawt_link_send_welcome(ClawtLink  *self,
                                 GError    **error);

/**
 * clawt_link_send_error:
 * @self: a #ClawtLink
 * @code: a numeric code
 * @message: a human-readable explanation
 *
 * Tells the agent something went wrong, without closing.
 */
void clawt_link_send_error(ClawtLink   *self,
                           gint         code,
                           const gchar *message);

/**
 * clawt_link_get_queued_bytes:
 * @self: a #ClawtLink
 *
 * Frames are written without blocking: what the agent's socket had no
 * room for waits, in order, and is drained as the agent reads.
 *
 * Returns: the bytes still waiting to be written to the agent
 */
gsize clawt_link_get_queued_bytes(ClawtLink *self);

/**
 * clawt_link_set_write_limits:
 * @self: a #ClawtLink
 * @max_queued_bytes: the most that may wait to be written, or 0 for the
 *   default (32 MiB)
 * @stall_ms: how long waiting output may go with nothing taken before
 *   the link is dropped, or 0 for the default (30 seconds)
 *
 * The bounds past which an agent that has stopped reading is dropped
 * rather than allowed to hold the daemon's memory.  For tests, which
 * cannot wait thirty seconds, and for an embedding host with its own
 * idea of patience.
 */
void clawt_link_set_write_limits(ClawtLink *self,
                                 gsize      max_queued_bytes,
                                 guint      stall_ms);

/**
 * clawt_link_ping:
 * @self: a #ClawtLink
 *
 * Sends a keepalive.  An agent that stops answering is treated as gone.
 */
void clawt_link_ping(ClawtLink *self);

/**
 * clawt_link_seconds_since_seen:
 * @self: a #ClawtLink
 *
 * How long since anything arrived on this link.
 *
 * Returns: seconds since the last frame
 */
gint64 clawt_link_seconds_since_seen(ClawtLink *self);

/**
 * clawt_link_set_mcp_handler:
 * @self: a #ClawtLink
 * @handler: (nullable) (scope notified): called for mcp.request frames
 * @user_data: data for @handler
 * @destroy: (nullable): called when the handler is replaced or the link dies
 *
 * Installs the handler that serves the orchestration tools.
 */
void clawt_link_set_mcp_handler(ClawtLink           *self,
                                ClawtLinkMcpHandler  handler,
                                gpointer             user_data,
                                GDestroyNotify       destroy);

/**
 * clawt_link_get_mcp_request_id:
 * @self: a #ClawtLink
 *
 * The id of the mcp.request frame whose handler is running.  A handler
 * that returns %NULL to answer later keeps a copy of it and passes it to
 * clawt_link_answer_mcp() when the answer is ready.
 *
 * Returns: (nullable): the id, valid only while the handler runs; %NULL
 *   outside a handler
 *
 * Since: 0.83.8
 */
const gchar *clawt_link_get_mcp_request_id(ClawtLink *self);

/**
 * clawt_link_answer_mcp:
 * @self: a #ClawtLink
 * @id: (nullable): the request's id, from clawt_link_get_mcp_request_id()
 * @response: (transfer none): the JSON-RPC response
 *
 * Answers an mcp.request whose handler returned %NULL.  Nothing is sent
 * when the link has closed since.
 *
 * Since: 0.83.8
 */
void clawt_link_answer_mcp(ClawtLink   *self,
                           const gchar *id,
                           JsonNode    *response);

G_END_DECLS
