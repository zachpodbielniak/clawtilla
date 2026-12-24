/*
 * clawt-mailserver.h - The fleet's Stalwart: its container and its admin
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Two halves.  The container is a #ClawtBroker with the flavour here, so
 * its pulls, starts, health watch and restarts are the integration
 * broker's, written once.  The administration -- finishing Stalwart's
 * first-run setup, the domain, the outbound relay, an account per agent
 * -- is JMAP with Stalwart's own `urn:stalwart:jmap` objects, the same
 * calls whether clawtilla runs the server or somebody else does.
 *
 * Verified against Stalwart 1.2.1 (2026-11): a server with no
 * configuration starts in bootstrap mode, where only the `x:Bootstrap`
 * singleton is reachable and only port 8080 listens; setting it writes
 * the configuration and the server must be restarted to open its mail
 * listeners.  `STALWART_RECOVERY_ADMIN=admin:<password>` is an
 * administrator in both modes.
 */

#ifndef CLAWT_MAILSERVER_H
#define CLAWT_MAILSERVER_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <libsoup/soup.h>

#include "integration/clawt-broker.h"

G_BEGIN_DECLS

/**
 * CLAWT_MAILSERVER_DEFAULT_IMAGE:
 *
 * The Stalwart release this build was checked against.
 */
#define CLAWT_MAILSERVER_DEFAULT_IMAGE "docker.io/stalwartlabs/stalwart:v1.2.1"

/**
 * CLAWT_MAILSERVER_CONTAINER:
 *
 * The managed server's container.  Its configuration and mail live in
 * `<state_dir>/mailserver/etc` and `/data`, bound in.  The image runs as
 * its own user, which is another uid in podman's namespace, so those two
 * are 0777 inside a 0700 `mailserver/` that nobody else on the machine
 * can enter -- the broker's `run/` directory, for the same reason.  (A
 * named volume would take the image's ownership by itself, but
 * podomation's container module hands libpod a volume as a plain mount,
 * which crun refuses.)
 */
#define CLAWT_MAILSERVER_CONTAINER "clawt-mailserver-stalwart"

/**
 * CLAWT_MAILSERVER_RELAY_ROUTE:
 *
 * The name of the outbound route clawtilla writes for
 * `mailserver.relay_host`, so it is found again rather than duplicated.
 */
#define CLAWT_MAILSERVER_RELAY_ROUTE "clawtilla-relay"

/**
 * CLAWT_MAILSERVER_DIRECT_ROUTE:
 *
 * Stalwart's own route to a domain's mail exchangers, which outbound
 * mail goes back to when `mailserver.relay_host` is taken out.
 *
 * Since: 0.102.0
 */
#define CLAWT_MAILSERVER_DIRECT_ROUTE "mx"

/**
 * clawt_mailserver_get_mode:
 * @config: the fleet's config
 *
 * Returns: `mailserver.mode`, %CLAWT_MAIL_SERVER_OFF when it is not a
 *   value this build knows
 */
ClawtMailServerMode
clawt_mailserver_get_mode(
	ClawtConfig *config
);

/**
 * clawt_mailserver_get_image:
 * @config: the fleet's config
 *
 * Returns: (transfer full): `mailserver.image`, or the default
 */
gchar *
clawt_mailserver_get_image(
	ClawtConfig *config
);

/**
 * clawt_mailserver_dir:
 * @state_dir: the daemon's state directory
 *
 * Returns: (transfer full): `<state_dir>/mailserver`
 */
gchar *
clawt_mailserver_dir(
	const gchar *state_dir
);

/**
 * clawt_mailserver_flavour:
 *
 * What the managed server is made of, for clawt_broker_new_flavoured().
 *
 * Returns: (transfer none): the flavour, a static
 */
const ClawtBrokerFlavour *
clawt_mailserver_flavour(
	void
);

/**
 * clawt_mailserver_build_spec:
 * @config: the fleet's config
 * @state_dir: the daemon's state directory, holding the admin password
 * @error: (out) (optional): where a refusal is written
 *
 * The one container: the pinned image, the recovery administrator from
 * the generated password, the web/JMAP and SMTP ports on
 * `mailserver.bind`, the two volumes, and -- when a relay password is
 * set -- an empty `CLAWT_RELAY_PASSWORD` the broker fills with the
 * value it resolved off the loop (clawt_broker_spec_fill_secret()).
 * Nothing here runs a `command:` reference.
 *
 * Returns: (transfer full) (element-type ClawtBrokerContainerSpec)
 *   (nullable): the spec
 */
GPtrArray *
clawt_mailserver_build_spec(
	ClawtConfig  *config,
	const gchar  *state_dir,
	GError      **error
);

