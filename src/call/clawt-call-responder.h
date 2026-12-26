/*
 * clawt-call-responder.h - The agent, as the voice engine sees it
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
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

#define CLAWT_TYPE_CALL_RESPONDER (clawt_call_responder_get_type())
G_DECLARE_FINAL_TYPE(ClawtCallResponder, clawt_call_responder, CLAWT,
                     CALL_RESPONDER, GObject)

/**
 * clawt_call_responder_new:
 *
 * An #AiVoiceResponder that answers from notes: what the caller said goes
 * out as #ClawtCallResponder::note, and what the agent says to it comes
 * back through clawt_call_responder_take().  docs/calls.org, "How it works
 * inside", has the notes.
 *
 * Returns: (transfer full): a responder
 *
 * Since: 0.107.0
 */
ClawtCallResponder *clawt_call_responder_new(void);

/**
 * clawt_call_responder_set_can_join:
 * @self: a responder
 * @can_join: whether the agent takes words into a turn that is running
 *
 * Since: 0.107.0
 */
void clawt_call_responder_set_can_join(ClawtCallResponder *self,
                                       gboolean            can_join);

/**
 * clawt_call_responder_take:
 * @self: a responder
 * @note: `text`, `tool`, `tool_end` or `finished`, with the `turn` it is
 *   about
 *
 * Something the agent did.  A note about a turn that is over is ignored.
 *
 * Returns: %FALSE when @note is not one of those
 *
 * Since: 0.107.0
 */
gboolean clawt_call_responder_take(ClawtCallResponder *self,
                                   JsonObject         *note);

G_END_DECLS
