/*
 * clawt-inbox-backend.h - One mail service an inbox lives on
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * AgentMail and Stalwart (JMAP) behind one interface, so the wake
 * pipeline, the tools and the clients are written once.  Every call is
 * asynchronous and answers on the context that was thread-default when
 * it was made; every request is built by clawt_http_message_new() and
 * read through a bounded reader.
 *
 * The finish functions are the interface's own, not per backend: each
 * backend returns its answer through a #GTask in the shape documented
 * on the matching _finish(), so a caller never needs to know which
 * service it is talking to.
 */

#ifndef CLAWT_INBOX_BACKEND_H
#define CLAWT_INBOX_BACKEND_H

#if !defined(CLAWT_INSIDE) && !defined(CLAWT_COMPILATION)
#error "Only <clawtilla.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#include "inbox/clawt-inbox.h"

G_BEGIN_DECLS

/**
 * ClawtInboxQuery:
 * @unread_only: only messages the service holds as unread
 * @from: (nullable): a sender address or part of one
 * @subject: (nullable): text the subject contains
 * @text: (nullable): full-text search, over everything the service
 *   indexes
 * @since: only messages received at or after this (microseconds), or 0
 * @limit: the most to return (the backend caps it at 100)
 * @cursor: (nullable): from a previous listing's next cursor
 *
 * What to list.  A backend that cannot filter on a field server-side
 * filters the page itself, so a filter is never silently ignored.
 *
 * Since: 0.79.0
 */
typedef struct {
	gboolean     unread_only;
	const gchar *from;
	const gchar *subject;
	const gchar *text;
	gint64       since;
	guint        limit;
	const gchar *cursor;
} ClawtInboxQuery;

/**
 * ClawtInboxOutgoing:
 * @to: (nullable) (array zero-terminated=1): recipients; for a reply,
 *   %NULL means the original's sender
 * @cc: (nullable) (array zero-terminated=1): copied recipients
 * @subject: (nullable): the subject; for a reply, %NULL keeps the
 *   original's with `Re:` in front
 * @text: the plain text body
 * @reply_to: (nullable): the id of the message this answers
 * @reply_all: for a reply, whether everybody on the original gets it
 *
 * A message to send.
 *
 * Since: 0.79.0
 */
typedef struct {
	const gchar *const *to;
	const gchar *const *cc;
	const gchar        *subject;
	const gchar        *text;
	const gchar        *reply_to;
	gboolean            reply_all;
} ClawtInboxOutgoing;

/**
 * ClawtInboxPushFunc:
 * @user_data: as given to clawt_inbox_backend_watch()
 *
 * Something arrived, or may have: the service's push said so.  A push
 * is a wake-up, never the record -- the caller polls the service for
 * what is actually new, the way the VENTURE mirror treats its webhook.
 */
typedef void (*ClawtInboxPushFunc)(gpointer user_data);

#define CLAWT_TYPE_INBOX_BACKEND (clawt_inbox_backend_get_type())

G_DECLARE_INTERFACE(ClawtInboxBackend, clawt_inbox_backend, CLAWT,
                    INBOX_BACKEND, GObject)

/**
 * ClawtInboxBackendInterface:
 * @parent_iface: the parent interface
 * @get_address: the inbox's own address
 * @get_service: `agentmail` or `stalwart`, for messages
 * @list_async: lists messages (see clawt_inbox_backend_list_finish())
 * @get_async: fetches one with its text
 * @set_read_async: marks one read or unread on the service
 * @send_async: sends, or replies when the outgoing names a message
 * @poll_async: what is new since a cursor
 * @list_finish: the listing, as clawt_inbox_backend_list_finish() says
 * @get_finish: the message
 * @set_read_finish: whether it was marked
 * @send_finish: the sent message's id
 * @poll_finish: the arrivals and the new cursor
 * @watch: starts the push stream; %FALSE when the service has none
 * @unwatch: stops it
 * @is_streaming: whether the push stream is open now
 *
 * Since: 0.79.0
 */
struct _ClawtInboxBackendInterface {
	GTypeInterface parent_iface;

	const gchar *(*get_address)(ClawtInboxBackend *self);
	const gchar *(*get_service)(ClawtInboxBackend *self);

