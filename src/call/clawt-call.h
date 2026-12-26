/*
 * clawt-call.h - One call, as the daemon holds it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon's half of a call: the notes to and from the helper that does
 * the hearing and speaking, the caller's media handed to it, and the ways
 * a call can end.  It knows nothing of agents or IPC.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "clawt-enums.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_CALL (clawt_call_get_type())
G_DECLARE_FINAL_TYPE(ClawtCall, clawt_call, CLAWT, CALL, GObject)

/**
 * clawt_call_new:
 * @id: the call's id
 * @agent: who was called
 * @room: the conversation it is held in
 * @client: the connection that asked for it
 *
 * Its timers and its notes run on the context that is the thread's default
 * now.
 *
 * Returns: (transfer full): a call that has not begun
 *
 * Since: 0.107.0
 */
ClawtCall *clawt_call_new(const gchar *id, const gchar *agent,
                          const gchar *room, guint64 client);

/**
 * clawt_call_begin:
 * @self: a call that has not begun
 * @notes: the helper's connection for notes
 * @media: the helper's connection for media
 * @process: (nullable): the helper, stopped when the call is over
 * @how: the `begin` note: how to hear and speak
 * @join_seconds: how long the caller has to connect their media
 * @max_seconds: how long the call may last; 0 for no limit
 *
 * Since: 0.107.0
 */
void clawt_call_begin(ClawtCall         *self,
                      GIOStream         *notes,
                      GSocketConnection *media,
                      GSubprocess       *process,
                      JsonObject        *how,
                      guint              join_seconds,
                      guint              max_seconds);

/**
 * clawt_call_take_media:
 * @self: a call
 * @token: what the connection says it was given
 * @stream: the caller's connection, or the TLS layer over it
 * @socket: the connection itself
 * @answer: the line that says it was accepted
 * @error: (out) (optional): return location for a #GError
 *
 * Joins a caller's media connection to the call.  A token works once.
 *
 * Returns: %FALSE when the connection is not this call's
 *
 * Since: 0.107.0
 */
gboolean clawt_call_take_media(ClawtCall          *self,
                               const gchar        *token,
                               GIOStream          *stream,
                               GSocketConnection  *socket,
                               const gchar        *answer,
                               GError            **error);

/**
 * clawt_call_send:
 * @self: a call
 * @note: (transfer full): a note for the helper
 *
 * Since: 0.107.0
 */
void clawt_call_send(ClawtCall *self, JsonObject *note);

/**
 * clawt_call_end:
 * @self: a call
 * @reason: why, in words the caller is shown
 *
 * Ends the call, once.  The helper has a moment to say goodbye.
 *
 * Since: 0.107.0
 */
void clawt_call_end(ClawtCall *self, const gchar *reason);

/**
 * clawt_call_kill:
 * @self: a call
 *
 * Lets go of the helper and the caller now, for a daemon that is stopping.
 * End the call first.
 *
 * Since: 0.107.0
 */
void clawt_call_kill(ClawtCall *self);

/**
 * clawt_call_get_id:
 * @self: a call
 *
 * Returns: its id
 *
 * Since: 0.107.0
 */
const gchar *clawt_call_get_id(ClawtCall *self);

/**
 * clawt_call_get_agent:
 * @self: a call
 *
 * Returns: who was called
 *
 * Since: 0.107.0
 */
const gchar *clawt_call_get_agent(ClawtCall *self);

/**
 * clawt_call_get_room:
 * @self: a call
 *
 * Returns: the conversation it is held in
 *
 * Since: 0.107.0
 */
const gchar *clawt_call_get_room(ClawtCall *self);

/**
 * clawt_call_get_client:
 * @self: a call
 *
 * Returns: the connection that asked for it
 *
 * Since: 0.107.0
 */
guint64 clawt_call_get_client(ClawtCall *self);

/**
 * clawt_call_get_token:
 * @self: a call
 *
 * Returns: (nullable): what the caller's media connection has to say, or
 *   %NULL once it has
 *
 * Since: 0.107.0
 */
const gchar *clawt_call_get_token(ClawtCall *self);

/**
 * clawt_call_get_state:
 * @self: a call
 *
 * Returns: where it stands
 *
 * Since: 0.107.0
 */
ClawtCallState clawt_call_get_state(ClawtCall *self);

/**
 * clawt_call_get_activity:
 * @self: a call
 *
 * Returns: what the agent's voice is doing: `idle`, `listening`,
 *   `thinking` or `speaking`
 *
 * Since: 0.107.0
 */
const gchar *clawt_call_get_activity(ClawtCall *self);

/**
 * clawt_call_get_muted:
 * @self: a call
 *
 * Returns: whether the caller is not being listened to
 *
 * Since: 0.107.0
 */
gboolean clawt_call_get_muted(ClawtCall *self);

/**
 * clawt_call_get_started_at:
 * @self: a call
 *
 * Returns: when it went live, in microseconds since the epoch, or 0
 *
 * Since: 0.107.0
 */
gint64 clawt_call_get_started_at(ClawtCall *self);

/**
 * clawt_call_get_reason:
 * @self: a call
 *
 * Returns: (nullable): why it ended
 *
 * Since: 0.107.0
 */
const gchar *clawt_call_get_reason(ClawtCall *self);

/**
 * clawt_call_get_trouble:
 * @self: a call
 *
 * Returns: (nullable): the last thing that went wrong with its speech
 *
 * Since: 0.107.0
 */
const gchar *clawt_call_get_trouble(ClawtCall *self);

/**
 * clawt_call_set_line_trouble:
 * @self: a call
 * @text: (nullable): what is wrong with the line it is held over, in words
 *   for a person; %NULL or empty when nothing is any more
 *
 * What clawt_call_get_trouble() says until it is over: a line that fails
 * matters more than anything that is wrong with the speech on it.
 *
 * Since: 0.109.0
 */
void clawt_call_set_line_trouble(ClawtCall *self, const gchar *text);

/**
 * clawt_call_matrix_refusal:
 * @network: an agent's runtime.network
 * @type: its runtime.type
 *
 * Why an agent that runs so cannot be in a call over Matrix, whatever
 * calls.matrix says.  Its own process is what carries the call.
 *
 * Returns: (transfer none) (nullable): the reason, or %NULL when it can
 *
 * Since: 0.109.0
 */
const gchar *clawt_call_matrix_refusal(ClawtRuntimeNetwork network,
                                       ClawtRuntimeType    type);

/**
 * clawt_call_status_line:
 * @call: (nullable): a call as `call.status` lists it
 *
 * The one line every client draws for a call that is held somewhere else:
 * "On a call with chief since 14:05 (muted)".  The time is the clock's and
 * not a length, because a page nobody redraws would go on saying the same
 * length.  A call somebody else is on says with whom: "chief is on a call
 * with Ada over Matrix since 14:05".
 *
 * Returns: (transfer full) (nullable): the line, or %NULL for a call that
 *   is over or is none
 *
 * Since: 0.108.0
 */
gchar *clawt_call_status_line(JsonObject *call);

/**
 * clawt_call_ring_line:
 * @ring: (nullable): a ring as `call.status` lists it under `ringing`
 *
 * The one line every client draws for an agent that is calling the
 * operator: "chief is calling you: the build is broken".
 *
 * Returns: (transfer full) (nullable): the line, or %NULL for a ring that
 *   is over or is none
 *
 * Since: 0.110.0
 */
gchar *clawt_call_ring_line(JsonObject *ring);

G_END_DECLS
