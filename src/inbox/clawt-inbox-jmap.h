/*
 * clawt-inbox-jmap.h - An inbox on a JMAP server (Stalwart)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * JMAP Mail (RFC 8620, RFC 8621) with push over WebSocket (RFC 8887).
 * Written against Stalwart, which clawtilla can run for the fleet or
 * reach as somebody else's server, but nothing here is Stalwart's own:
 * any JMAP server with the websocket capability works the same way.
 *
 * Read is the `$seen` keyword, set and cleared with Email/set.  The
 * session resource is fetched once and kept; its URLs are re-based on
 * the URL clawtilla was given, because a server advertises its public
 * hostname and a fleet often reaches it on loopback or a tailnet.
 */

#ifndef CLAWT_INBOX_JMAP_H
#define CLAWT_INBOX_JMAP_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <libsoup/soup.h>

#include "inbox/clawt-inbox-backend.h"

G_BEGIN_DECLS

#define CLAWT_TYPE_INBOX_JMAP (clawt_inbox_jmap_get_type())

G_DECLARE_FINAL_TYPE(ClawtInboxJmap, clawt_inbox_jmap, CLAWT, INBOX_JMAP,
                     GObject)

/**
 * clawt_inbox_jmap_new:
 * @session: the session requests go out on
 * @base_url: the server (`https://mail.example.org`,
 *   `http://127.0.0.1:47480`); its `/.well-known/jmap` is the session
 * @address: the inbox's address
 * @authorization: the `Authorization` header's whole value: `Bearer
 *   API_...` for an API key, `Basic ...` for an account password
 *
 * Returns: (transfer full): the backend
 */
ClawtInboxJmap *
clawt_inbox_jmap_new(
	SoupSession *session,
	const gchar *base_url,
	const gchar *address,
	const gchar *authorization
);

/**
 * clawt_inbox_jmap_authorization_for:
 * @username: (nullable): the account's login, for a password; %NULL
 *   when @secret is an API key
 * @secret: the password or key
 *
 * Returns: (transfer full): `Basic <base64(username:secret)>` or `Bearer
 *   <secret>`
 */
gchar *
clawt_inbox_jmap_authorization_for(
	const gchar *username,
	const gchar *secret
);

/**
 * clawt_inbox_jmap_rebase_url:
 * @url: a URL the server advertised
 * @base_url: the URL clawtilla reaches the server at
 *
 * Keeps @url's path and query and takes @base_url's scheme, host and
 * port -- with the scheme turned to ws/wss when @url is a WebSocket one.
 *
 * Returns: (transfer full) (nullable): the URL to use
 */
gchar *
clawt_inbox_jmap_rebase_url(
	const gchar *url,
	const gchar *base_url
);

/**
 * clawt_inbox_jmap_message_from_json:
 * @object: an Email object as Email/get returns it
 * @own_address: (nullable): the inbox's address
 * @sent_mailbox: (nullable): the id of the mailbox whose role is `sent`
 *
 * Returns: (transfer full) (nullable): the message, %NULL when @object
 *   has no `id`
 */
ClawtInboxMessage *
clawt_inbox_jmap_message_from_json(
	JsonObject  *object,
	const gchar *own_address,
	const gchar *sent_mailbox
);

G_END_DECLS

#endif /* CLAWT_INBOX_JMAP_H */