	void (*list_async)(ClawtInboxBackend     *self,
	                   const ClawtInboxQuery *query,
	                   GCancellable          *cancellable,
	                   GAsyncReadyCallback    callback,
	                   gpointer               user_data);
	void (*get_async)(ClawtInboxBackend   *self,
	                  const gchar         *message_id,
	                  GCancellable        *cancellable,
	                  GAsyncReadyCallback  callback,
	                  gpointer             user_data);
	void (*set_read_async)(ClawtInboxBackend   *self,
	                       const gchar         *message_id,
	                       gboolean             read,
	                       GCancellable        *cancellable,
	                       GAsyncReadyCallback  callback,
	                       gpointer             user_data);
	void (*send_async)(ClawtInboxBackend        *self,
	                   const ClawtInboxOutgoing *outgoing,
	                   GCancellable             *cancellable,
	                   GAsyncReadyCallback       callback,
	                   gpointer                  user_data);
	void (*poll_async)(ClawtInboxBackend   *self,
	                   const gchar         *cursor,
	                   GCancellable        *cancellable,
	                   GAsyncReadyCallback  callback,
	                   gpointer             user_data);
	GPtrArray         *(*list_finish)(ClawtInboxBackend  *self,
	                                  GAsyncResult       *result,
	                                  gchar             **next_cursor,
	                                  GError            **error);
	ClawtInboxMessage *(*get_finish)(ClawtInboxBackend  *self,
	                                 GAsyncResult       *result,
	                                 GError            **error);
	gboolean           (*set_read_finish)(ClawtInboxBackend  *self,
	                                      GAsyncResult       *result,
	                                      GError            **error);
	gchar             *(*send_finish)(ClawtInboxBackend  *self,
	                                  GAsyncResult       *result,
	                                  GError            **error);
	GPtrArray         *(*poll_finish)(ClawtInboxBackend  *self,
	                                  GAsyncResult       *result,
	                                  gchar             **new_cursor,
	                                  GError            **error);
	gboolean (*watch)(ClawtInboxBackend  *self,
	                  ClawtInboxPushFunc  func,
	                  gpointer            user_data);
	void (*unwatch)(ClawtInboxBackend *self);
	gboolean (*is_streaming)(ClawtInboxBackend *self);
};

/**
 * clawt_inbox_backend_get_address:
 * @self: a #ClawtInboxBackend
 *
 * Returns: (transfer none) (nullable): the inbox's address
 */
const gchar *
clawt_inbox_backend_get_address(
	ClawtInboxBackend *self
);

/**
 * clawt_inbox_backend_get_service:
 * @self: a #ClawtInboxBackend
 *
 * Returns: (transfer none): `agentmail` or `stalwart`
 */
const gchar *
clawt_inbox_backend_get_service(
	ClawtInboxBackend *self
);

/**
 * clawt_inbox_backend_list_async:
 * @self: a #ClawtInboxBackend
 * @query: what to list
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the listing
 * @user_data: for @callback
 *
 * Lists messages, newest first.  @query is read before this returns.
 */
void
clawt_inbox_backend_list_async(
	ClawtInboxBackend     *self,
	const ClawtInboxQuery *query,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

/**
 * clawt_inbox_backend_list_finish:
 * @self: a #ClawtInboxBackend
 * @result: the result
 * @next_cursor: (out) (optional) (transfer full) (nullable): where the
 *   next page starts, or %NULL on the last page
 * @error: (out) (optional): where a failure is written
 *
 * Returns: (transfer full) (element-type ClawtInboxMessage) (nullable):
 *   the messages, without their text
 */
GPtrArray *
clawt_inbox_backend_list_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	gchar             **next_cursor,
	GError            **error
);

/**
 * clawt_inbox_backend_get_async:
 * @self: a #ClawtInboxBackend
 * @message_id: the message
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the message
 * @user_data: for @callback
 *
 * Fetches one message with its text.  Fetching never marks it read --
 * that is a separate, deliberate call -- so a backend uses whatever
 * peek its service has.
 */
void
clawt_inbox_backend_get_async(
	ClawtInboxBackend   *self,
	const gchar         *message_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/**
 * clawt_inbox_backend_get_finish:
 * @self: a #ClawtInboxBackend
 * @result: the result
 * @error: (out) (optional): where a failure is written
 *
 * Returns: (transfer full) (nullable): the message
 */
ClawtInboxMessage *
clawt_inbox_backend_get_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
);

/**
 * clawt_inbox_backend_set_read_async:
 * @self: a #ClawtInboxBackend
 * @message_id: the message
 * @read: %TRUE to mark it read, %FALSE unread
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when done
 * @user_data: for @callback
 */
void
clawt_inbox_backend_set_read_async(
	ClawtInboxBackend   *self,
	const gchar         *message_id,
	gboolean             read,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/**
 * clawt_inbox_backend_set_read_finish:
 * @self: a #ClawtInboxBackend
 * @result: the result
 * @error: (out) (optional): where a failure is written
 *
 * Returns: %TRUE when the service took it
 */
gboolean
clawt_inbox_backend_set_read_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
);

