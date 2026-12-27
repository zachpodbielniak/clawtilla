/*
 * clawt-call-speech.h - What hears a caller, and what speaks to them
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
#include "clawt-enums.h"

G_BEGIN_DECLS

/**
 * clawt_call_speech_check:
 * @service: a service
 * @speaks: %TRUE for `calls.speak`, %FALSE for `calls.hear`
 * @url: (nullable): its address
 * @model: (nullable): its model; for %CLAWT_CALL_SERVICE_LOCAL, the
 *   model's directory
 * @error: return location for a #GError
 *
 * Whether there is enough to go on, without asking the service.
 *
 * Returns: %FALSE with a message that names the setting to change
 *
 * Since: 0.107.0
 */
gboolean clawt_call_speech_check(ClawtCallService   service,
                                 gboolean           speaks,
                                 const gchar       *url,
                                 const gchar       *model,
                                 GError           **error);

/**
 * clawt_call_speech_leaves:
 * @service: a service
 * @url: (nullable): its address
 *
 * Returns: (transfer full) (nullable): the host sound is sent to, or %NULL
 *   when it stays on this machine
 *
 * Since: 0.107.0
 */
gchar *clawt_call_speech_leaves(ClawtCallService service, const gchar *url);

/**
 * clawt_call_speech_address:
 * @url: the address an `openai` service was given
 * @speaks: whether it speaks, rather than hears
 *
 * An OpenAI-compatible service is known by its base address, ending in
 * `/v1`; what is asked is `/audio/speech` or `/audio/transcriptions`
 * beneath that.  Any other address is taken to be the whole of it.
 *
 * Returns: (transfer full): the address to ask
 *
 * Since: 0.109.0
 */
gchar *clawt_call_speech_address(const gchar *url, gboolean speaks);

/**
 * clawt_call_speech_new_recognizer:
 * @hear: the `hear` member of a `begin` note: `service`, `url`, `model`,
 *   `language` and `key`
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (type GObject): an #AiSpeechRecognizer, or %NULL
 *
 * Since: 0.107.0
 */
GObject *clawt_call_speech_new_recognizer(JsonObject *hear, GError **error);

/**
 * clawt_call_speech_new_synthesizer:
 * @speak: the `speak` member of a `begin` note: as `hear`, with `voice`,
 *   `speed` and `rate`
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (type GObject): an #AiSpeechSynthesizer, or %NULL
 *
 * Since: 0.107.0
 */
GObject *clawt_call_speech_new_synthesizer(JsonObject *speak, GError **error);

/* A voice that needs longer than this to begin a sentence is too slow. */
#define CLAWT_CALL_SPEECH_SLOW_MS (4000)

/**
 * clawt_call_speech_dup_slow_advice:
 * @speak: the `speak` member of a `begin` note
 *
 * What to do about a voice that is too slow to talk with: another model
 * for a local one, and for a service what a person can look at.
 *
 * Returns: (transfer full): a sentence, with the setting to change
 *
 * Since: 0.110.5
 */
gchar *clawt_call_speech_dup_slow_advice(JsonObject *speak);

G_END_DECLS
