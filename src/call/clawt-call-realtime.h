/*
 * clawt-call-realtime.h - A voice model that speaks for an agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * With `calls.mode: realtime` a model that hears and speaks by itself
 * holds the conversation, and answers sooner than an agent can.  It is
 * another model than the agent, so it is given nothing to act with: it can
 * ask the agent, ask how far the agent is, and hang up.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include "clawt-enums.h"

G_BEGIN_DECLS

/**
 * CLAWT_CALL_REALTIME_ASK:
 *
 * The tool that gives the agent something to do or to answer.
 *
 * Since: 0.110.0
 */
#define CLAWT_CALL_REALTIME_ASK "ask_agent"

/**
 * CLAWT_CALL_REALTIME_PROGRESS:
 *
 * The tool that says how far the agent is with what it was asked.
 *
 * Since: 0.110.0
 */
#define CLAWT_CALL_REALTIME_PROGRESS "check_progress"

/**
 * CLAWT_CALL_REALTIME_HANG_UP:
 *
 * The tool that ends the call.
 *
 * Since: 0.110.0
 */
#define CLAWT_CALL_REALTIME_HANG_UP "hang_up"

#define CLAWT_TYPE_CALL_REALTIME (clawt_call_realtime_get_type())

G_DECLARE_FINAL_TYPE(ClawtCallRealtime, clawt_call_realtime, CLAWT,
                     CALL_REALTIME, GObject)

/**
 * clawt_call_realtime_usable:
 * @service: what `calls.realtime.service` says
 * @url: (nullable): what `calls.realtime.url` says
 * @error: return location for a #GError
 *
 * Whether there is enough to go on, without asking the service.
 *
 * Returns: %FALSE with a message that names the setting to change
 *
 * Since: 0.110.0
 */
gboolean clawt_call_realtime_usable(ClawtCallRealtimeService   service,
                                    const gchar               *url,
                                    GError                   **error);

/**
 * clawt_call_realtime_leaves:
 * @service: what `calls.realtime.service` says
 * @url: (nullable): what `calls.realtime.url` says
 *
 * Returns: (transfer full) (nullable): the host sound is sent to, or %NULL
 *   when it stays on this machine
 *
 * Since: 0.110.0
 */
gchar *clawt_call_realtime_leaves(ClawtCallRealtimeService  service,
                                  const gchar              *url);

/**
 * clawt_call_realtime_new:
 * @transport: (type GObject): an #AiAudioTransport, the caller's sound
 * @settings: the `realtime` member of a `begin` note: `service`, `url`,
 *   `model`, `voice`, `key`, `instructions`, and `workspace` with `follow`
 *   for the agent's own words about itself
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a voice that has not started
 *
 * Since: 0.110.0
 */
ClawtCallRealtime *clawt_call_realtime_new(GObject     *transport,
                                           JsonObject  *settings,
                                           GError     **error);

/**
 * clawt_call_realtime_start:
 * @self: a voice
 * @greeting: (nullable): what it says first; none and it waits
 *
 * Connects.  A `ready` note follows, or #ClawtCallRealtime::ended.
 *
 * Since: 0.110.0
 */
void clawt_call_realtime_start(ClawtCallRealtime *self,
                               const gchar       *greeting);

/**
 * clawt_call_realtime_stop:
 * @self: a voice
 *
 * Hangs up on the service.  Nothing is emitted afterwards.
 *
 * Since: 0.110.0
 */
void clawt_call_realtime_stop(ClawtCallRealtime *self);

/**
 * clawt_call_realtime_take:
 * @self: a voice
 * @note: `text`, `tool`, `tool_end` or `finished`, with the `turn` it is
 *   about; or `say`, or `mute`
 *
 * Something the agent did, or the daemon wants.
 *
 * Returns: %FALSE when @note is not one of those
 *
 * Since: 0.110.0
 */
gboolean clawt_call_realtime_take(ClawtCallRealtime *self, JsonObject *note);

/**
 * clawt_call_realtime_check_async:
 * @settings: as for clawt_call_realtime_new()
 * @timeout_ms: how long the service has
 * @callback: called with the outcome
 * @user_data: user data for @callback
 *
 * Connects to the service and hangs up again, without saying anything.
 *
 * Since: 0.110.0
 */
void clawt_call_realtime_check_async(JsonObject          *settings,
                                     guint                timeout_ms,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data);

/**
 * clawt_call_realtime_check_finish:
 * @result: what the callback was given
 *
 * Returns: (transfer full): `ok` with `ms`, or with `error`
 *
 * Since: 0.110.0
 */
JsonObject *clawt_call_realtime_check_finish(GAsyncResult *result);

G_END_DECLS
