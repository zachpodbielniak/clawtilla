/*
 * clawt-call-engine.h - One call's voice: what clawtilla-call runs
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The daemon starts one clawtilla-call for each call and hands it two
 * sockets: one for notes, which the daemon writes and reads itself, and
 * one for media, whose bytes it only passes on.  Everything between is
 * here, and in no process with a second job: speech keys never reach an
 * agent's box, and a busy daemon cannot make the sound stutter.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

#define CLAWT_TYPE_CALL_ENGINE (clawt_call_engine_get_type())
G_DECLARE_FINAL_TYPE(ClawtCallEngine, clawt_call_engine, CLAWT, CALL_ENGINE,
                     GObject)

/**
 * clawt_call_engine_new:
 * @notes: the connection to the daemon
 * @media: the connection to the caller
 *
 * Waits for the daemon's `begin` note, and then holds the call until
 * either connection ends.
 *
 * Returns: (transfer full): a call's voice
 *
 * Since: 0.107.0
 */
ClawtCallEngine *clawt_call_engine_new(GIOStream *notes, GIOStream *media);

/**
 * clawt_call_engine_set_speech:
 * @self: an engine that has not begun
 * @recognizer: (type GObject): an #AiSpeechRecognizer
 * @synthesizer: (type GObject): an #AiSpeechSynthesizer
 * @activity: (type GObject): an #AiVoiceActivity
 *
 * Uses these instead of what the `begin` note asks for.
 *
 * Since: 0.107.0
 */
void clawt_call_engine_set_speech(ClawtCallEngine *self,
                                  GObject         *recognizer,
                                  GObject         *synthesizer,
                                  GObject         *activity);

G_END_DECLS
