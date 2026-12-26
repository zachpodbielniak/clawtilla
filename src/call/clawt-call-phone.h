/*
 * clawt-call-phone.h - The caller's end of a call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

#include "call/clawt-call-media.h"
#include "ipc/clawt-client.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_CALL_PHONE (clawt_call_phone_get_type())
G_DECLARE_FINAL_TYPE(ClawtCallPhone, clawt_call_phone, CLAWT, CALL_PHONE,
                     GObject)

/**
 * clawt_call_phone_new:
 * @client: the client that asked for the call
 * @devices: (type GObject): an AiAudioTransport: the microphone and the
 *   speaker, such as an AiLocalAudioTransport.  Nobody else may use it
 *
 * What a client needs to talk once `call.start` has answered: it opens the
 * call's media connection, sends what the microphone hears and plays what
 * the agent says.  Runs on the thread-default context it is made under.
 *
 * Returns: (transfer full): a phone that has not picked up
 *
 * Since: 0.107.0
 */
ClawtCallPhone *clawt_call_phone_new(ClawtClient *client, GObject *devices);

/**
 * clawt_call_phone_pick_up:
 * @self: a phone
 * @call: the call, from `call.start`
 * @token: the token, from `call.start`
 *
 * Connects, and then opens the microphone.  #ClawtCallPhone::ended says
 * when it cannot be done, as for any other end.  Once only.
 *
 * Since: 0.107.0
 */
void clawt_call_phone_pick_up(ClawtCallPhone *self, const gchar *call,
                              const gchar *token);

/**
 * clawt_call_phone_hang_up:
 * @self: a phone
 * @reason: (nullable): what #ClawtCallPhone::ended is to say
 *
 * Closes the microphone and the connection, which ends the call.  A second
 * time does nothing.
 *
 * Since: 0.107.0
 */
void clawt_call_phone_hang_up(ClawtCallPhone *self, const gchar *reason);

/**
 * clawt_call_phone_set_muted:
 * @self: a phone
 * @muted: whether the microphone's sound stays here
 *
 * Nothing leaves this machine while muted, whatever the daemon knows.
 * `call.mute` beside it tells the others.
 *
 * Since: 0.107.0
 */
void clawt_call_phone_set_muted(ClawtCallPhone *self, gboolean muted);

/**
 * clawt_call_phone_get_muted:
 * @self: a phone
 *
 * Returns: whether it is muted
 *
 * Since: 0.107.0
 */
gboolean clawt_call_phone_get_muted(ClawtCallPhone *self);

/**
 * clawt_call_phone_send_picture:
 * @self: a phone
 * @source: the camera or the screen
 * @jpeg: (nullable): a JPEG, or %NULL when that source is now off
 *
 * Shows the agent a picture.  The helper keeps the newest of each source,
 * so one a second is enough.  Not sent before the connection is open, nor
 * after the end, nor when it is over %CLAWT_CALL_MEDIA_MAX_PICTURE.
 *
 * Returns: whether it was sent
 *
 * Since: 0.108.0
 */
gboolean clawt_call_phone_send_picture(ClawtCallPhone   *self,
                                       ClawtCallPicture  source,
                                       GBytes           *jpeg);

/**
 * clawt_call_phone_get_mouth:
 * @self: a phone
 *
 * How open the mouth of the agent's face is at this moment, by the sound
 * that is coming out of the speaker now, and not by what has arrived.  Ask
 * once for each frame drawn.
 *
 * Returns: 0 .. 1, for clawt_face_mouth()
 *
 * Since: 0.108.0
 */
gdouble clawt_call_phone_get_mouth(ClawtCallPhone *self);

G_END_DECLS
