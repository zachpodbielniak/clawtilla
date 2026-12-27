/*
 * clawt-call-check.h - Whether a call could be heard and spoken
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
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* What is said, and listened for. */
#define CLAWT_CALL_CHECK_PHRASE "The quick brown fox jumps over the lazy dog."

/**
 * clawt_call_check_async:
 * @hear: the `hear` member of a `begin` note
 * @speak: the `speak` member of a `begin` note
 * @recognizer: (type GObject) (nullable): used instead of what @hear asks for
 * @synthesizer: (type GObject) (nullable): used instead of what @speak asks
 *   for
 * @timeout_ms: how long each service has
 * @callback: (scope async): called when both have been tried
 * @user_data: data for @callback
 *
 * Has the voice say a sentence, and the ear listen to it: both services
 * are really used, with the settings a call would use.  Nothing is played.
 *
 * Since: 0.107.0
 */
void clawt_call_check_async(JsonObject          *hear,
                            JsonObject          *speak,
                            GObject             *recognizer,
                            GObject             *synthesizer,
                            guint                timeout_ms,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data);

/**
 * clawt_call_check_finish:
 * @result: the result
 *
 * Returns: (transfer full): `speak` and `hear`, each with `ok`, `ms` until
 *   the first sound or the final words, and `error` when it is not; `hear`
 *   has the `text` it heard, and `speak` has `advice` when it works and is
 *   too slow to talk with
 *
 * Since: 0.107.0
 */
JsonObject *clawt_call_check_finish(GAsyncResult *result);

G_END_DECLS