/**
 * clawt_inbox_backend_send_async:
 * @self: a #ClawtInboxBackend
 * @outgoing: what to send; read before this returns
 * @cancellable: (nullable): a #GCancellable
 * @callback: called when sent
 * @user_data: for @callback
 */
void
clawt_inbox_backend_send_async(
	ClawtInboxBackend        *self,
	const ClawtInboxOutgoing *outgoing,
	GCancellable             *cancellable,
	GAsyncReadyCallback       callback,
	gpointer                  user_data
);

/**
 * clawt_inbox_backend_send_finish:
 * @self: a #ClawtInboxBackend
 * @result: the result
 * @error: (out) (optional): where a failure is written
 *
 * Returns: (transfer full) (nullable): the sent message's id, %NULL on
 *   failure
 */
gchar *
clawt_inbox_backend_send_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	GError            **error
);

/**
 * clawt_inbox_backend_poll_async:
 * @self: a #ClawtInboxBackend
 * @cursor: (nullable): the cursor from the last poll, or %NULL for the
 *   first
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with what is new
 * @user_data: for @callback
 *
 * What arrived since @cursor.  The first poll (no cursor) returns no
 * messages and only a cursor: mail that was there before clawtilla
 * started watching is history, and waking an agent for its whole
 * backlog the moment an inbox is configured is the opposite of useful.
 */
