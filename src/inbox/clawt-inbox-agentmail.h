/*
 * clawt-inbox-agentmail.h - An inbox on AgentMail
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * AgentMail (agentmail.to) is a hosted service: email inboxes made for
 * agents, reached over a REST API (`/v0`) with a WebSocket for pushes.
 * It is not open source.  The service is reached by the daemon only;
 * the inbox-scoped key never leaves it.
 *
 * Read and unread are labels there: marking a message read adds `read`
 * and removes `unread`.  The inbox id is the address itself.
 */

#ifndef CLAWT_INBOX_AGENTMAIL_H
#define CLAWT_INBOX_AGENTMAIL_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <libsoup/soup.h>

#include "inbox/clawt-inbox-backend.h"

G_BEGIN_DECLS

/**
 * CLAWT_INBOX_AGENTMAIL_API_US:
 *
 * AgentMail's API in the United States region.
 */
#define CLAWT_INBOX_AGENTMAIL_API_US "https://api.agentmail.to"

/**
 * CLAWT_INBOX_AGENTMAIL_API_EU:
 *
 * AgentMail's API in the European region.
 */
#define CLAWT_INBOX_AGENTMAIL_API_EU "https://api.agentmail.eu"

/**
 * CLAWT_INBOX_AGENTMAIL_WS_US:
 *
 * AgentMail's push stream in the United States region.
 */
#define CLAWT_INBOX_AGENTMAIL_WS_US "wss://ws.agentmail.to/"

/**
 * CLAWT_INBOX_AGENTMAIL_WS_EU:
 *
 * AgentMail's push stream in the European region.
 */
#define CLAWT_INBOX_AGENTMAIL_WS_EU "wss://ws.agentmail.eu/"

#define CLAWT_TYPE_INBOX_AGENTMAIL (clawt_inbox_agentmail_get_type())

G_DECLARE_FINAL_TYPE(ClawtInboxAgentmail, clawt_inbox_agentmail, CLAWT,
                     INBOX_AGENTMAIL, GObject)

/**
 * clawt_inbox_agentmail_new:
 * @session: the session requests go out on
 * @api_url: the API base (%CLAWT_INBOX_AGENTMAIL_API_US or _EU, or a
 *   test server's)
 * @ws_url: (nullable): the push stream, or %NULL for none
 * @address: the inbox's address, which is its id
 * @api_key: the inbox-scoped key (`am_...`)
 *
 * Returns: (transfer full): the backend
 */
ClawtInboxAgentmail *
clawt_inbox_agentmail_new(
	SoupSession *session,
	const gchar *api_url,
	const gchar *ws_url,
	const gchar *address,
	const gchar *api_key
);

/**
 * clawt_inbox_agentmail_urls_for:
 * @region: (nullable): `us` or `eu`; anything else is `us`
 * @override: (nullable): an integration's `url`, which replaces both:
 *   the API at it, the push stream at the same origin over ws(s)
 * @api_url: (out) (transfer full): the API base
 * @ws_url: (out) (transfer full): the push stream
 */
void
clawt_inbox_agentmail_urls_for(
	const gchar  *region,
	const gchar  *override,
	gchar       **api_url,
	gchar       **ws_url
);

/**
 * clawt_inbox_agentmail_message_from_json:
 * @object: a message as AgentMail's API or push stream sends it
 * @own_address: (nullable): the inbox's address, so one it sent is
 *   marked outgoing even where the labels do not say so
 *
 * Returns: (transfer full) (nullable): the message, %NULL when @object
 *   has no `message_id`
 */
ClawtInboxMessage *
clawt_inbox_agentmail_message_from_json(
	JsonObject  *object,
	const gchar *own_address
);

/**
 * clawt_inbox_agentmail_provision_async:
 * @session: the session to send on
 * @api_url: the API base
 * @admin_key: an organisation- or pod-scoped key; used for these two
 *   calls and nothing else
 * @username: (nullable): the address's local part, or %NULL for one
 *   AgentMail picks
 * @domain: (nullable): the domain, or %NULL for agentmail.to
 * @display_name: (nullable): the name mail is sent under
 * @key_name: what the new key is called on AgentMail's side
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when done
 * @user_data: for @callback
 *
 * Makes an inbox, then a key that can read, label and send in that inbox
 * only.  The key is shown once, by AgentMail, and is handed to the
 * caller to be written to a 0600 file; it is never logged.
 */
void
clawt_inbox_agentmail_provision_async(
	SoupSession         *session,
	const gchar         *api_url,
	const gchar         *admin_key,
	const gchar         *username,
	const gchar         *domain,
	const gchar         *display_name,
	const gchar         *key_name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/**
 * clawt_inbox_agentmail_provision_finish:
 * @result: the result
 * @address: (out) (transfer full): the new inbox's address
 * @api_key: (out) (transfer full): its key
 * @error: (out) (optional): where a failure is written
 *
 * Returns: %TRUE when both calls succeeded
 */
gboolean
clawt_inbox_agentmail_provision_finish(
	GAsyncResult  *result,
	gchar        **address,
	gchar        **api_key,
	GError       **error
);

G_END_DECLS

#endif /* CLAWT_INBOX_AGENTMAIL_H */
