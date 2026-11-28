/*
 * clawt-venture-query.h - Count VENTURE records, as one agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * The venture condition leaf asks "how many records match this", and
 * this file is the asking.  It takes a base URL and a token and nothing
 * else: which agent's token it is, and that it is the agent's own and
 * not the operator's, is clawt_venture_query_account()'s job, and that
 * function never reads `service_token_file`.
 *
 * Private: not scanned, not installed, not in <clawtilla.h>.
 */

#pragma once

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>

#include "clawt-types.h"

G_BEGIN_DECLS

/**
 * CLAWT_VENTURE_QUERY_CONFIRMATIONS:
 *
 * The `type` that counts the change cards waiting for approval
 * (`GET /api/v1/confirmations`) instead of records of a type.
 */
#define CLAWT_VENTURE_QUERY_CONFIRMATIONS "confirmation"

/**
 * clawt_venture_query_type_is_valid:
 * @type: a record type, as the leaf names it
 *
 * Lower-case letters, digits and `_`, starting with a letter: the shape
 * every VENTURE record type has, and nothing that could move the request
 * to another route.
 *
 * Returns: %TRUE when @type may be put in a path
 */
gboolean clawt_venture_query_type_is_valid(const gchar *type);

/**
 * clawt_venture_query_filter_key_is_valid:
 * @key: one key of the leaf's `filter`
 *
 * A field name, optionally `__` and an operator (`status`,
 * `due_at__lt`).  The paging and staging parameters (`limit`, `offset`,
 * `order`, `stage`, `q`) are not filters and are refused, so a filter
 * cannot turn the count into something else.
 *
 * Returns: %TRUE when @key is a filter
 */
gboolean clawt_venture_query_filter_key_is_valid(const gchar *key);

/**
 * clawt_venture_query_url:
 * @base: the server, without a trailing `/api`
 * @type: a record type, or %CLAWT_VENTURE_QUERY_CONFIRMATIONS
 * @filter: (nullable): field (or `field__op`) to a string, number or
 *   boolean
 * @q: (nullable): an LQL filter, as `?q=` takes it
 * @created_before: (nullable): ISO 8601; only records made before it
 *
 * The request for a count: `GET /api/v1/TYPE?limit=1&...`, whose answer
 * carries `total`.  For confirmations it is the queue itself, and
 * @filter, @q and @created_before are not sent.
 *
 * Returns: (transfer full): the URL
 */
gchar *clawt_venture_query_url(const gchar *base,
                               const gchar *type,
                               JsonObject  *filter,
                               const gchar *q,
                               const gchar *created_before);

/**
 * clawt_venture_query_parse:
 * @type: what was asked for
 * @body: the answer's body
 * @older_than_seconds: for confirmations, count only those at least this
 *   old; 0 for every pending one
 * @now_unix: the clock, in seconds
 * @out_count: (out): how many
 * @error: (out) (optional): return location for a #GError
 *
 * A record list's `total`, or the number of pending confirmation cards
 * created at least @older_than_seconds before @now_unix.  An answer
 * with no `total` is an error, not zero: an older VENTURE, a proxy, or
 * a login page.  A card whose created_at cannot be read does not count
 * as old.
 *
 * Returns: %TRUE when @body was read
 */
gboolean clawt_venture_query_parse(const gchar  *type,
                                   const gchar  *body,
                                   gint64        older_than_seconds,
                                   gint64        now_unix,
                                   gint64       *out_count,
                                   GError      **error);

/**
 * clawt_venture_query_count:
 * @base: the server
 * @token: the bearer token to send, the routine agent's own
 * @type: a record type, or %CLAWT_VENTURE_QUERY_CONFIRMATIONS
 * @filter: (nullable): see clawt_venture_query_url()
 * @q: (nullable): an LQL filter
 * @older_than_seconds: records (or cards) at least this old; 0 for any
 * @now_unix: the clock, in seconds
 * @timeout_seconds: give up after this long
 * @cancellable: (nullable): a #GCancellable
 * @out_count: (out): how many
 * @error: (out) (optional): return location for a #GError
 *
 * Blocking: it runs a private main context on the calling thread, so a
 * worker thread may call it and the daemon's loop is never iterated.
 * The token goes in the Authorization header and nowhere else, and a
 * redirect is refused.  A status other than 200 is an error carrying
 * VENTURE's own message when it sent one.
 *
 * Returns: %TRUE with @out_count set
 */
gboolean clawt_venture_query_count(const gchar   *base,
                                   const gchar   *token,
                                   const gchar   *type,
                                   JsonObject    *filter,
                                   const gchar   *q,
                                   gint64         older_than_seconds,
                                   gint64         now_unix,
                                   guint          timeout_seconds,
                                   GCancellable  *cancellable,
                                   gint64        *out_count,
                                   GError       **error);

/**
 * clawt_venture_query_account:
 * @config: the fleet configuration
 * @agent_id: the routine's agent
 * @connector: (nullable): which of its venture connectors, by name;
 *   %NULL for the first
 * @out_base: (out) (transfer full): the server
 * @out_token: (out) (transfer full): that connector's token
 * @error: (out) (optional): return location for a #GError
 *
 * The VENTURE account a venture leaf reads as: one of @agent_id's own
 * connector bindings whose provider is venture, and the token that
 * binding's `token_file` holds -- the same token the agent's venture
 * tools are started with.  Never `service_token_file`, which is the
 * operator's, and never another agent's binding.  An agent with no such
 * connector, or one with no token yet, is an error.
 *
 * Returns: %TRUE with both out values set
 */
gboolean clawt_venture_query_account(ClawtConfig  *config,
                                     const gchar  *agent_id,
                                     const gchar  *connector,
                                     gchar       **out_base,
                                     gchar       **out_token,
                                     GError      **error);

G_END_DECLS
