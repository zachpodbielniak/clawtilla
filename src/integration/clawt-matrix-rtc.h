/*
 * clawt-matrix-rtc.h - What a homeserver has for calls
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

/**
 * clawt_matrix_rtc_service_refusal:
 * @homeserver: a homeserver
 * @service: the address it says calls are asked for at
 *
 * Why no call can go through @service, whatever answers there: an address
 * of the caller's own machine, one that is not https, or none at all.
 * Loopback is right for a homeserver that is on loopback itself, which is
 * how one is tried.
 *
 * Returns: (transfer full) (nullable): the reason, or %NULL when it may be
 *   asked
 *
 * Since: 0.109.0
 */
gchar *clawt_matrix_rtc_service_refusal(const gchar *homeserver,
                                        const gchar *service);

/**
 * clawt_matrix_rtc_check_async:
 * @homeserver: the homeserver, in any of the forms people type
 * @access_token: (nullable): a token for the account that would call.  Two
 *   of the three places a call server is named in are asked with it; with
 *   %NULL only the third is
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when it is known
 * @user_data: data for @callback
 *
 * Asks a homeserver where its calls are held, as the agent's Matrix
 * client does (`/_matrix/client/v1/rtc/transports`, the unstable name of
 * that, and `org.matrix.msc4143.rtc_foci` in the homeserver's own
 * `/.well-known/matrix/client`), and whether the service named there
 * answers.  A homeserver that names LiveKit only in the newer way
 * (`m.livekit`) is a problem, since no agent can join through that yet.
 * Nothing is called and nobody is rung.
 *
 * Since: 0.109.0
 */
void clawt_matrix_rtc_check_async(const gchar         *homeserver,
                                  const gchar         *access_token,
                                  GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data);

/**
 * clawt_matrix_rtc_check_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): return location for a #GError
 *
 * What was found: `ok` (a boolean), `problem` (why not, for a person), and
 * when the homeserver names one, `service` (the address calls are asked
 * for at) and `found` (which answer named it).
 *
 * Returns: (transfer full) (nullable): the report, or %NULL with @error
 *   set when there was nothing to ask
 *
 * Since: 0.109.0
 */
JsonObject *clawt_matrix_rtc_check_finish(GAsyncResult  *result,
                                          GError       **error);

G_END_DECLS