void
clawt_inbox_backend_poll_async(
	ClawtInboxBackend   *self,
	const gchar         *cursor,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/**
 * clawt_inbox_backend_poll_finish:
 * @self: a #ClawtInboxBackend
 * @result: the result
 * @new_cursor: (out) (transfer full): the cursor to keep
 * @error: (out) (optional): where a failure is written
 *
 * Returns: (transfer full) (element-type ClawtInboxMessage) (nullable):
 *   the arrivals, oldest first
 */
GPtrArray *
clawt_inbox_backend_poll_finish(
	ClawtInboxBackend  *self,
	GAsyncResult       *result,
	gchar             **new_cursor,
	GError            **error
);

/**
 * clawt_inbox_backend_watch:
 * @self: a #ClawtInboxBackend
 * @func: (scope forever): called on each push, until unwatched
 * @user_data: for @func
 *
 * Opens the service's push stream and keeps it open, reconnecting with
 * a back-off, until clawt_inbox_backend_unwatch().  The fallback poll
 * covers every gap, so a stream that never connects costs latency,
 * never mail.
 *
 * Returns: %TRUE when the service has a push stream to open
 */
gboolean
clawt_inbox_backend_watch(
	ClawtInboxBackend  *self,
	ClawtInboxPushFunc  func,
	gpointer            user_data
);

/**
 * clawt_inbox_backend_unwatch:
 * @self: a #ClawtInboxBackend
 */
void
clawt_inbox_backend_unwatch(
	ClawtInboxBackend *self
);

/**
 * clawt_inbox_backend_is_streaming:
 * @self: a #ClawtInboxBackend
 *
 * Returns: whether the push stream is open now -- what a client shows
 *   beside the inbox, because a closed one means mail is noticed only at
 *   the next poll
 */
gboolean
clawt_inbox_backend_is_streaming(
	ClawtInboxBackend *self
);

/* ── Shared plumbing for the backends ────────────────────────────── */

/**
 * clawt_inbox_backend_iface_use_tasks: (skip)
 * @iface: a backend's interface, in its iface_init
 *
 * Installs the finish functions every backend shares: each answers its
 * _async() through a #GTask in the shape the finish documents, so the
 * finish is written once.
 */
void
clawt_inbox_backend_iface_use_tasks(
	ClawtInboxBackendInterface *iface
);

/**
 * clawt_inbox_backend_return_listing:
 * @task: (transfer full): the task to answer
 * @messages: (transfer full) (element-type ClawtInboxMessage): the
 *   messages
 * @cursor: (transfer full) (nullable): the next page's cursor, or the
 *   poll's new one
 *
 * How a backend answers list_async() and poll_async(), in the shape
 * clawt_inbox_backend_list_finish() reads.
 */
void
clawt_inbox_backend_return_listing(
	GTask     *task,
	GPtrArray *messages,
	gchar     *cursor
);

/**
 * clawt_inbox_http_json_async:
 * @session: the session to send on
 * @method: `GET`, `POST`, `PATCH`, `DELETE`
 * @url: the full URL
 * @authorization: (nullable): the `Authorization` header's whole value
 *   (`Bearer am_...`, `Basic ...`); the request is then never redirected
 * @body: (nullable): a JSON body, sent as `application/json`
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the reply
 * @user_data: for @callback
 *
 * One JSON request with its reply read through a bounded reader
 * (%CLAWT_INBOX_MAX_RESPONSE_BYTES).  A status outside 2xx is an error
 * carrying the status and the service's own message when it sent one in
 * a readable shape -- never the raw body, which can be a page of HTML.
 */
void
clawt_inbox_http_json_async(
	SoupSession         *session,
	const gchar         *method,
	const gchar         *url,
	const gchar         *authorization,
	JsonNode            *body,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/**
 * clawt_inbox_http_json_finish:
 * @result: the result
 * @status: (out) (optional): the HTTP status, 0 when nothing answered
 * @error: (out) (optional): where a failure is written
 *
 * Returns: (transfer full) (nullable): the parsed reply, an empty object
 *   for an empty 2xx body, %NULL on failure
 */
JsonNode *
clawt_inbox_http_json_finish(
	GAsyncResult  *result,
	guint         *status,
	GError       **error
);

/**
 * clawt_inbox_time_from_iso8601:
 * @text: (nullable): an RFC 3339 timestamp
 *
 * Returns: microseconds since the epoch, or 0 when @text is not one
 */
gint64
clawt_inbox_time_from_iso8601(
	const gchar *text
);

/**
 * clawt_inbox_time_to_iso8601:
 * @when: microseconds since the epoch
 *
 * Returns: (transfer full): `2026-11-29T14:03:05.123456Z`
 */
gchar *
clawt_inbox_time_to_iso8601(
	gint64 when
);

/**
 * ClawtInboxSocketOpenFunc: (skip)
 * @user_data: the backend
 *
 * Builds the WebSocket upgrade request, credentials and all.
 *
 * Returns: (transfer full) (nullable): the request, or %NULL when there
 *   is nothing to connect to yet
 */
typedef SoupMessage *(*ClawtInboxSocketOpenFunc)(gpointer user_data);

/**
 * ClawtInboxSocketHelloFunc: (skip)
 * @user_data: the backend
 *
 * Returns: (transfer full) (nullable): the first text frame to send once
 *   open -- a subscription -- or %NULL for none
 */
typedef gchar *(*ClawtInboxSocketHelloFunc)(gpointer user_data);

/**
 * ClawtInboxSocketFrameFunc: (skip)
 * @text: one text frame, as received
 * @user_data: the backend
 *
 * Returns: %TRUE when the frame says mail may have arrived
 */
typedef gboolean (*ClawtInboxSocketFrameFunc)(const gchar *text,
                                              gpointer     user_data);

/**
 * ClawtInboxSocket: (skip)
 *
 * A push stream that keeps itself open: connects, sends the hello,
 * reports frames that matter, and reconnects with a doubling back-off
 * (5 s to 5 min) after any close.  Owned by the backend; holds no
 * reference to it.
 *
 * Since: 0.79.0
 */
typedef struct _ClawtInboxSocket ClawtInboxSocket;

/**
 * clawt_inbox_socket_new: (skip)
 * @session: the session to connect on (referenced)
 * @protocol: (nullable): the WebSocket subprotocol (`jmap`), or %NULL
 * @open: builds the upgrade request
 * @hello: (nullable): builds the first frame
 * @frame: classifies each frame
 * @backend_data: for the three functions above
 * @push: called when @frame says yes
 * @push_data: for @push
 *
 * Starts connecting at once, on the context that is thread-default now.
 *
 * Returns: (transfer full): the socket
 */
ClawtInboxSocket *
clawt_inbox_socket_new(
	SoupSession               *session,
	const gchar               *protocol,
	ClawtInboxSocketOpenFunc   open,
	ClawtInboxSocketHelloFunc  hello,
	ClawtInboxSocketFrameFunc  frame,
	gpointer                   backend_data,
	ClawtInboxPushFunc         push,
	gpointer                   push_data
);

/**
 * clawt_inbox_socket_is_open: (skip)
 * @self: a #ClawtInboxSocket
 *
 * Returns: whether the stream is open now
 */
gboolean
clawt_inbox_socket_is_open(
	ClawtInboxSocket *self
);

/**
 * clawt_inbox_socket_free: (skip)
 * @self: (transfer full) (nullable): a #ClawtInboxSocket
 *
 * Closes the stream and cancels any reconnect.  No callback runs after
 * this returns.
 */
void
clawt_inbox_socket_free(
	ClawtInboxSocket *self
);

G_END_DECLS

#endif /* CLAWT_INBOX_BACKEND_H */
