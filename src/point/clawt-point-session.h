/*
 * clawt-point-session.h - Point and Chat: one bubble's conversation
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * What a Point and Chat bubble is, without the bubble: who it talks to,
 * what was pointed at, the send (the picture through attachment.put,
 * then the message through msg.send), and the answer as it arrives on
 * the event stream -- each step of the turn as a one-line status, then
 * the reply.  Follow-ups go to the same conversation without the
 * pointed context again.
 *
 * clawtilla-gtk and clawtilla-lrg each draw one of these; neither
 * decides which event is the answer or how a work item is worded, so
 * the two cannot drift (AGENTS.md: "A rule both clients apply belongs
 * in the library").  Every request is asynchronous on the caller's main
 * context: a bubble never waits.
 */

#ifndef CLAWT_POINT_SESSION_H
#define CLAWT_POINT_SESSION_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"
#include "core/clawt-event.h"
#include "ipc/clawt-client.h"
#include "point/clawt-point.h"
#include "point/clawt-point-settings.h"

G_BEGIN_DECLS

/**
 * ClawtPointSessionState:
 * @CLAWT_POINT_SESSION_COMPOSING: nothing sent yet, or the last answer
 *   is in and the next question may be typed
 * @CLAWT_POINT_SESSION_SENDING: the picture or the message is on its way
 * @CLAWT_POINT_SESSION_WAITING: sent; the agent's answer has not arrived
 * @CLAWT_POINT_SESSION_FAILED: the send failed; the status says why
 *
 * Where one Point and Chat bubble is.
 *
 * Since: 0.90.0
 */
typedef enum {
    CLAWT_POINT_SESSION_COMPOSING = 0,
    CLAWT_POINT_SESSION_SENDING,
    CLAWT_POINT_SESSION_WAITING,
    CLAWT_POINT_SESSION_FAILED
} ClawtPointSessionState;

#define CLAWT_TYPE_POINT_SESSION (clawt_point_session_get_type())

/**
 * ClawtPointSession:
 *
 * One Point and Chat conversation.  Emits ::changed whenever anything a
 * bubble draws changes.
 *
 * Since: 0.90.0
 */
G_DECLARE_FINAL_TYPE(ClawtPointSession, clawt_point_session,
                     CLAWT, POINT_SESSION, GObject)

/**
 * clawt_point_session_new:
 * @client: the daemon connection the messages go through
 * @settings: (nullable): the settings; copied.  %NULL is every default
 *
 * Returns: (transfer full): a session with no agent and no context
 */
ClawtPointSession *clawt_point_session_new(ClawtClient        *client,
                                           ClawtPointSettings *settings);

/**
 * clawt_point_session_set_agents:
 * @self: a session
 * @agents: (nullable): `agent.list`'s `agents` array
 * @fleet_chief: (nullable): `agent.list`'s top-level `chief_of_staff`
 *
 * The fleet the picker offers.  Chooses the default recipient
 * (clawt_point_resolve_target()) unless one was picked already and is
 * still in the fleet.
 */
void clawt_point_session_set_agents(ClawtPointSession *self,
                                    JsonArray         *agents,
                                    const gchar       *fleet_chief);

/**
 * clawt_point_session_get_agents:
 * @self: a session
 *
 * Returns: (transfer none) (nullable): the fleet, as given
 */
JsonArray *clawt_point_session_get_agents(ClawtPointSession *self);

/**
 * clawt_point_session_set_agent:
 * @self: a session
 * @agent_id: (nullable): the agent picked, or `--agent`; one that is not
 *   messageable falls through to the default, as the resolver says
 *
 * Changing the agent starts a new conversation: earlier turns stay on
 * screen, but the next message carries the pointed context again.
 */
void clawt_point_session_set_agent(ClawtPointSession *self,
                                   const gchar       *agent_id);

/**
 * clawt_point_session_get_agent:
 * @self: a session
 *
 * Returns: (nullable): the agent messages go to
 */
const gchar *clawt_point_session_get_agent(ClawtPointSession *self);

/**
 * clawt_point_session_get_agent_name:
 * @self: a session
 *
 * Returns: (nullable): the agent's display name, or its id
 */
const gchar *clawt_point_session_get_agent_name(ClawtPointSession *self);

/**
 * clawt_point_session_get_agent_has_avatar:
 * @self: a session
 *
 * Whether the recipient has a profile picture: its ~agent.list~ row's
 * =has_avatar=, read as a boolean.  The bubble draws the recipient's
 * face beside its answers, the way the chat does.
 *
 * Returns: %TRUE when there is a picture to fetch with ~agent.avatar~
 */
