/*
 * clawt-tailscale-serve.h - Tailscale Serve, tailnet only, through the
 * LocalAPI
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Tailscale Serve puts a local http service behind https on this
 * machine's MagicDNS name, with a certificate tailscaled fetches itself,
 * reachable from the tailnet and nowhere else.  Funnel is the separate
 * switch that publishes a port to the internet, and this file never
 * turns it on: a port Funnel is on for is refused, and a handler of ours
 * found on one is taken down, because a dashboard holding every SaaS
 * token on the public internet is the failure this exists to prevent.
 *
 * Everything goes through tailscaled's LocalAPI over its unix socket
 * (clawt_tailscale_get_socket_path()), never `tailscale serve` in a
 * subprocess, for the reason clawt-tailscale.h gives: a wedged tailscaled
 * hangs a subprocess exactly as well as a network call.  The serve
 * configuration is edited as JSON in place -- every member this file
 * does not know is written back as it was read -- and posted with the
 * Etag it was read under, so a change somebody made meanwhile is never
 * overwritten.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * clawt_tailscale_serve_url:
 * @host: this machine's MagicDNS name
 * @port: the https port
 *
 * Returns: (transfer full): `https://HOST[:PORT]`, without `:443`
 */
gchar *clawt_tailscale_serve_url(const gchar *host,
                                 guint        port);

/**
 * clawt_tailscale_serve_config_edit:
 * @config: (nullable): tailscaled's serve configuration as JSON; %NULL,
 *   empty or `null` is an empty one
 * @host: this machine's MagicDNS name
 * @port: the https port
 * @target: what the handler proxies to, such as `http://127.0.0.1:47300`
 * @add: %TRUE to serve @target at the root of @host:@port, %FALSE to
 *   take back a handler of ours there
 * @changed: (out): whether the returned configuration differs from @config
 * @error: return location for a #GError
 *
 * The configuration with the change made, everything else untouched.
 * Adding is refused with %CLAWT_ERROR_PERMISSION_DENIED when Funnel is on
 * for @host:@port, and with %CLAWT_ERROR_ALREADY_EXISTS when the port
 * already serves something else -- a plain TCP forward, plain http, or a
 * handler that is not ours.  Removing touches only a root handler that
 * proxies to @target, so somebody else's on the same port survives; a
 * host:port left with no handlers loses its Funnel flag as well, since
 * there is nothing left for it to publish.
 *
 * Returns: (transfer full) (nullable): the configuration as JSON, or
 *   %NULL with @error set
 */
gchar *clawt_tailscale_serve_config_edit(const gchar  *config,
                                         const gchar  *host,
                                         guint         port,
                                         const gchar  *target,
                                         gboolean      add,
                                         gboolean     *changed,
                                         GError      **error);

/**
 * clawt_tailscale_serve_config_funnels:
 * @config: (nullable): tailscaled's serve configuration as JSON
 * @host_port: `HOST:PORT`
 *
 * Read from the configuration and from its foreground sessions, where
 * `tailscale funnel` without `--bg` keeps its flag.  Fails closed: a
 * configuration that cannot be read, or a flag that is not a boolean, is
 * taken as on.
 *
 * Returns: %FALSE only when Funnel is certainly off for @host_port; on,
 *   it publishes every handler there to the internet
 */
gboolean clawt_tailscale_serve_config_funnels(const gchar *config,
                                              const gchar *host_port);

/**
 * clawt_tailscale_cert_name_from_status:
 * @body: tailscaled's `/localapi/v0/status` JSON
 * @length: @body's length, or -1 if it is NUL-terminated
 * @error: return location for a #GError
 *
 * This machine's MagicDNS name, when tailscaled can get a certificate for
 * it.  It cannot unless HTTPS certificates are enabled for the tailnet,
 * which is a switch in the admin console and the one step nothing here
 * can take; refused with %CLAWT_ERROR_NOT_SUPPORTED naming it.
 *
 * Returns: (transfer full) (nullable): the name, without its final dot
 */
gchar *clawt_tailscale_cert_name_from_status(const gchar  *body,
                                             gssize        length,
                                             GError      **error);

/**
 * clawt_tailscale_serve_async:
 * @context: (nullable): the context the request runs on, pushed while the
 *   session is made
 * @port: the https port
 * @target: what the handler proxies to
 * @enable: %TRUE to serve @target there, %FALSE to take ours back
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is done
 * @user_data: data for @callback
 *
 * Makes tailscaled's serve configuration match: reads this machine's
 * name and the configuration, edits it with
 * clawt_tailscale_serve_config_edit(), and posts it under the Etag it
 * was read with, trying again once if somebody changed it meanwhile.
 * Enabling where Funnel is on for the port fails -- and when a handler of
 * ours is already there, takes it down first, so the dashboard is not
 * left on the internet while the error is read.
 */
void clawt_tailscale_serve_async(GMainContext        *context,
                                 guint                port,
                                 const gchar         *target,
                                 gboolean             enable,
                                 GCancellable        *cancellable,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data);

/**
 * clawt_tailscale_serve_finish:
 * @result: the #GAsyncResult
 * @url: (out) (optional) (transfer full) (nullable): where it is served,
 *   when enabling
 * @changed: (out) (optional): whether tailscaled's configuration was
 *   changed
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the configuration matches what was asked
 */
gboolean clawt_tailscale_serve_finish(GAsyncResult  *result,
                                      gchar        **url,
                                      gboolean      *changed,
                                      GError       **error);

/**
 * clawt_tailscale_funnel_check_async:
 * @context: (nullable): the context the request runs on
 * @host_port: `HOST:PORT`, as a serve configuration keys it
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is done
 * @user_data: data for @callback
 *
 * Asks whether Funnel is on for @host_port.  For a URL somebody set by
 * hand that names this machine: Serve may be theirs, but the dashboard
 * on the internet is still ours to refuse.
 */
void clawt_tailscale_funnel_check_async(GMainContext        *context,
                                        const gchar         *host_port,
                                        GCancellable        *cancellable,
                                        GAsyncReadyCallback  callback,
                                        gpointer             user_data);

/**
 * clawt_tailscale_funnel_check_finish:
 * @result: the #GAsyncResult
 * @funnel: (out): whether Funnel is on there
 * @error: return location for a #GError
 *
 * Returns: %TRUE when tailscaled answered
 */
gboolean clawt_tailscale_funnel_check_finish(GAsyncResult  *result,
                                             gboolean      *funnel,
                                             GError       **error);

G_END_DECLS