/**
 * clawt_mailserver_admin_password:
 * @state_dir: the daemon's state directory
 * @error: (out) (optional): where a failure is written
 *
 * The managed server's administrator password, generated from the kernel
 * at the first start and never regenerated (0600, under
 * `<state_dir>/mailserver/`).
 *
 * Returns: (transfer full) (nullable): the password
 */
gchar *
clawt_mailserver_admin_password(
	const gchar  *state_dir,
	GError      **error
);

/**
 * clawt_mailserver_generate_password:
 * @error: (out) (optional): where a failure is written
 *
 * A password for a new account: 32 hex characters from the kernel,
 * plus a suffix that satisfies a strength rule asking for case and a
 * symbol.
 *
 * Returns: (transfer full) (nullable): the password
 */
gchar *
clawt_mailserver_generate_password(
	GError **error
);

/**
 * ClawtMailServerSetup:
 * @domain: (nullable): the domain agents' addresses are on
 * @hostname: (nullable): the name the server answers to, for its SMTP
 *   greeting; `mail.<domain>` when %NULL
 * @relay_host: (nullable): the smarthost, or %NULL to send directly
 * @relay_port: its port
 * @relay_username: (nullable): the account it knows this server by
 * @relay_secret_env: (nullable): the environment variable holding that
 *   account's password inside the container
 *
 * What the fleet's server should be configured with.
 *
 * Since: 0.79.0
 */
typedef struct {
	const gchar *domain;
	const gchar *hostname;
	const gchar *relay_host;
	gint64       relay_port;
	const gchar *relay_username;
	const gchar *relay_secret_env;
} ClawtMailServerSetup;

/**
 * clawt_mailserver_configure_async:
 * @session: the session to send on
 * @base_url: the server's web/JMAP base
 * @authorization: an administrator's `Authorization` value
 * @setup: what to configure; read before this returns
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when done
 * @user_data: for @callback
 *
 * Brings the server to @setup.  A server still in bootstrap mode has its
 * first-run setup finished and nothing else -- it has to restart before
 * anything more can be set, which the finish says.  A configured one has
 * the domain made if it is missing, and the relay route written when
 * @setup names one and removed, with outbound mail sent directly again,
 * when it names none.  Idempotent: a second run changes nothing.
 */
void
clawt_mailserver_configure_async(
	SoupSession                *session,
	const gchar                *base_url,
	const gchar                *authorization,
	const ClawtMailServerSetup *setup,
	GCancellable               *cancellable,
	GAsyncReadyCallback         callback,
	gpointer                    user_data
);

/**
 * clawt_mailserver_configure_finish:
 * @result: the result
 * @needs_restart: (out) (optional): %TRUE when bootstrap was just
 *   finished and the server must restart before it serves mail
 * @error: (out) (optional): where a failure is written
 *
 * Returns: %TRUE when the server is configured, or bootstrapped
 */
gboolean
clawt_mailserver_configure_finish(
	GAsyncResult  *result,
	gboolean      *needs_restart,
	GError       **error
);

/**
 * clawt_mailserver_create_account_async:
 * @session: the session to send on
 * @base_url: the server's web/JMAP base
 * @authorization: an administrator's `Authorization` value
 * @name: the account's name, which is the address's local part
 * @domain: the domain, which must exist on the server
 * @password: the account's password
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when done
 * @user_data: for @callback
 *
 * Makes a user account with a password credential.
 */
void
clawt_mailserver_create_account_async(
	SoupSession         *session,
	const gchar         *base_url,
	const gchar         *authorization,
	const gchar         *name,
	const gchar         *domain,
	const gchar         *password,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/**
 * clawt_mailserver_create_account_finish:
 * @result: the result
 * @error: (out) (optional): where a failure is written
 *
 * Returns: (transfer full) (nullable): the new account's address
 */
gchar *
clawt_mailserver_create_account_finish(
	GAsyncResult  *result,
	GError       **error
);

/**
 * clawt_mailserver_dns_async:
 * @session: the session to send on
 * @base_url: the server's web/JMAP base
 * @authorization: an administrator's `Authorization` value
 * @domain: the domain
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when done
 * @user_data: for @callback
 *
 * The DNS records Stalwart says @domain needs (MX, SPF, DKIM, DMARC and
 * the rest), as a zone file.
 */
void
clawt_mailserver_dns_async(
	SoupSession         *session,
	const gchar         *base_url,
	const gchar         *authorization,
	const gchar         *domain,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/**
 * clawt_mailserver_dns_finish:
 * @result: the result
 * @error: (out) (optional): where a failure is written
 *
 * Returns: (transfer full) (nullable): the zone file
 */
gchar *
clawt_mailserver_dns_finish(
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS

#endif /* CLAWT_MAILSERVER_H */
