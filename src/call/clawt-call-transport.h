/*
 * clawt-call-transport.h - A call's line, as the voice engine sees it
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

#include <glib-object.h>
#include "call/clawt-call-line.h"

G_BEGIN_DECLS

/* The one participant of a clawtilla call, as #AiVoiceSession names it. */
#define CLAWT_CALL_TRANSPORT_CALLER "caller"
#define CLAWT_CALL_TRANSPORT_CALLER_NAME "Caller"

/*
 * How long the caller's end may go without playing anything more of what
 * it was sent before it is taken to have stopped.
 */
#define CLAWT_CALL_TRANSPORT_STALL_MS (15000)

#define CLAWT_TYPE_CALL_TRANSPORT (clawt_call_transport_get_type())
G_DECLARE_FINAL_TYPE(ClawtCallTransport, clawt_call_transport, CLAWT,
                     CALL_TRANSPORT, GObject)

/**
 * clawt_call_transport_new:
 * @line: the call's line, not yet started
 *
 * An #AiAudioTransport over @line.  A write completes when the other end
 * says that it has been heard, so the engine knows where the agent was cut
 * off.  The caller's sound comes in at %CLAWT_CALL_MEDIA_CALLER_RATE.
 *
 * All of it is one participant, whoever speaks.  Where several people
 * share the line it says who is heard (a note with `speaker`), and the
 * transport is the #AiSpeakerIdentifier that knows (since 0.109.0).
 *
 * Returns: (transfer full): a transport
 *
 * Since: 0.107.0
 */
ClawtCallTransport *clawt_call_transport_new(ClawtCallLine *line);

/**
 * clawt_call_transport_set_stall_ms:
 * @self: a transport
 * @milliseconds: how long, %CLAWT_CALL_TRANSPORT_STALL_MS at first
 *
 * How long the other end may play nothing more while something is waiting
 * to be heard, before the call is ended.
 *
 * Since: 0.107.0
 */
void clawt_call_transport_set_stall_ms(ClawtCallTransport *self,
                                       guint               milliseconds);

/**
 * clawt_call_transport_get_mouth:
 * @self: a transport
 *
 * What the caller's end is playing at this moment, as a mouth: it says
 * which pieces it has played, so the next one is being heard now.
 *
 * Returns: 0 (silence) .. 1, for clawt_face_mouth()
 *
 * Since: 0.109.0
 */
gdouble clawt_call_transport_get_mouth(ClawtCallTransport *self);

G_END_DECLS
