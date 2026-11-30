/*
 * clawt-tailscale.h - Finding the address the tailnet reaches us on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * A tailnet is the one network where listening beyond the loopback is
 * defensible without a lot of ceremony: every peer is a device the user
 * has enrolled and WireGuard has authenticated, and nothing else can
 * route to a 100.64/10 address at all.  So clawtillad binds its tailnet
 * address as well as its unix socket, and the desktop client on a laptop
 * can reach the fleet on a workstation without a tunnel set up by hand.
 *
 * The address is found with getifaddrs(), not by running `tailscale ip`.
 * Daemon start may not wait on anything that can hang, and a subprocess
 * talking to a wedged tailscaled hangs exactly as well as a network call
 * does -- the same rule that moved the model cache out of
 * clawt_daemon_start().  An interface list is a syscall against data the
 * kernel already has.
 *
 * That choice has one consequence worth knowing: in userspace-networking
 * mode there is no tailscale0 and so no address here.  That is correct
 * rather than a gap, because in that mode there is no address to bind
 * either.
 */

#pragma once

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * CLAWT_TAILSCALED_SOCKET:
 *
 * Where tailscaled's LocalAPI listens on Linux unless told otherwise.
 */
#define CLAWT_TAILSCALED_SOCKET "/var/run/tailscale/tailscaled.sock"

/**
 * clawt_tailscale_set_socket_path:
 * @path: (nullable): tailscaled's LocalAPI socket, or %NULL or `""` for
 *   %CLAWT_TAILSCALED_SOCKET
 *
 * Points every LocalAPI call in this process at @path: a tailscaled run
 * with `--socket`, or a test's fake.  The daemon sets it from
 * `daemon.tailscale_socket` at start and on every reload.
 */
void clawt_tailscale_set_socket_path(const gchar *path);

/**
 * clawt_tailscale_get_socket_path:
 *
 * Returns: (transfer none): the LocalAPI socket every call dials
 */
const gchar *clawt_tailscale_get_socket_path(void);

/**
 * clawt_tailscale_is_tailnet_address:
 * @address: a numeric address, or %NULL
 *
 * Whether @address is one Tailscale hands out.
 *
 * That is 100.64.0.0/10 for IPv4 -- the CGNAT range Tailscale took for
 * itself -- and fd7a:115c:a1e0::/48 for IPv6.  Checked because binding
 * whatever an interface happens to hold is how a daemon ends up on a
 * café's wifi: an interface named tailscale0 is not proof that the
 * address on it is a tailnet one.
 *
 * Returns: %TRUE if @address is inside a Tailscale range
 */
gboolean clawt_tailscale_is_tailnet_address(const gchar *address);

/**
 * clawt_tailscale_is_tailnet_interface:
 * @name: an interface name, or %NULL
 *
 * Whether @name is the interface Tailscale creates.
 *
 * `tailscale0` on Linux, `utun*` on the BSDs -- which is why the address
 * range is checked too, since utun is the generic tunnel name there.
 *
 * Returns: %TRUE if @name looks like Tailscale's own interface
 */
gboolean clawt_tailscale_is_tailnet_interface(const gchar *name);

/**
 * clawt_tailscale_find_address:
 *
 * The address this machine is reachable on from its tailnet.
 *
 * Returns: (transfer full) (nullable): the address, or %NULL when
 *   Tailscale is not installed, not up, or in userspace-networking mode
 */
gchar *clawt_tailscale_find_address(void);

/**
 * clawt_tailscale_dns_name_from_status:
 * @body: (array length=length): tailscaled's `/localapi/v0/status` answer
 * @length: its length, or -1
 * @error: (out) (optional): why no name was found
 *
 * This machine's MagicDNS name -- `Self.DNSName`, without its trailing
 * dot -- which is what another tailnet machine dials.
 *
 * Returns: (transfer full) (nullable): the name
 */
gchar *clawt_tailscale_dns_name_from_status(const gchar  *body,
                                            gssize        length,
                                            GError      **error);

/**
 * clawt_tailscale_dns_name_async:
 * @context: (nullable): the context the answer is delivered on
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the answer
 * @user_data: data for @callback
 *
 * Asks tailscaled, over its local socket, what this machine is called on
 * the tailnet.  Never called during daemon start and never by a test:
 * it reaches the machine's own tailscaled.
 */
void clawt_tailscale_dns_name_async(GMainContext        *context,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data);

/**
 * clawt_tailscale_dns_name_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): why there is no name
 *
 * Returns: (transfer full) (nullable): the name
 */
gchar *clawt_tailscale_dns_name_finish(GAsyncResult  *result,
                                       GError       **error);

/**
 * clawt_tailscale_peers_from_status:
 * @body: (array length=length): tailscaled's `/localapi/v0/status` answer
 * @length: its length, or -1
 * @error: (out) (optional): why it could not be read
 *
 * The other machines on the tailnet (0.71.0), for `federation discover`:
 * each as `{name, host, os, address, online}`, `name` the MagicDNS name
 * without its trailing dot and `address` the first tailnet address.
 *
 * Returns: (transfer full) (nullable): the peers, or %NULL
 */
JsonArray *clawt_tailscale_peers_from_status(const gchar  *body,
                                             gssize        length,
                                             GError      **error);

/**
 * clawt_tailscale_peers_async:
 * @context: (nullable): the context the answer is delivered on
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the answer
 * @user_data: data for @callback
 *
 * Asks tailscaled which other machines are on the tailnet.  As with
 * clawt_tailscale_dns_name_async(), it reaches the machine's own
 * tailscaled and is never called by a test or at daemon start.
 */
void clawt_tailscale_peers_async(GMainContext        *context,
                                 GCancellable        *cancellable,
                                 GAsyncReadyCallback  callback,
                                 gpointer             user_data);

/**
 * clawt_tailscale_peers_finish:
 * @result: the #GAsyncResult
 * @error: (out) (optional): why there are none
 *
 * Returns: (transfer full) (nullable): the peers
 */
JsonArray *clawt_tailscale_peers_finish(GAsyncResult  *result,
                                        GError       **error);

G_END_DECLS