gboolean clawt_point_session_get_agent_has_avatar(ClawtPointSession *self);

/**
 * clawt_point_session_get_agent_color:
 * @self: a session
 *
 * Returns: (nullable): the recipient's configured colour, as its
 *   ~agent.list~ row gives it, for the face drawn when it has no picture
 */
const gchar *clawt_point_session_get_agent_color(ClawtPointSession *self);

/**
 * clawt_point_session_get_agent_face:
 * @self: a session
 *
 * Returns: (nullable): the recipient's generated face, as its
 *   ~agent.list~ row names it (=face=), for a client that draws one when
 *   there is no picture
 */
const gchar *clawt_point_session_get_agent_face(ClawtPointSession *self);

/**
 * clawt_point_session_get_room:
 * @self: a session
 *
 * Returns: (nullable): the conversation the answer arrives in (the
 *   agent's `dm_room`)
 */
const gchar *clawt_point_session_get_room(ClawtPointSession *self);

/**
 * clawt_point_session_set_context:
 * @self: a session
 * @context: (nullable): what was pointed at
 */
void clawt_point_session_set_context(ClawtPointSession *self,
                                     ClawtPointContext *context);

/**
 * clawt_point_session_get_context:
 * @self: a session
 *
 * Returns: (transfer none) (nullable): what was pointed at
 */
ClawtPointContext *clawt_point_session_get_context(ClawtPointSession *self);

/**
 * clawt_point_session_get_state:
 * @self: a session
 *
 * Returns: where the bubble is
 */
ClawtPointSessionState clawt_point_session_get_state(ClawtPointSession *self);

/**
 * clawt_point_session_get_status:
 * @self: a session
 *
 * Returns: (nullable): one line for under the answer: the step the
 *   agent is on, that it is stopped and the message is held, or why a
 *   send failed
 */
const gchar *clawt_point_session_get_status(ClawtPointSession *self);

/**
 * clawt_point_session_get_turn_count:
 * @self: a session
 *
 * Returns: how many lines the conversation has, questions and answers
 */
guint clawt_point_session_get_turn_count(ClawtPointSession *self);

/**
 * clawt_point_session_get_turn:
 * @self: a session
 * @index: below clawt_point_session_get_turn_count()
 * @out_from_user: (out) (optional): %TRUE for what the person sent
 *
 * Returns: (transfer none) (nullable): the line's text (an answer is
 *   the agent's markdown)
 */
const gchar *clawt_point_session_get_turn(ClawtPointSession *self,
                                          guint              index,
                                          gboolean          *out_from_user);

/**
 * clawt_point_session_send_async:
 * @self: a session
 * @mode: a question (Enter) or a work item (Ctrl+Enter)
 * @text: (nullable): what the person typed
 * @cancellable: (nullable): cancels it
 * @callback: called on the caller's thread-default main context
 * @user_data: for @callback
 *
 * The first send of a conversation carries the pointed context: the
 * picture (when the settings send pictures) goes through attachment.put
 * and is named in the message, and clawt_point_compose_message() writes
 * the rest.  Later sends are follow-ups, the text alone.  Refused with
 * %CLAWT_ERROR_INVALID_ARGUMENT when there is no agent or nothing to
 * send, and %CLAWT_ERROR_AGENT_STATE while a send is in flight.
 */
void clawt_point_session_send_async(ClawtPointSession   *self,
                                    ClawtPointMode       mode,
                                    const gchar         *text,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data);

/**
 * clawt_point_session_send_finish:
 * @self: a session
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the message reached the agent's mailbox
 */
gboolean clawt_point_session_send_finish(ClawtPointSession  *self,
                                         GAsyncResult       *result,
                                         GError            **error);

/**
 * clawt_point_session_handle_event:
 * @self: a session
 * @event: one event from the daemon's stream
 *
 * Feeds the session the daemon's events.  A `message` from the agent in
 * its room after a send is the answer; a `turn.step` in that room is
 * the status line.  Anything else, or anything before the first send,
 * changes nothing.
 *
 * Returns: %TRUE when the event changed the session
 */
gboolean clawt_point_session_handle_event(ClawtPointSession *self,
                                          ClawtEvent        *event);

G_END_DECLS

#endif /* CLAWT_POINT_SESSION_H */
